/***
  module-aaudio-sink.c —— Android AAudio sink（普通模式 / 阻塞写，非 mmap）

  重写设计模型（仿照 PulseAudio 中行为最接近的 module-pipe-sink timing 模式 /
  module-oss 阻塞写设备）：

  1. 节拍（同 module-null-sink / module-pipe-sink 的 use_system_clock_for_timing）：
     每个节拍渲染“刚好一个 block_usec 大小的块”并交给 AAudio；
     下一节拍时间戳 = 本块开始时刻 + 本块时长。
     不再使用 while (timestamp < now + block) 的“追赶式”渲染 —— 之前每次被
     调度延迟 δ 都会多消费 40ms+δ 的音频，累计使 sink 消费速度高于实时，最终把
     客户端（VLC 默认 tlength=120ms）抽干并永久处于欠载刷屏状态。
  2. 写设备（同 module-oss）：每次只调用一次 AAudioStream_write(..., timeout)；
     写不完的尾巴留在 pending memchunk 里，RETRY 后继续写，绝不丢数据，
     也未写完前不再向 PA 取下一块数据。
  3. rewind（同 module-oss / module-pipe-sink 默认模式）：AAudio 无法回退已经
     交给设备的数据，所以 max_rewind = 0；收到 rewind_requested 时只调用
     pa_sink_process_rewind(sink, 0)，不伪造时间轴、不做“假 rewind”。
  4. 生命周期：不注册任何 AAudio 回调（无 data/error callback）。suspend 时
     requestStop（不 close），resume 时 requestStart；写返回 DISCONNECTED/CLOSED
     等硬错误时由 IO 线程置 stream_dead 并 defer 到主线程重建，失败 1s 重试。
  5. 延迟：优先 AAudioStream_getTimestamp()，失败用 framesWritten - framesRead，
     再失败退回 block_usec。

  与 module-aaudio-mmap-sink.c（共享缓冲 / data callback 零拷贝）互补。
***/

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <time.h>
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

/* 一个节拍向 AAudio 递交的数据块长度 */
#define DEFAULT_BLOCK_USEC (50 * PA_USEC_PER_MSEC)
#define MIN_BLOCK_USEC     (10 * PA_USEC_PER_MSEC)
#define MAX_BLOCK_USEC     (200 * PA_USEC_PER_MSEC)
/* 写 0 帧（AAudio 缓冲暂满 / 状态尚未就绪）后的重试间隔 */
#define RETRY_USEC         (5 * PA_USEC_PER_MSEC)
/* 等 AAudio 流进入 STARTED 状态时的 requestStart 限速 */
#define START_RETRY_USEC   (100 * PA_USEC_PER_MSEC)
/* 流已断开、等主线程重建时的轮询间隔 */
#define REBUILD_POLL_USEC  (100 * PA_USEC_PER_MSEC)
#define DEFAULT_WRITE_TIMEOUT_USEC 100000
#define MAX_WRITE_TIMEOUT_USEC     250000
#define REBUILD_RETRY_USEC         (1 * PA_USEC_PER_SEC)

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

    /* 运行态（仅 IO 线程访问） */
    size_t frame_size;
    pa_usec_t block_usec;         /* 当前块时长 */
    pa_usec_t timestamp;          /* 下一次允许渲染新块的时刻 */
    pa_usec_t block_start;        /* 当前 pending 块开始渲染的时刻 */
    size_t block_len;             /* 当前 pending 块的总字节数 */
    pa_usec_t last_start_usec;    /* 上次 requestStart 的时刻，用于限速 */
    pa_memchunk pending;          /* 已从 PA 取出、尚未全部写进 AAudio 的块 */

    AAudioStreamBuilder *builder;
    AAudioStream *stream;
    pa_sample_spec ss;

    pa_atomic_t shutdown;         /* 进入销毁流程 */
    pa_atomic_t stream_dead;      /* 流已断开 / 写失败，需要主线程重建 */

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

