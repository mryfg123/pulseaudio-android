/***
  module-aaudio-sink.c  ——  Android AAudio sink（普通模式 / 阻塞写）

  与 module-aaudio-mmap-sink.c（共享缓冲 / 零拷贝模式）的区别：

    共享缓冲模式：设置 data callback，把 AAudio 的底层 buffer 指针用
                  pa_memblock_new_fixed() 包成 memchunk，PA 直接渲染进去，
                  回调线程通过 pa_asyncmsgq_send() 同步等待渲染完成。
                  —— 没有任何一次数据拷贝，但回调线程与 RT 线程强耦合。

    普通模式（本文件）：不设置 data callback。RT 线程主动从 PA 拉数据
                  （pa_sink_render()），拿到自己的 memblock，然后调用
                  AAudioStream_write() 阻塞写入 AAudio。
                  —— 有一次拷贝，但线程模型是标准 sink 模型，和
                     module-null-sink / module-alsa-sink 一致，可控性更好。
                  代价是每帧一次 memcpy（约 4096 帧 × 4 字节 = 16KB / 93ms）。

  线程模型（照抄 module-null-sink 的节奏，把“丢弃数据”换成“写进 AAudio”）：
    rtpoll 循环 / timestamp 计时 / set_state_in_io_thread /
    update_requested_latency，全部与 null-sink 同构；
    区别只在 process_render() 里 pa_sink_render() 之后不是 unref 丢掉，
    而是 aaudio_write_all() 写下去。

  为什么不再需要 shutdown 时那套复杂收尾：
    没有 data / error callback，AAudio 不会从自己的线程插进来，
    音频路径上只有 RT 线程一个写者，停线程 + 停流顺序天然安全。
    流被抢占 / 路由切换由 write() 返回 AAUDIO_ERROR_DISCONNECTED 发现：
    RT 线程置 stream_dead 后立刻收手，不再碰这条流；主线程通过 defer 关旧流、
    开新流（失败则 1s 后重试），开成功后清标志，RT 线程自己接着写。

  编译：放进 src/modules/，已加入 src/modules/meson.build 的 all_modules 列表，
        依赖 aaudio（cc.find_library('aaudio')）。
  加载：load-module module-aaudio-sink sink_name=aaudio rate=48000
***/

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>

#include <pulse/rtclock.h>
#include <pulse/timeval.h>
#include <pulse/util.h>
#include <pulse/sample.h>
#include <pulse/xmalloc.h>

#include <pulsecore/i18n.h>
#include <pulsecore/macro.h>
#include <pulsecore/core.h>
#include <pulsecore/sink.h>
#include <pulsecore/module.h>
#include <pulsecore/core-util.h>
#include <pulsecore/modargs.h>
#include <pulsecore/log.h>
#include <pulsecore/thread.h>
#include <pulsecore/thread-mq.h>
#include <pulsecore/rtpoll.h>
#include <pulsecore/memchunk.h>
#include <pulsecore/atomic.h>

#include <android/versioning.h>
#undef __INTRODUCED_IN
#define __INTRODUCED_IN(api_level)
#include <aaudio/AAudio.h>

PA_MODULE_AUTHOR("Tom Yan");
PA_MODULE_DESCRIPTION("Android AAudio sink (blocking write mode)");
PA_MODULE_VERSION("17.0-android");
PA_MODULE_LOAD_ONCE(false);
PA_MODULE_USAGE(
    "sink_name=<name for the sink> "
    "sink_properties=<properties for the sink> "
    "format=<sample format> "
    "rate=<sample rate> "
    "channels=<number of channels> "
    "channel_map=<channel map> "
    "latency=<block length in ms, default 50> "
    "pm=<performance mode offset: 0=none, 2=low_latency> "
    "buffer_frames=<AAudio buffer capacity in frames, 0=let AAudio decide> "
    "write_timeout_usec=<per-write timeout in us, default 100000>"
);

#define DEFAULT_SINK_NAME "AAudio sink"

/* 每次向 AAudio 递交的数据块长度；决定 IO 线程响应消息的最坏延迟 */
#define DEFAULT_BLOCK_USEC (50 * PA_USEC_PER_MSEC)
/* 上限：再大就会让 suspend / shutdown 消息等待过久 */
#define MAX_BLOCK_USEC (200 * PA_USEC_PER_MSEC)
/* 写不进去时（流还在 STARTING、缓冲暂时满）的重试间隔，避免忙等 */
#define RETRY_USEC (5 * PA_USEC_PER_MSEC)
#define DEFAULT_WRITE_TIMEOUT_USEC 100000
#define MAX_WRITE_TIMEOUT_USEC 250000

struct userdata {
    pa_core *core;
    pa_module *module;
    pa_sink *sink;

    pa_thread *thread;
    pa_thread_mq thread_mq;
    pa_rtpoll *rtpoll;

    /* 参数 */
    uint32_t pm;                  /* 相对 AAUDIO_PERFORMANCE_MODE_NONE 的偏移 */
    uint32_t buffer_frames;       /* 0 = 不指定，交给 AAudio */
    uint32_t write_timeout_usec;
    uint32_t latency_ms;