/* ---------------- 小工具 ---------------- */

static size_t block_bytes_for(struct userdata *u, pa_sink *s) {
    size_t nbytes;
    size_t align = u->frame_size > 0 ? u->frame_size : 1;

    nbytes = pa_usec_to_bytes(u->block_usec, &s->sample_spec);
    nbytes = (nbytes / align) * align;
    if (nbytes < align)
        nbytes = align;
    return nbytes;
}

static pa_usec_t frames_to_usec(int64_t frames, int32_t rate) {
    if (frames <= 0 || rate <= 0)
        return 0;
    return (pa_usec_t) ((uint64_t) frames * PA_USEC_PER_SEC / (uint32_t) rate);
}

static void drop_pending(struct userdata *u) {
    if (u->pending.memblock) {
        pa_memblock_unref(u->pending.memblock);
        pa_memchunk_reset(&u->pending);
    }
    u->block_len = 0;
}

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

    /* 不注册 data / error callback：AAudio 不会从自己的线程进入 PA 对象，
       数据完全由 IO 线程阻塞写推下去，错误通过 write 返回值发现。 */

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

    {
        int32_t actual_rate = AAudioStream_getSampleRate(u->stream);
        if (actual_rate > 0)
            ss->rate = (uint32_t) actual_rate;
    }
    u->frame_size = pa_frame_size(ss);

    pa_log_info("AAudio sink: stream opened, %s rate=%u frame_size=%zu "
                "burst=%d bufferSize=%d capacity=%d",
                pa_sample_format_to_string(ss->format), ss->rate, u->frame_size,
                (int) AAudioStream_getFramesPerBurst(u->stream),
                (int) AAudioStream_getBufferSizeInFrames(u->stream),
                (int) AAudioStream_getBufferCapacityInFrames(u->stream));

    return 0;
}

/* 请求停止并等待真正进入 STOPPED（requestStop 是异步的）；循环次数由 timeout 封顶 */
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
        cur == AAUDIO_STREAM_STATE_OPEN ||
        cur == AAUDIO_STREAM_STATE_DISCONNECTED)
        return true;

    if (AAudioStream_requestStop(u->stream) == AAUDIO_OK)
        pa_log_debug("AAudio sink: stop requested (state=%d)", (int) cur);

    cur = AAUDIO_STREAM_STATE_STOPPING;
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

        if (next == AAUDIO_STREAM_STATE_STOPPED ||
            next == AAUDIO_STREAM_STATE_CLOSED ||
            next == AAUDIO_STREAM_STATE_DISCONNECTED) {
            pa_log_debug("AAudio sink: stopped (state=%d)", (int) next);
            return true;
        }

        cur = next;
        spent += step_usec;
    }

    pa_log_warn("AAudio sink: stream did not reach STOPPED within %lu us",
                (unsigned long) timeout_usec);
    return false;
}

static void request_stream_rebuild(struct userdata *u) {
    if (pa_atomic_load(&u->shutdown))
        return;
    pa_atomic_store(&u->stream_dead, 1);
    if (u->rebuild_defer)
        u->core->mainloop->defer_enable(u->rebuild_defer, 1);
}

/* IO 线程：确认流处于 STARTED；需要时（限速）补一次 requestStart */
static bool stream_can_write(struct userdata *u) {
    aaudio_stream_state_t st;
    pa_usec_t now;

    if (!u->stream)
        return false;
    if (pa_atomic_load(&u->shutdown) || pa_atomic_load(&u->stream_dead))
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
        request_stream_rebuild(u);
        return false;
    }

    /* OPEN / STOPPED / STOPPING / PAUSED / PAUSING：限速补 start */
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
 * 单次阻塞写。返回写入帧数：
 *   >0  实际写入的帧数（可能小于请求帧数，调用方保留尾巴）
 *    0  暂时写不进（TIMEOUT / INVALID_STATE / 0 帧），稍后重试，不算错误
 *   -1  硬错误（断流 / 已关闭等），调用方标记 stream_dead 并请主线程重建
 */
static int aaudio_write_once(struct userdata *u, const void *data, size_t bytes) {
    int32_t frames;
    aaudio_result_t res;

    if (!u->stream || u->frame_size == 0)
        return -1;

    frames = (int32_t) (bytes / u->frame_size);
    if (frames <= 0)
        return 0;

    res = AAudioStream_write(u->stream, data, frames,
                             (int64_t) u->write_timeout_usec * 1000);

    if (res >= 0) {
        if (res > frames)
            res = frames;
        return (int) res;
    }

    if (res == AAUDIO_ERROR_TIMEOUT || res == AAUDIO_ERROR_INVALID_STATE)
        return 0;

    pa_log_info("AAudio sink: AAudioStream_write() failed: %d", (int) res);
    return -1;
}

/* ---------------- 延迟计算 ---------------- */

static pa_usec_t get_latency(struct userdata *u) {
    int32_t rate = u->ss.rate > 0 ? (int32_t) u->ss.rate : 44100;
    pa_usec_t lat = 0;

    if (u->stream) {
        int32_t r = AAudioStream_getSampleRate(u->stream);
        int64_t fw, fr, pos = 0, ns = 0;

        if (r > 0)
            rate = r;

        fw = AAudioStream_getFramesWritten(u->stream);
        fr = AAudioStream_getFramesRead(u->stream);

        if (AAudioStream_getTimestamp(u->stream, CLOCK_MONOTONIC, &pos, &ns) == AAUDIO_OK &&
            ns > 0 && pos >= 0 && fw >= 0) {
            int64_t queued = fw > pos ? fw - pos : 0;
            int64_t t_us = ns / 1000;
            int64_t now = (int64_t) pa_rtclock_now();

            /* 在时刻 t_us 已播放到 pos 帧；到 now 又消耗了 (now - t_us) */
            if (t_us > 0 && now > t_us)
                lat = frames_to_usec(queued, rate) > (pa_usec_t) (now - t_us)
                    ? frames_to_usec(queued, rate) - (pa_usec_t) (now - t_us) : 0;
            else {
                lat = frames_to_usec(queued, rate);
                if (t_us > now)
                    lat += (pa_usec_t) (t_us - now);
            }
        } else if (fw >= 0 && fr > 0 && fw > fr) {
            lat = frames_to_usec(fw - fr, rate);
        } else {
            lat = u->block_usec;
        }
    } else
        lat = u->block_usec;

    /* 尚未被 AAudio 接收的尾巴也算在延迟里 */
    if (u->pending.memblock && u->pending.length > 0 && u->frame_size > 0)
        lat += frames_to_usec((int64_t) (u->pending.length / u->frame_size), rate);

    return lat;
}

/* ---------------- sink 消息 ---------------- */

static int sink_process_msg(pa_msgobject *o, int code, void *data, int64_t offset, pa_memchunk *chunk) {
    struct userdata *u = PA_SINK(o)->userdata;

    pa_assert(u);

    switch (code) {
        case PA_SINK_MESSAGE_GET_LATENCY:
            *((int64_t *) data) = (int64_t) get_latency(u);
            return 0;
    }

    return pa_sink_process_msg(o, code, data, offset, chunk);
}

/* ---------------- IO 线程 ---------------- */

static void sink_recalculate_max_request(pa_sink *s) {
    struct userdata *u;

    pa_sink_assert_ref(s);
    pa_assert_se(u = s->userdata);

    /* 与 module-oss / module-pipe-sink 一致：不声明 rewind 能力（max_rewind=0），
       max_request 等于一个块，PA 会给客户端留出 max_request + 2*minreq 的余量。 */
    pa_sink_set_max_request_within_thread(s, block_bytes_for(u, s));
}