    /* 运行态 */
    size_t frame_size;
    pa_usec_t block_usec;         /* 当前目标缓冲深度 */
    pa_usec_t timestamp;          /* 已交给 AAudio 的音频“播完”时刻 */
    pa_usec_t last_start_usec;    /* 上次 requestStart 的时刻，用于限速 */
    pa_memchunk memchunk;         /* 已从 PA 取到、但还没写进 AAudio 的尾巴 */

    AAudioStreamBuilder *builder;
    AAudioStream *stream;
    pa_sample_spec ss;

    pa_atomic_t shutdown;         /* 进入销毁流程 */
    pa_atomic_t stream_dead;      /* 流已断开 / 写失败，需要重建 */

    pa_defer_event *rebuild_defer; /* RT 线程请求主线程立刻重建流 */
    pa_time_event *rebuild_timer;  /* 重建失败后的 1s 重试，只在主线程用 */

    bool mq_inited;               /* pa_thread_mq_init 成功过，才能 pa_thread_mq_done */
};

static const char* const valid_modargs[] = {
    "sink_name",
    "sink_properties",
    "format",
    "rate",
    "channels",
    "channel_map",
    "latency",
    "pm",
    "buffer_frames",
    "write_timeout_usec",
    NULL
};

void pa__done(pa_module *m);

/* ---------------- AAudio 流管理 ---------------- */

static void aaudio_close_stream(struct userdata *u) {
    if (u->stream) {
        AAudioStream_close(u->stream);
        u->stream = NULL;
    }
    if (u->builder) {
        AAudioStreamBuilder_delete(u->builder);
        u->builder = NULL;
    }
}