/*
 * 渲染/写一个块：
 *   - pending 为空：从 PA 取刚好一个块（pa_sink_render 会返回同样长度的数据，
 *     缺数据时 PA 自动补静音）；
 *   - 写一次 AAudio：写完整块则下一节拍 = 块开始时刻 + 块时长；
 *     部分写则保留尾巴、5ms 后继续写；一帧都写不进则保留、5ms 后重试。
 * 注意：本函数一次最多向 PA 取一个块，绝不做“追赶式”多取。
 */
static void service_render(struct userdata *u, pa_usec_t now) {
    pa_sink *s = u->sink;
    const void *ptr;
    int frames;

    pa_assert(u);
    pa_assert(PA_SINK_IS_LINKED(s->thread_info.state));

    if (!u->pending.memblock) {
        size_t nbytes = block_bytes_for(u, s);

        u->block_start = now;
        u->block_len = 0;

        pa_sink_render(s, nbytes, &u->pending);
        pa_assert(u->pending.memblock);
        pa_assert(u->pending.length > 0);
        u->block_len = u->pending.length;
    }

    ptr = pa_memblock_acquire(u->pending.memblock);
    frames = aaudio_write_once(u,
                               (const uint8_t *) ptr + u->pending.index,
                               u->pending.length);
    pa_memblock_release(u->pending.memblock);

    if (frames < 0) {
        drop_pending(u);
        request_stream_rebuild(u);
        u->timestamp = pa_rtclock_now();
        return;
    }

    if (frames == 0) {
        /* 保留 pending，稍后重试；不推进时间戳到未来，避免丢掉重试机会 */
        u->timestamp = pa_rtclock_now() + RETRY_USEC;
        return;
    }

    {
        size_t written = (size_t) frames * u->frame_size;
        if (written > u->pending.length)
            written = u->pending.length;

        u->pending.index += written;
        u->pending.length -= written;
    }

    if (u->pending.length > 0) {
        /* 部分写：尾巴继续写，5ms 后重试，绝不丢、也不再取新块 */
        u->timestamp = pa_rtclock_now() + RETRY_USEC;
        return;
    }

    pa_memblock_unref(u->pending.memblock);
    pa_memchunk_reset(&u->pending);

    /* 整块写完：下一节拍 = 本块开始时刻 + 本块时长。
       若写阻塞超过块时长，时间戳落在过去，下一轮会立即渲染下一块（由设备的
       接收速度自然限速）；但每次仍只取一块，不会因调度抖动多消耗音频。 */
    u->timestamp = u->block_start + pa_bytes_to_usec(u->block_len, &s->sample_spec);
    u->block_len = 0;
}