static int pa_open_aaudio_stream(struct userdata *u) {
    bool want_float;
    aaudio_format_t format;
    pa_sample_spec *ss = &u->ss;
    aaudio_result_t res;

    pa_assert(!u->stream);

    res = AAudio_createStreamBuilder(&u->builder);
    if (res != AAUDIO_OK) {
        pa_log("AAudio_createStreamBuilder() failed: %d", (int) res);
        return -1;
    }

    AAudioStreamBuilder_setDirection(u->builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setPerformanceMode(
        u->builder, (aaudio_performance_mode_t) (AAUDIO_PERFORMANCE_MODE_NONE + u->pm));

    /* 关键差异：一个 callback 都不注册（data / error 都不设）。
       - 没有 data callback，AAudio 就不会从自己的线程里向我们要数据，
         数据全部由我们的 RT 线程主动 write() 推下去；
       - 没有 error callback，断流 / 被抢占一律通过 write() 的返回值发现，
         彻底避免了“回调线程碰 PA 对象”这一类跨线程问题。 */

    want_float = ss->format > PA_SAMPLE_S16BE;
    ss->format = want_float ? PA_SAMPLE_FLOAT32LE : PA_SAMPLE_S16LE;
    format = want_float ? AAUDIO_FORMAT_PCM_FLOAT : AAUDIO_FORMAT_PCM_I16;
    AAudioStreamBuilder_setFormat(u->builder, format);

    AAudioStreamBuilder_setSampleRate(u->builder, (int32_t) ss->rate);
    AAudioStreamBuilder_setChannelCount(u->builder, (int32_t) ss->channels);

    if (u->buffer_frames > 0)
        AAudioStreamBuilder_setBufferCapacityInFrames(u->builder, (int32_t) u->buffer_frames);

    res = AAudioStreamBuilder_openStream(u->builder, &u->stream);
    AAudioStreamBuilder_delete(u->builder);
    u->builder = NULL;

    if (res != AAUDIO_OK) {
        u->stream = NULL;
        pa_log("AAudioStreamBuilder_openStream() failed: %d", (int) res);
        return -1;
    }

    ss->rate = (uint32_t) AAudioStream_getSampleRate(u->stream);
    u->frame_size = pa_frame_size(ss);

    pa_log_info("AAudio sink: stream opened, %s rate=%u frames/block=%d buffer=%d",
                pa_sample_format_to_string(ss->format), ss->rate,
                (int) AAudioStream_getFramesPerBurst(u->stream),
                (int) AAudioStream_getBufferSizeInFrames(u->stream));

    return 0;
}

/* 请求停止并等待真正进入 STOPPED（requestStop 是异步的） */
static bool stream_stop_and_wait(struct userdata *u, pa_usec_t timeout_usec) {
    aaudio_stream_state_t cur, next;
    pa_usec_t spent = 0;
    const pa_usec_t step_usec = 5 * PA_USEC_PER_MSEC;

    if (!u->stream)
        return true;

    cur = AAudioStream_getState(u->stream);
    if (cur == AAUDIO_STREAM_STATE_STOPPED ||
        cur == AAUDIO_STREAM_STATE_CLOSED ||
        cur == AAUDIO_STREAM_STATE_CLOSING ||
        cur == AAUDIO_STREAM_STATE_UNINITIALIZED ||
        cur == AAUDIO_STREAM_STATE_UNKNOWN ||
        cur == AAUDIO_STREAM_STATE_OPEN ||          /* 还没 start 过，无需 stop */
        cur == AAUDIO_STREAM_STATE_DISCONNECTED)    /* 已经断了，stop 无意义 */
        return true;

    if (AAudioStream_requestStop(u->stream) == AAUDIO_OK)
        pa_log_debug("AAudio sink: stop requested (state=%d)", (int) cur);

    cur = AAUDIO_STREAM_STATE_STOPPING;
    /* 循环次数由 timeout_usec / step_usec 硬性封顶，绝不可能是死循环。
       waitForStateChange 返回 TIMEOUT 只代表“这一小段内没人改状态”，
       属于正常抖动，要继续等下一段；只有硬错误才跳出。 */
    while (spent < timeout_usec) {
        aaudio_result_t r;

        next = cur;
        r = AAudioStream_waitForStateChange(u->stream, cur, &next, (int64_t) step_usec * 1000);

        if (r == AAUDIO_ERROR_TIMEOUT) {
            spent += step_usec;
            continue;
        }

        if (r != AAUDIO_OK)
            break;

        if (next == AAUDIO_STREAM_STATE_STOPPED || next == AAUDIO_STREAM_STATE_CLOSED) {
            pa_log_debug("AAudio sink: stopped (state=%d)", (int) next);
            return true;
        }

        if (next == AAUDIO_STREAM_STATE_DISCONNECTED) {
            /* 已经断开，等不到 STOPPED，交给调用方继续后面流程 */
            pa_log_info("AAudio sink: stream disconnected while stopping");
            return true;
        }

        cur = next;
        spent += step_usec;
    }

    pa_log_warn("AAudio sink: stream did not reach STOPPED within %lu us",
                (unsigned long) timeout_usec);
    return false;
}

/* 只有 STARTED 状态才能 write。OPEN / STOPPED / STOPPING / PAUSED / PAUSING
   都还没在跑，统一尝试 requestStart 拉回 STARTED；CLOSED / CLOSING /
   DISCONNECTED 视为死流，标记重建。

   注意：这里不能只处理 OPEN。流只要被 stop 过一次（sink 挂起，或 AAudio 侧
   因 underrun / 路由切换自行停止），状态就是 STOPPED，之后再没有任何路径会
   把它拉起来 —— sink 永远不调 pa_sink_render()，sink-input 的队列一路堆到
   秒级，表现为“有流、无声音、延迟报几毫秒”。 */
#define START_RETRY_USEC (100 * PA_USEC_PER_MSEC)

static bool stream_can_write(struct userdata *u) {
    aaudio_stream_state_t st;
    pa_usec_t now;

    if (!u->stream)
        return false;
    if (pa_atomic_load(&u->shutdown))
        return false;
    if (pa_atomic_load(&u->stream_dead))
        return false;

    st = AAudioStream_getState(u->stream);

    if (st == AAUDIO_STREAM_STATE_STARTED)
        return true;

    if (st == AAUDIO_STREAM_STATE_STARTING)
        return false;

    if (st == AAUDIO_STREAM_STATE_CLOSED ||
        st == AAUDIO_STREAM_STATE_CLOSING ||
        st == AAUDIO_STREAM_STATE_DISCONNECTED) {
        pa_log_info("AAudio sink: stream unusable (state=%d), requesting rebuild", (int) st);
        pa_atomic_store(&u->stream_dead, 1);
        if (!pa_atomic_load(&u->shutdown) && u->rebuild_defer)
            u->core->mainloop->defer_enable(u->rebuild_defer, 1);
        return false;
    }

    /* OPEN / STOPPED / STOPPING / PAUSED / PAUSING：补一次 start，限速防止
       在 RT 线程里每 5ms 撞一次 AAudio。 */
    now = pa_rtclock_now();
    if (u->last_start_usec != 0 && now - u->last_start_usec < START_RETRY_USEC)
        return false;
    u->last_start_usec = now;

    if (AAudioStream_requestStart(u->stream) == AAUDIO_OK)
        pa_log_info("AAudio sink: requestStart from state %d", (int) st);
    else
        pa_log_debug("AAudio sink: requestStart failed (state=%d)", (int) st);

    return false;
}

/*
 * 把一段连续内存写进 AAudio。
 * 返回实际写入的字节数；<0 表示硬错误（断流等），调用方需要挂起 sink。
 *
 * timeout 用有限值而不是 0：AAudio 里 0 表示“无限等待”，
 * 会给不了线程机会检查 shutdown / 消息，这里统一用有限超时后重试。
 */
static int aaudio_write_all(struct userdata *u, const void *data, size_t bytes) {
    const uint8_t *p = data;
    size_t off = 0;

    /* frame_size 为 0 会让下面的除法直接除零崩掉，先挡一次 */
    if (!u->stream || u->frame_size == 0)
        return -1;

    while (off < bytes) {
        int32_t frames;
        aaudio_result_t res;

        /* 卸载流程已开始：不要再往下写，尽快退出让主线程收尾 */
        if (pa_atomic_load(&u->shutdown))
            break;

        frames = (int32_t) ((bytes - off) / u->frame_size);
        if (frames <= 0)
            break;

        res = AAudioStream_write(u->stream, p + off, frames,
                                 (int64_t) u->write_timeout_usec * 1000);

        if (res < 0) {
            if (res == AAUDIO_ERROR_DISCONNECTED) {
                pa_log_info("AAudio sink: stream disconnected while writing");
                return -1;
            }
            if (res == AAUDIO_ERROR_TIMEOUT) {
                /* 缓冲暂时满：把已写部分交回去，本轮到此为止 */
                break;
            }
            if (res == AAUDIO_ERROR_INVALID_STATE) {
                /* 还没完全 STARTED：本轮放弃，下一轮重试 */
                break;
            }
            pa_log("AAudio sink: AAudioStream_write() failed: %d", (int) res);
            return -1;
        }

        if (res == 0)
            /* 一帧都没写进去：立刻结束本轮，交给上层用 RETRY_USEC 退避，
               这里绝不能 continue，否则就是空转死循环 */
            break;

        off += (size_t) res * u->frame_size;
    }

    return (int) off;
}

/* ---------------- sink 消息 ---------------- */

static int sink_process_msg(pa_msgobject *o, int code, void *data, int64_t offset, pa_memchunk *chunk) {
    struct userdata *u = PA_SINK(o)->userdata;

    pa_assert(u);

    switch (code) {
        case PA_SINK_MESSAGE_GET_LATENCY: {
            pa_usec_t now;

            now = pa_rtclock_now();
            *((int64_t *) data) = (int64_t) u->timestamp - (int64_t) now;

            return 0;
        }
    }

    return pa_sink_process_msg(o, code, data, offset, chunk);
}

/* ---------------- IO 线程 ---------------- */

static void sink_recalculate_max_request_and_rewind(pa_sink *s) {
    struct userdata *u;
    size_t nbytes, align;

    pa_sink_assert_ref(s);
    pa_assert_se(u = s->userdata);

    nbytes = pa_usec_to_bytes(u->block_usec, &s->sample_spec);
    align = u->frame_size > 0 ? u->frame_size : 1;
    nbytes = (nbytes / align) * align;
    if (nbytes < align)
        nbytes = align;

    /* 与 module-null-sink 保持一致：rewind 能力声明为 block_usec，
       实际 rewind 走 process_rewind() 调整虚拟时间轴 */
    pa_sink_set_max_rewind_within_thread(s, nbytes);
    pa_sink_set_max_request_within_thread(s, nbytes);
}

/*
 * 与 module-null-sink 完全一致的 rewind 处理：rewind_requested 时把
 * 已声明“已消耗”的虚拟时间轴往回拨，最多拨到当前时间点为止。
 */
static void process_rewind(struct userdata *u, pa_usec_t now) {
    size_t rewind_nbytes, in_buffer;
    pa_usec_t delay;

    pa_assert(u);

    rewind_nbytes = u->sink->thread_info.rewind_nbytes;

    if (!PA_SINK_IS_OPENED(u->sink->thread_info.state) || rewind_nbytes <= 0)
        goto do_nothing;

    if (u->timestamp <= now)
        goto do_nothing;

    delay = u->timestamp - now;
    in_buffer = pa_usec_to_bytes(delay, &u->sink->sample_spec);

    if (in_buffer <= 0)
        goto do_nothing;

    if (rewind_nbytes > in_buffer)
        rewind_nbytes = in_buffer;

    pa_sink_process_rewind(u->sink, rewind_nbytes);
    u->timestamp -= pa_bytes_to_usec(rewind_nbytes, &u->sink->sample_spec);

    pa_log_debug("AAudio sink: rewound %lu bytes", (unsigned long) rewind_nbytes);
    return;

do_nothing:
    pa_sink_process_rewind(u->sink, 0);
}

/*
 * 从 PA 拉数据，再写进 AAudio。
 *
 * 和 module-null-sink 的关键区别：null-sink 把 chunk 直接扔掉，所以“取多少 =
 * 消耗多少”。这里要靠 AAudio 真正把字节吃掉，写不完的部分必须留着下一轮继续，
 * 不能丢弃 —— 一旦丢弃，向 PA 取数的速率就会高于实际播放速率，客户端的
 * memblockq 会被反复拉空，日志里刷满
 * "Requesting rewind due to end of underrun"，播放也会被撕成碎片。
 */
static void drop_pending(struct userdata *u) {
    if (u->memchunk.memblock) {
        pa_memblock_unref(u->memchunk.memblock);
        pa_memchunk_reset(&u->memchunk);
    }
}

static void process_render(struct userdata *u, pa_usec_t now) {
    pa_assert(u);

    while (u->timestamp < now + u->block_usec) {
        size_t request_size, align;
        pa_usec_t adv;
        int written;

        if (PA_UNLIKELY(pa_atomic_load(&u->shutdown)))
            return;

        if (!u->memchunk.memblock) {
            request_size = pa_usec_to_bytes(now + u->block_usec - u->timestamp, &u->sink->sample_spec);
            request_size = PA_MIN(request_size, u->sink->thread_info.max_request);

            align = u->frame_size > 0 ? u->frame_size : 1;
            request_size = (request_size / align) * align;
            if (request_size < align)
                request_size = align;

            pa_sink_render(u->sink, request_size, &u->memchunk);
            if (!u->memchunk.memblock) {
                u->timestamp = now + RETRY_USEC;
                return;
            }
        }

        written = aaudio_write_all(u,
                                   (const uint8_t *) pa_memblock_acquire(u->memchunk.memblock) + u->memchunk.index,
                                   u->memchunk.length);
        pa_memblock_release(u->memchunk.memblock);

        if (written < 0) {
            /* 硬错误：标记后请主线程重建流，RT 线程马上收手，不再碰这条流 */
            pa_log_info("AAudio sink: write failed, requesting stream rebuild");
            drop_pending(u);
            pa_atomic_store(&u->stream_dead, 1);
            /* shutdown 之后 defer 事件可能已被释放，必须先看标志再碰指针 */
            if (!pa_atomic_load(&u->shutdown) && u->rebuild_defer)
                u->core->mainloop->defer_enable(u->rebuild_defer, 1);
            u->timestamp = now;
            return;
        }

        if (written == 0) {
            /* 一点都没写进去（缓冲满 / 尚未 STARTED）：数据留着，稍后退避重试 */
            u->timestamp = now + RETRY_USEC;
            return;
        }

        u->memchunk.index += (size_t) written;
        u->memchunk.length -= (size_t) written;

        /* 写入量换算成时间前进量。理论上至少一帧 > 1us；万一取整成 0，
           这里兜底成 1us，保证 while 的推进条件一定成立 —— 这是防死循环的关键。 */
        adv = pa_bytes_to_usec((size_t) written, &u->sink->sample_spec);
        if (adv == 0)
            adv = 1;
        u->timestamp += adv;

        if (u->memchunk.length > 0)
            /* 部分写入：剩下的下一轮接着写，绝不丢 */
            return;

        pa_memblock_unref(u->memchunk.memblock);
        pa_memchunk_reset(&u->memchunk);
    }
}

static int sink_set_state_in_io_thread_cb(pa_sink *s, pa_sink_state_t new_state, pa_suspend_cause_t new_suspend_cause) {
    struct userdata *u;

    pa_assert(s);
    pa_assert_se(u = s->userdata);

    if (s->thread_info.state == PA_SINK_SUSPENDED || s->thread_info.state == PA_SINK_INIT) {
        if (PA_SINK_IS_OPENED(new_state)) {
            /* 从挂起恢复：把时间轴对齐到现在，不要“补播”挂起期间的数据 */
            u->timestamp = pa_rtclock_now();
            u->last_start_usec = 0;

            if (!pa_atomic_load(&u->stream_dead) && u->stream) {
                /* 流已经死掉就不去 start 它，交给主线程的 rebuild 路径处理，
                   否则每次 resume 都白刷一条失败日志 */
                if (AAudioStream_requestStart(u->stream) == AAUDIO_OK)
                    pa_log_info("AAudio sink: Resumed (Start requested)");
                else
                    pa_log("AAudio sink: AAudioStream_requestStart() failed");
            }

            /* 必须在第一块数据渲染之前刷新 max_request / max_rewind */
            sink_recalculate_max_request_and_rewind(s);
        }
    }

    if (PA_SINK_IS_OPENED(s->thread_info.state) &&
        (new_state == PA_SINK_SUSPENDED || new_state == PA_SINK_UNLINKED)) {

        /* 挂起 / 卸载：只 stop，不 close（close 只出现在卸载和流重建两处） */
        u->timestamp = pa_rtclock_now();
        drop_pending(u);           /* 尾巴已经过期，恢复后从新数据开始 */
        stream_stop_and_wait(u, 100 * PA_USEC_PER_MSEC);
        pa_log_info("AAudio sink: Suspended (STOPPED, stream kept open)");
    }

    return 0;
}

static void sink_update_requested_latency_cb(pa_sink *s) {
    struct userdata *u;

    pa_sink_assert_ref(s);
    pa_assert_se(u = s->userdata);

    u->block_usec = pa_sink_get_requested_latency_within_thread(s);

    if (u->block_usec == (pa_usec_t) -1 || u->block_usec == 0)
        u->block_usec = s->thread_info.max_latency;

    if (u->block_usec > MAX_BLOCK_USEC)
        u->block_usec = MAX_BLOCK_USEC;
    if (u->block_usec < RETRY_USEC * 2)
        u->block_usec = RETRY_USEC * 2;

    sink_recalculate_max_request_and_rewind(s);
}

static void sink_reconfigure_cb(pa_sink *s, pa_sample_spec *spec, bool passthrough) {
    struct userdata *u = s->userdata;

    pa_assert(u);

    /* AAudio 流已按固定格式打开，无法真重配；保持自己的 spec 并回写，
       让 PA 侧继续按我们的格式做重采样 */
    *spec = u->ss;
    s->sample_spec = u->ss;

    pa_log_debug("AAudio sink: reconfigure requested, keeping %s %uch %uHz",
                 pa_sample_format_to_string(u->ss.format),
                 (unsigned) u->ss.channels, (unsigned) u->ss.rate);
}

static void thread_func(void *userdata) {
    struct userdata *u = userdata;

    pa_assert(u);

    pa_log_debug("Thread starting up");

    pa_thread_mq_install(&u->thread_mq);

    u->timestamp = pa_rtclock_now();

    for (;;) {
        pa_usec_t now = 0;
        int ret;

        if (PA_SINK_IS_OPENED(u->sink->thread_info.state))
            now = pa_rtclock_now();

        if (PA_UNLIKELY(u->sink->thread_info.rewind_requested))
            process_rewind(u, now);

        if (PA_SINK_IS_OPENED(u->sink->thread_info.state)) {
            if (u->timestamp <= now) {
                if (stream_can_write(u))
                    process_render(u, now);
                else
                    /* 流还没 STARTED 时短等重试；已经死掉则按块长等待，
                       等主线程重建流，不要高频空转 */
                    u->timestamp = now + (pa_atomic_load(&u->stream_dead) ? u->block_usec : RETRY_USEC);

                if (u->timestamp < now + RETRY_USEC)
                    u->timestamp = now + RETRY_USEC;
            }

            pa_rtpoll_set_timer_absolute(u->rtpoll, u->timestamp);
        } else
            pa_rtpoll_set_timer_disabled(u->rtpoll);

        /* Hmm, nothing to do. Let's sleep */
        if ((ret = pa_rtpoll_run(u->rtpoll)) < 0)
            goto fail;

        if (ret == 0)
            goto finish;
    }

fail:
    /* 非正常退出：继续处理消息直到收到 SHUTDOWN，让主线程完成卸载 */
    pa_asyncmsgq_post(u->thread_mq.outq, PA_MSGOBJECT(u->core),
                      PA_CORE_MESSAGE_UNLOAD_MODULE, u->module, 0, NULL, NULL);
    pa_asyncmsgq_wait_for(u->thread_mq.inq, PA_MESSAGE_SHUTDOWN);

finish:
    pa_log_debug("Thread shutting down");
}

/* ---------------- 主线程侧 ---------------- */

/* 重建失败后的重试间隔：给设备一个回来的时间，也防止 tight loop 反复 openStream */
#define REBUILD_RETRY_USEC (1 * PA_USEC_PER_SEC)

static void arm_rebuild_retry(struct userdata *u) {
    struct timeval tv;

    if (!u->rebuild_timer)
        return;

    pa_gettimeofday(&tv);
    pa_timeval_add(&tv, REBUILD_RETRY_USEC);
    u->core->mainloop->time_restart(u->rebuild_timer, &tv);
}

/*
 * 关闭死流并重建，只在主线程调用。
 *
 * 和 RT 线程的约定：RT 在写失败时先置 stream_dead=1 再返回，之后所有会
 * 触碰 u->stream 的入口（stream_can_write / aaudio_write_all / process_render）
 * 都先检查这个标志并让路。所以主线程 close 时不会有人在用这条流。
 */
static void rebuild_stream(struct userdata *u) {
    uint32_t old_rate;

    pa_assert(u);

    if (!u->sink || pa_atomic_load(&u->shutdown))
        return;
    if (!pa_atomic_load(&u->stream_dead))
        return;

    /* 取消可能还挂着的重试 */
    if (u->rebuild_timer)
        u->core->mainloop->time_restart(u->rebuild_timer, NULL);

    old_rate = u->ss.rate;

    pa_log_info("AAudio sink: rebuilding dead stream");
    aaudio_close_stream(u);

    if (pa_open_aaudio_stream(u) < 0) {
        /* 设备还没回来：保持 stream_dead=1，1 秒后再试，绝不紧循环重开 */
        pa_log("AAudio sink: rebuild failed, retry in 1s");
        arm_rebuild_retry(u);
        return;
    }

    pa_atomic_store(&u->stream_dead, 0);

    if (u->ss.rate != old_rate) {
        /* 新流采样率和原来不一致：必须让 core 重新协商，
           否则后面按旧的 sample_spec 换算时间轴会算错 */
        u->sink->alternate_sample_rate = u->ss.rate;
        pa_sink_reconfigure(u->sink, &u->ss, false);
        u->sink->default_sample_rate = u->ss.rate;
    }
}

static void rebuild_timer_cb(pa_mainloop_api *a, pa_time_event *e, const struct timeval *tv, void *userdata) {
    struct userdata *u = userdata;

    pa_assert(u);

    /* 一次性事件，先关掉 */
    a->time_restart(e, NULL);

    rebuild_stream(u);
}

static void rebuild_defer_cb(pa_mainloop_api *a, pa_defer_event *e, void *userdata) {
    struct userdata *u = userdata;

    pa_assert(u);

    a->defer_enable(e, 0);

    rebuild_stream(u);
}

/* 主线程的状态回调：不在状态迁移过程中重入重建（容易和 core 的状态机打架），
   只把活交给 defer，下一个主循环迭代再执行 */
static int sink_set_state_in_main_thread_cb(pa_sink *s, pa_sink_state_t state, pa_suspend_cause_t suspend_cause) {
    struct userdata *u = s->userdata;

    pa_assert(u);

    if (pa_atomic_load(&u->shutdown))
        return 0;

    if (PA_SINK_IS_OPENED(state) && pa_atomic_load(&u->stream_dead) && u->rebuild_defer)
        u->core->mainloop->defer_enable(u->rebuild_defer, 1);

    return 0;
}

/* ---------------- 模块入口 ---------------- */

int pa__init(pa_module *m) {
    struct userdata *u = NULL;
    pa_sample_spec ss;
    pa_channel_map map;
    pa_modargs *ma = NULL;
    pa_sink_new_data data;
    size_t nbytes;

    pa_assert(m);

    if (!(ma = pa_modargs_new(m->argument, valid_modargs))) {
        pa_log("Failed to parse module arguments.");
        goto fail;
    }

    ss = m->core->default_sample_spec;
    map = m->core->default_channel_map;
    if (pa_modargs_get_sample_spec_and_channel_map(ma, &ss, &map, PA_CHANNEL_MAP_DEFAULT) < 0) {
        pa_log("Invalid sample format specification or channel map");
        goto fail;
    }

    m->userdata = u = pa_xnew0(struct userdata, 1);
    u->core = m->core;
    u->module = m;
    u->ss = ss;
    u->rtpoll = pa_rtpoll_new();
    if (!u->rtpoll) {
        pa_log("pa_rtpoll_new() failed.");
        goto fail;
    }
    u->block_usec = DEFAULT_BLOCK_USEC;
    u->write_timeout_usec = DEFAULT_WRITE_TIMEOUT_USEC;

    pa_atomic_store(&u->shutdown, 0);
    pa_atomic_store(&u->stream_dead, 0);

    pa_modargs_get_value_u32(ma, "latency", &u->latency_ms);
    if (u->latency_ms > 0) {
        u->block_usec = (pa_usec_t) u->latency_ms * PA_USEC_PER_MSEC;
        if (u->block_usec > MAX_BLOCK_USEC)
            u->block_usec = MAX_BLOCK_USEC;
    }

    /* pm 是相对 AAUDIO_PERFORMANCE_MODE_NONE 的偏移，和旧模块保持一致：
       0 = NONE（常规路径），2 = LOW_LATENCY。
       AAudio 的枚举是 NONE=10 / POWER_SAVING=11 / LOW_LATENCY=12，
       超出 0..2 会传进一个非法枚举值，openStream 直接报错，这里先夹住。 */
    u->pm = 0;
    pa_modargs_get_value_u32(ma, "pm", &u->pm);
    if (u->pm > AAUDIO_PERFORMANCE_MODE_LOW_LATENCY - AAUDIO_PERFORMANCE_MODE_NONE) {
        pa_log("pm=%u out of range, clamped to 2 (low_latency)", u->pm);
        u->pm = AAUDIO_PERFORMANCE_MODE_LOW_LATENCY - AAUDIO_PERFORMANCE_MODE_NONE;
    }

    pa_modargs_get_value_u32(ma, "buffer_frames", &u->buffer_frames);
    pa_modargs_get_value_u32(ma, "write_timeout_usec", &u->write_timeout_usec);
    if (u->write_timeout_usec == 0)
        u->write_timeout_usec = DEFAULT_WRITE_TIMEOUT_USEC;
    /* 单次 write 就是在 IO 线程里阻塞，超时给太大会让 RT 线程长时间无法应答
       SET_STATE / SHUTDOWN，表现为卸载卡死。上限夹到 250ms。 */
    if (u->write_timeout_usec > MAX_WRITE_TIMEOUT_USEC) {
        pa_log("write_timeout_usec=%u too large, clamped to %u",
               u->write_timeout_usec, (unsigned) MAX_WRITE_TIMEOUT_USEC);
        u->write_timeout_usec = MAX_WRITE_TIMEOUT_USEC;
    }

    if (pa_thread_mq_init(&u->thread_mq, m->core->mainloop, u->rtpoll) < 0) {
        pa_log("pa_thread_mq_init() failed.");
        goto fail;
    }
    u->mq_inited = true;

    if (pa_open_aaudio_stream(u) < 0)
        goto fail;

    pa_sink_new_data_init(&data);
    data.driver = __FILE__;
    data.module = m;
    pa_sink_new_data_set_name(&data, pa_modargs_get_value(ma, "sink_name", DEFAULT_SINK_NAME));
    pa_sink_new_data_set_sample_spec(&data, &u->ss);
    pa_sink_new_data_set_alternate_sample_rate(&data, u->ss.rate);
    pa_sink_new_data_set_channel_map(&data, &map);
    pa_proplist_sets(data.proplist, PA_PROP_DEVICE_DESCRIPTION, _("AAudio Output (write)"));
    pa_proplist_sets(data.proplist, PA_PROP_DEVICE_CLASS, "abstract");

    if (pa_modargs_get_proplist(ma, "sink_properties", data.proplist, PA_UPDATE_REPLACE) < 0) {
        pa_log("Invalid properties");
        pa_sink_new_data_done(&data);
        goto fail;
    }

    u->sink = pa_sink_new(m->core, &data, PA_SINK_LATENCY | PA_SINK_DYNAMIC_LATENCY);
    pa_sink_new_data_done(&data);

    if (!u->sink) {
        pa_log("Failed to create sink object.");
        goto fail;
    }

    u->sink->parent.process_msg = sink_process_msg;
    u->sink->set_state_in_main_thread = sink_set_state_in_main_thread_cb;
    u->sink->set_state_in_io_thread = sink_set_state_in_io_thread_cb;
    u->sink->update_requested_latency = sink_update_requested_latency_cb;
    u->sink->reconfigure = sink_reconfigure_cb;
    u->sink->userdata = u;

    pa_sink_set_asyncmsgq(u->sink, u->thread_mq.inq);
    pa_sink_set_rtpoll(u->sink, u->rtpoll);

    nbytes = pa_usec_to_bytes(u->block_usec, &u->sink->sample_spec);
    if (nbytes < u->frame_size)
        nbytes = u->frame_size;

    pa_sink_set_max_rewind(u->sink, nbytes);
    pa_sink_set_max_request(u->sink, nbytes);
    pa_sink_set_latency_range(u->sink, 0, u->block_usec);

    /* 供 IO 线程请求主线程重建流用（defer 负责立即尝试，time 事件负责失败后重试） */
    u->rebuild_defer = m->core->mainloop->defer_new(m->core->mainloop, rebuild_defer_cb, u);
    if (!u->rebuild_defer) {
        pa_log("Failed to create defer event.");
        goto fail;
    }
    m->core->mainloop->defer_enable(u->rebuild_defer, 0);

    u->rebuild_timer = m->core->mainloop->time_new(m->core->mainloop, NULL, rebuild_timer_cb, u);
    if (!u->rebuild_timer) {
        pa_log("Failed to create timer event.");
        goto fail;
    }

    if (!(u->thread = pa_thread_new("aaudio-sink", thread_func, u))) {
        pa_log("Failed to create thread.");
        goto fail;
    }

    pa_sink_put(u->sink);

    pa_modargs_free(ma);

    return 0;

fail:
    if (ma)
        pa_modargs_free(ma);

    pa__done(m);

    return -1;
}

int pa__get_n_used(pa_module *m) {
    struct userdata *u;

    pa_assert(m);
    pa_assert_se(u = m->userdata);

    return pa_sink_linked_by(u->sink);
}

void pa__done(pa_module *m) {
    struct userdata *u;

    pa_assert(m);

    if (!(u = m->userdata))
        return;

    drop_pending(u);

    /* 1) 先立旗：此后任何回调 / defer 都不再碰 PA 对象，IO 线程也不再写流 */
    pa_atomic_store(&u->shutdown, 1);

    if (u->rebuild_defer) {
        m->core->mainloop->defer_free(u->rebuild_defer);
        u->rebuild_defer = NULL;
    }

    if (u->rebuild_timer) {
        m->core->mainloop->time_free(u->rebuild_timer);
        u->rebuild_timer = NULL;
    }

    /* 2) 摘掉 sink：IO 线程仍然活着，能应答 SET_STATE，不会再冒出新数据。
          若 IO 线程没建起来（init 失败路径），必须先摘 asyncmsgq，
          否则 pa_sink_unlink() 里那条 asyncmsgq_send 会等一个永远没人处理的消息
          —— 直接的死锁。 */
    if (u->sink) {
        if (!u->thread)
            pa_sink_set_asyncmsgq(u->sink, NULL);

        pa_sink_unlink(u->sink);
    }

    /* 3) 停流。此时没有 data callback，唯一写者是 RT 线程；
       unlink 时的 SET_STATE 已经让 IO 线程把流停在 STOPPED，
       这里只是兜底再确认一次，超时给足，别在半路 close。 */
    stream_stop_and_wait(u, 2 * PA_USEC_PER_SEC);

    /* 4) 停 RT 线程，顺序与 module-null-sink 一致 */
    if (u->thread) {
        pa_asyncmsgq_send(u->thread_mq.inq, NULL, PA_MESSAGE_SHUTDOWN, NULL, 0, NULL);
        pa_thread_free(u->thread);
        u->thread = NULL;
    }

    /* 5) 线程已退出，这时才能拆线程消息队列 */
    if (u->mq_inited) {
        pa_thread_mq_done(&u->thread_mq);
        u->mq_inited = false;
    }

    /* 6) 没有并发写者了，close 才是安全的 */
    aaudio_close_stream(u);

    /* 7) sink 的 thread_info 还引用 rtpoll，所以必须先在 sink 之后释放 rtpoll */
    if (u->sink) {
        pa_sink_unref(u->sink);
        u->sink = NULL;
    }

    if (u->rtpoll) {
        pa_rtpoll_free(u->rtpoll);
        u->rtpoll = NULL;
    }

    pa_xfree(u);
    m->userdata = NULL;
}