static int sink_set_state_in_io_thread_cb(pa_sink *s, pa_sink_state_t new_state, pa_suspend_cause_t new_suspend_cause) {
    struct userdata *u;

    pa_assert(s);
    pa_assert_se(u = s->userdata);

    if (s->thread_info.state == PA_SINK_SUSPENDED || s->thread_info.state == PA_SINK_INIT) {
        if (PA_SINK_IS_OPENED(new_state)) {
            u->timestamp = pa_rtclock_now();
            u->block_start = u->timestamp;
            u->last_start_usec = 0;
            drop_pending(u);

            if (!pa_atomic_load(&u->shutdown) &&
                !pa_atomic_load(&u->stream_dead) && u->stream) {
                if (AAudioStream_requestStart(u->stream) == AAUDIO_OK)
                    pa_log_info("AAudio sink: resumed (Start requested)");
                else
                    pa_log("AAudio sink: AAudioStream_requestStart() failed");
            }

            /* 第一块渲染前刷新 max_request（max_rewind 始终为 0，不设置） */
            sink_recalculate_max_request(s);
        }
    }

    if (PA_SINK_IS_OPENED(s->thread_info.state) &&
        (new_state == PA_SINK_SUSPENDED || new_state == PA_SINK_UNLINKED)) {
        /* 挂起 / 卸载：只 stop，不 close（close 由卸载或重建路径负责） */
        drop_pending(u);
        u->timestamp = pa_rtclock_now();
        u->block_start = u->timestamp;
        stream_stop_and_wait(u, 100 * PA_USEC_PER_MSEC);
        pa_log_info("AAudio sink: suspended (STOPPED, stream kept open)");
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
    if (u->block_usec < MIN_BLOCK_USEC)
        u->block_usec = MIN_BLOCK_USEC;

    sink_recalculate_max_request(s);
}

static void sink_reconfigure_cb(pa_sink *s, pa_sample_spec *spec, bool passthrough) {
    struct userdata *u = s->userdata;

    pa_assert(u);

    /* AAudio 流按固定格式打开，无法真重配；保持自己的 spec 并回写，让 PA 侧重采样 */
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
    u->block_start = u->timestamp;

    for (;;) {
        pa_usec_t now = 0;
        int ret;

        if (PA_SINK_IS_OPENED(u->sink->thread_info.state))
            now = pa_rtclock_now();

        /* AAudio 不能回退已交给设备的数据：同 module-oss，一律按 0 字节 rewind */
        if (PA_UNLIKELY(u->sink->thread_info.rewind_requested))
            pa_sink_process_rewind(u->sink, 0);

        if (PA_SINK_IS_OPENED(u->sink->thread_info.state)) {
            if (u->timestamp <= now) {
                if (stream_can_write(u)) {
                    service_render(u, now);
                } else {
                    if (pa_atomic_load(&u->stream_dead))
                        drop_pending(u);
                    u->timestamp = now + (pa_atomic_load(&u->stream_dead)
                                          ? REBUILD_POLL_USEC : RETRY_USEC);
                }
            }

            pa_rtpoll_set_timer_absolute(u->rtpoll, u->timestamp);
        } else
            pa_rtpoll_set_timer_disabled(u->rtpoll);

        if ((ret = pa_rtpoll_run(u->rtpoll)) < 0)
            goto fail;

        if (ret == 0)
            goto finish;
    }

fail:
    pa_asyncmsgq_post(u->thread_mq.outq, PA_MSGOBJECT(u->core),
                      PA_CORE_MESSAGE_UNLOAD_MODULE, u->module, 0, NULL, NULL);
    pa_asyncmsgq_wait_for(u->thread_mq.inq, PA_MESSAGE_SHUTDOWN);

finish:
    pa_log_debug("Thread shutting down");
}

/* ---------------- 主线程侧：断流重建 ---------------- */

static void arm_rebuild_retry(struct userdata *u) {
    struct timeval tv;

    if (!u->rebuild_timer)
        return;

    pa_gettimeofday(&tv);
    pa_timeval_add(&tv, REBUILD_RETRY_USEC);
    u->core->mainloop->time_restart(u->rebuild_timer, &tv);
}

/* 关闭死流并重建，只在主线程调用。RT 线程只在 !stream_dead 时碰 u->stream，
   主线程只在 stream_dead=1 期间 close/open，开成功后最后清标志。 */
static void rebuild_stream(struct userdata *u) {
    uint32_t old_rate;

    pa_assert(u);

    if (!u->sink || pa_atomic_load(&u->shutdown))
        return;
    if (!pa_atomic_load(&u->stream_dead))
        return;

    if (u->rebuild_timer)
        u->core->mainloop->time_restart(u->rebuild_timer, NULL);

    old_rate = u->ss.rate;

    pa_log_info("AAudio sink: rebuilding dead stream");
    aaudio_close_stream(u);

    if (pa_open_aaudio_stream(u) < 0) {
        pa_log("AAudio sink: rebuild failed, retry in 1s");
        arm_rebuild_retry(u);
        return;
    }

    u->timestamp = pa_rtclock_now();
    u->block_start = u->timestamp;
    pa_atomic_store(&u->stream_dead, 0);

    if (u->ss.rate != old_rate) {
        u->sink->alternate_sample_rate = u->ss.rate;
        pa_sink_reconfigure(u->sink, &u->ss, false);
        u->sink->default_sample_rate = u->ss.rate;
    }
}

static void rebuild_timer_cb(pa_mainloop_api *a, pa_time_event *e, const struct timeval *tv, void *userdata) {
    struct userdata *u = userdata;

    pa_assert(u);
    a->time_restart(e, NULL);
    rebuild_stream(u);
}

static void rebuild_defer_cb(pa_mainloop_api *a, pa_defer_event *e, void *userdata) {
    struct userdata *u = userdata;

    pa_assert(u);
    a->defer_enable(e, 0);
    rebuild_stream(u);
}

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

    m->userdata = u = pa_xnew0(struct userdata, 1);
    u->core = m->core;
    u->module = m;

    u->rtpoll = pa_rtpoll_new();
    if (!u->rtpoll) {
        pa_log("pa_rtpoll_new() failed.");
        goto fail;
    }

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

    u->ss = ss;
    u->block_usec = DEFAULT_BLOCK_USEC;
    u->write_timeout_usec = DEFAULT_WRITE_TIMEOUT_USEC;

    pa_atomic_store(&u->shutdown, 0);
    pa_atomic_store(&u->stream_dead, 0);

    pa_modargs_get_value_u32(ma, "latency", &u->latency_ms);
    if (u->latency_ms > 0)
        u->block_usec = (pa_usec_t) u->latency_ms * PA_USEC_PER_MSEC;
    if (u->block_usec < MIN_BLOCK_USEC)
        u->block_usec = MIN_BLOCK_USEC;
    if (u->block_usec > MAX_BLOCK_USEC)
        u->block_usec = MAX_BLOCK_USEC;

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

    /* max_rewind 保持 0（不调用 pa_sink_set_max_rewind）：AAudio 无法回退已交出的数据 */
    nbytes = block_bytes_for(u, u->sink);
    pa_sink_set_max_request(u->sink, nbytes);
    pa_sink_set_latency_range(u->sink, 0, u->block_usec);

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

    /* 1) 立旗：此后不再补 requestStart / 调度重建 */
    pa_atomic_store(&u->shutdown, 1);

    /* 2) 摘掉 sink：若线程已起，unlink 的 SET_STATE 会由 IO 线程处理（停流）；
          若线程没起（init 失败路径），先断 asyncmsgq 防止 unlink 死等。 */
    if (u->sink) {
        if (!u->thread)
            pa_sink_set_asyncmsgq(u->sink, NULL);

        pa_sink_unlink(u->sink);
    }

    /* 3) 停 RT 线程，等它退出后再拆事件 / 清 pending，避免并发访问 */
    if (u->thread) {
        pa_asyncmsgq_send(u->thread_mq.inq, NULL, PA_MESSAGE_SHUTDOWN, NULL, 0, NULL);
        pa_thread_free(u->thread);
        u->thread = NULL;
    }

    if (u->rebuild_defer) {
        m->core->mainloop->defer_free(u->rebuild_defer);
        u->rebuild_defer = NULL;
    }
    if (u->rebuild_timer) {
        m->core->mainloop->time_free(u->rebuild_timer);
        u->rebuild_timer = NULL;
    }

    if (u->mq_inited) {
        pa_thread_mq_done(&u->thread_mq);
        u->mq_inited = false;
    }

    drop_pending(u);

    /* 4) 线程已退出，没有并发写者，安全停流并 close */
    stream_stop_and_wait(u, 200 * PA_USEC_PER_MSEC);
    aaudio_close_stream(u);

    /* 5) sink 的 thread_info 还引用 rtpoll，必须先释放 sink 再释放 rtpoll */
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