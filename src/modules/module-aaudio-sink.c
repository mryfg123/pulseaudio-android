/***
  This file is part of PulseAudio.

  Copyright 2004-2008 Lennart Poettering

  PulseAudio is free software; you can redistribute it and/or modify
  it under the terms of the GNU Lesser General Public License as published
  by the Free Software Foundation; either version 2.1 of the License,
  or (at your option) any later version.

  PulseAudio is distributed in the hope that it will be useful, but
  WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
  General Public License for more details.

  You should have received a copy of the GNU Lesser General Public License
  along with PulseAudio; if not, see <http://www.gnu.org/licenses/>.
***/

/*
 * Android AAudio sink —— 基于 termux-packages/packages/pulseaudio/
 * module-aaudio-sink.c (作者 Tom Yan) 的 data callback + 共享缓冲零拷贝架构。
 *
 * 在 Termux 原版基础上修复会导致死锁/崩溃/失效的逻辑问题：
 *
 *  1) 原版 state_func_io() 在 PA IO 线程里直接 AAudioStream_close() /
 *     AAudioStream_requestStop()。此时 AAudio 回调线程很可能正阻塞在
 *     data_callback 的 pa_asyncmsgq_send(SINK_MESSAGE_RENDER) 上等待 IO 线程
 *     处理消息；IO 线程却卡在 close/stop 里等回调线程退出 —— 典型的
 *     "IO 线程 <-> AAudio 回调线程" 死锁（suspend/unlink 时必现）。
 *     修复：IO 线程只置标志并投递消息，真正的停流/关流放到 PA 主线程，
 *     在状态切换完成后执行；等待 STOPPED 期间 IO 线程仍在 rtpoll 里应答
 *     RENDER 消息，回调会拿到 STOP 并退出，之后再 close 才安全。
 *
 *  2) 原版 error_callback() 里 `while (u->sink->state == PA_SINK_INIT);`
 *     忙等（sink 销毁/初始化失败时永久死循环 + UAF），并且从 AAudio 线程
 *     直接调 pa_sink_suspend()（主循环 API，跨线程重入/与主线程互等）。
 *     修复：error_callback 只做无阻塞投递（pa_asyncmsgq_post 到主循环 outq），
 *     在 PA 主线程里执行 suspend/resume 触发重建。
 *
 *  3) 原版 state_func_main() 在 set_state_in_main_thread 回调内部再次调用
 *     pa_sink_suspend() / cork-uncork + pa_sink_reconfigure 的重入 hack：
 *     pa_sink_reconfigure 内部自己会再 suspend/resume，叠加 suspend-on-idle
 *     的输入 cork 回调极易递归重入（原注释 "Avoid infinite loop" 就是症状）。
 *     修复：去掉这套 hack；流在 pa__init 打开时以真实设备采样率创建 sink
 *     （后续重开也显式请求同一采样率），sink 的 sample spec 全程不变，
 *     不再需要在状态回调里 reconfigure。
 *
 *  4) data_callback 返回值规范化：pa_asyncmsgq_send 负值/STOP 一律转成
 *     AAUDIO_CALLBACK_RESULT_STOP；并用 shutdown/stream_closing 原子标志
 *     保证注销、挂起、关流期间回调立即返回 STOP，不再触碰 PA 对象。
 *
 *  5) pa__done() 顺序修复：置 shutdown → unlink sink → 主线程停流并等
 *     STOPPED（IO 线程仍活着应答回调）→ 停 IO 线程 → 关流/删 builder →
 *     再释放 msgq/rtpoll/sink。原版先 unlink（触发 IO 线程里 close）再停线程，
 *     会直接踩中 1) 的死锁；且原版从不 close 流/删 builder（no_close_hack
 *     下还会每次 resume 覆盖旧流指针造成泄漏）。
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <unistd.h>

#include <pulse/rtclock.h>
#include <pulse/timeval.h>
#include <pulse/xmalloc.h>

#include <pulsecore/i18n.h>
#include <pulsecore/macro.h>
#include <pulsecore/sink.h>
#include <pulsecore/module.h>
#include <pulsecore/core-util.h>
#include <pulsecore/modargs.h>
#include <pulsecore/log.h>
#include <pulsecore/thread.h>
#include <pulsecore/thread-mq.h>
#include <pulsecore/rtpoll.h>
#include <pulsecore/msgobject.h>
#include <pulsecore/atomic.h>

#include <android/versioning.h>
#undef __INTRODUCED_IN
#define __INTRODUCED_IN(api_level)
#include <aaudio/AAudio.h>

PA_MODULE_AUTHOR("Tom Yan");
PA_MODULE_DESCRIPTION("Android AAudio sink");
PA_MODULE_VERSION(PACKAGE_VERSION);
PA_MODULE_LOAD_ONCE(false);
PA_MODULE_USAGE(
    "sink_name=<name for the sink> "
    "sink_properties=<properties for the sink> "
    "rate=<sampling rate> "
    "latency=<buffer length> "
    "pm=<performance mode> "
    "no_close_hack=<avoid segfault caused by AAudioStream_close()> "
);

#define DEFAULT_SINK_NAME "AAudio sink"

enum {
    SINK_MESSAGE_RENDER = PA_SINK_MESSAGE_MAX,
    SINK_MESSAGE_OPEN_STREAM
};

/* 从 IO 线程/AAudio 线程投递到 PA 主线程的消息 */
enum {
    AAUDIO_MESSAGE_CLOSE_STREAM = 1,
    AAUDIO_MESSAGE_STREAM_ERROR,
};

struct aaudio_sink_msg {
    pa_msgobject parent;
};

typedef struct aaudio_sink_msg aaudio_sink_msg;
PA_DEFINE_PRIVATE_CLASS(aaudio_sink_msg, pa_msgobject);

struct userdata {
    pa_core *core;
    pa_module *module;
    pa_sink *sink;
    aaudio_sink_msg *msg;

    pa_thread *thread;
    pa_thread_mq thread_mq;
    pa_rtpoll *rtpoll;
    pa_rtpoll_item *rtpoll_item;
    pa_asyncmsgq *aaudio_msgq;

    uint32_t rate;
    uint32_t latency;
    uint32_t pm;
    bool no_close;

    pa_memchunk memchunk;
    size_t frame_size;

    AAudioStreamBuilder *builder;   /* 仅 open 过程中暂存，成功后即删除 */
    AAudioStream *stream;
    pa_sample_spec ss;

    bool first_open;

    /* [FIX] 跨线程/生命周期保护 */
    pa_atomic_t shutdown;          /* 模块正在销毁：所有回调直接返回 */
    pa_atomic_t stream_closing;    /* 主线程正在/即将停流关流：回调直接返回 STOP */
    pa_atomic_t close_requested;   /* IO 线程请求主线程安全停流/关流 */
};

static const char* const valid_modargs[] = {
    "sink_name",
    "sink_properties",
    "rate",
    "latency",
    "pm",
    "no_close_hack",
    NULL
};

static int pa_open_aaudio_stream(struct userdata *u);
static pa_usec_t get_latency(struct userdata *u);
static void teardown_stream_main(struct userdata *u);

/* ---------------- IO 线程（rtpoll）侧 ---------------- */

static int process_render(struct userdata *u, void *audioData, int64_t numFrames) {
    pa_assert(u->sink->thread_info.state != PA_SINK_INIT);

    /* a render message could be queued after a set state message */
    if (!PA_SINK_IS_LINKED(u->sink->thread_info.state))
        return AAUDIO_CALLBACK_RESULT_STOP;

    /* [FIX] 挂起/关流过程中让回调尽快退出，不再往即将失效的缓冲里渲染 */
    if (pa_atomic_load(&u->stream_closing) || pa_atomic_load(&u->shutdown))
        return AAUDIO_CALLBACK_RESULT_STOP;

    u->memchunk.memblock = pa_memblock_new_fixed(u->core->mempool, audioData, u->frame_size * numFrames, false);
    u->memchunk.length = pa_memblock_get_length(u->memchunk.memblock);
    pa_sink_render_into_full(u->sink, &u->memchunk);
    pa_memblock_unref_fixed(u->memchunk.memblock);

    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

/* ---------------- AAudio 回调线程侧 ---------------- */

static aaudio_data_callback_result_t data_callback(AAudioStream *stream, void *userdata, void *audioData, int32_t numFrames) {
    struct userdata *u = userdata;
    int r;

    if (!u)
        return AAUDIO_CALLBACK_RESULT_STOP;

    /* [FIX] 销毁/停流期间直接让 AAudio 停止回调，不要阻塞在 msgq 上 */
    if (pa_atomic_load(&u->shutdown) ||
        pa_atomic_load(&u->stream_closing) ||
        stream != u->stream)
        return AAUDIO_CALLBACK_RESULT_STOP;

    /* 同步投递：阻塞直到 PA IO 线程把共享缓冲填满（零拷贝）。
     * IO 线程不会被 AAudio 的 close/stop 阻塞，所以这里能正常得到应答。 */
    r = pa_asyncmsgq_send(u->aaudio_msgq, PA_MSGOBJECT(u->sink), SINK_MESSAGE_RENDER, audioData, numFrames, NULL);

    /* [FIX] 返回 int 不能直接当 enum 用；负值/非 0 都按 STOP 处理 */
    if (r < 0)
        return AAUDIO_CALLBACK_RESULT_STOP;
    return r > 0 ? AAUDIO_CALLBACK_RESULT_STOP : AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static void error_callback(AAudioStream *stream, void *userdata, aaudio_result_t error) {
    struct userdata *u = userdata;

    if (!u)
        return;

    if (pa_atomic_load(&u->shutdown))
        return;

    if (error != AAUDIO_ERROR_DISCONNECTED)
        pa_log_debug("AAudio error: %d", error);

    /* [FIX] 原版：while (u->sink->state == PA_SINK_INIT); + 在 AAudio 线程直接
     * 调 pa_sink_suspend() 两次。忙等会在初始化失败/销毁时永久卡死，
     * 跨线程调用 PA 主循环 API 会与主线程互相等待。
     * 现在只向 PA 主线程的 outq 投递一条无阻塞消息，由主线程恢复。 */
    if (pa_atomic_load(&u->stream_closing) || stream != u->stream)
        return;

    pa_asyncmsgq_post(u->thread_mq.outq, PA_MSGOBJECT(u->msg),
                      AAUDIO_MESSAGE_STREAM_ERROR, u, (int64_t) error, NULL, NULL);
}

/* ---------------- PA 主线程侧 ---------------- */

static void teardown_stream_main(struct userdata *u) {
    AAudioStream *s;
    aaudio_stream_state_t cur, next;
    pa_usec_t spent = 0;
    const pa_usec_t step_usec = 5 * PA_USEC_PER_MSEC;
    const pa_usec_t timeout_usec = 500 * PA_USEC_PER_MSEC;
    bool stopped = false;
    bool bad = false;

    if (!u)
        return;

    s = u->stream;
    if (!s)
        return;

    pa_assert_ctl_context();

    /* 从这里开始禁止回调再投递 RENDER */
    pa_atomic_store(&u->stream_closing, 1);

    cur = AAudioStream_getState(s);

    if (cur == AAUDIO_STREAM_STATE_STOPPED ||
        cur == AAUDIO_STREAM_STATE_CLOSED ||
        cur == AAUDIO_STREAM_STATE_OPEN ||
        cur == AAUDIO_STREAM_STATE_FLUSHED) {
        stopped = true;
    } else if (cur == AAUDIO_STREAM_STATE_DISCONNECTED ||
               cur == AAUDIO_STREAM_STATE_UNINITIALIZED ||
               cur == AAUDIO_STREAM_STATE_UNKNOWN) {
        /* 已断开/未初始化：不会再回调数据，直接走关闭/丢弃 */
        stopped = true;
        bad = true;
    } else {
        if (cur == AAUDIO_STREAM_STATE_STARTED ||
            cur == AAUDIO_STREAM_STATE_STARTING ||
            cur == AAUDIO_STREAM_STATE_PAUSED ||
            cur == AAUDIO_STREAM_STATE_PAUSING) {
            if (AAudioStream_requestStop(s) != AAUDIO_OK)
                pa_log_warn("AAudioStream_requestStop() failed.");
        }

        /* 等待 STOPPED：期间 PA IO 线程仍在跑 rtpoll，会应答 data_callback
         * 里阻塞的 pa_asyncmsgq_send，让回调返回 STOP 后 AAudio 才能真正停下 */
        while (spent < timeout_usec) {
            aaudio_result_t res;

            cur = AAudioStream_getState(s);

            if (cur == AAUDIO_STREAM_STATE_STOPPED || cur == AAUDIO_STREAM_STATE_CLOSED) {
                stopped = true;
                break;
            }
            if (cur == AAUDIO_STREAM_STATE_DISCONNECTED) {
                stopped = true;
                bad = true;
                break;
            }
            if (cur == AAUDIO_STREAM_STATE_STARTED ||
                cur == AAUDIO_STREAM_STATE_STARTING ||
                cur == AAUDIO_STREAM_STATE_PAUSED ||
                cur == AAUDIO_STREAM_STATE_PAUSING ||
                cur == AAUDIO_STREAM_STATE_FLUSHING ||
                cur == AAUDIO_STREAM_STATE_FLUSHED) {
                /* STARTING -> STARTED 期间第一次 requestStop 可能未生效，这里补一次 */
                AAudioStream_requestStop(s);
            }

            next = cur;
            res = AAudioStream_waitForStateChange(s, cur, &next, (int64_t) step_usec * 1000);
            if (next == AAUDIO_STREAM_STATE_STOPPED || next == AAUDIO_STREAM_STATE_CLOSED) {
                stopped = true;
                break;
            }
            if (next == AAUDIO_STREAM_STATE_DISCONNECTED) {
                stopped = true;
                bad = true;
                break;
            }
            if (res == AAUDIO_OK && next != cur)
                cur = next;
            spent += step_usec;
        }
    }

    if (!stopped) {
        /* 极端情况：不能确认回调已停。此时 close 可能无限阻塞主线程，宁可丢弃
         * 旧流指针（泄漏），也不能关闭后让 AAudio 再回调到已释放内存。 */
        pa_log_warn("AAudio sink: stream did not reach STOPPED, abandoning stream.");
        pa_atomic_store(&u->stream_closing, 1);
        u->stream = NULL;
        return;
    }

    if (u->no_close) {
        if (bad) {
            /* 坏流无法复用：不调用 close（hack 的本意），丢弃指针后重开新流 */
            pa_log_warn("AAudio sink: disconnected stream abandoned (no_close_hack).");
            u->stream = NULL;
        }
        /* 正常 STOPPED：保留已停止的流，resume 时直接 requestStart 复用 */
        return;
    }

    {
        aaudio_result_t res = AAudioStream_close(s);
        if (res != AAUDIO_OK)
            pa_log_warn("AAudioStream_close() failed: %d", (int) res);
    }
    u->stream = NULL;
}

/* Runs in PA mainloop context */
static int module_process_msg(pa_msgobject *o, int code, void *data, int64_t offset, pa_memchunk *chunk) {
    struct userdata *u = data;

    pa_assert(u);
    pa_assert_ctl_context();

    if (pa_atomic_load(&u->shutdown))
        return 0;

    switch (code) {
        case AAUDIO_MESSAGE_CLOSE_STREAM:
            /* state_func_main() 里如果已经同步收尾过，会把 close_requested 清掉 */
            if (!pa_atomic_load(&u->close_requested))
                break;
            if (u->sink && PA_SINK_IS_LINKED(u->sink->state) && u->sink->state != PA_SINK_SUSPENDED)
                break;  /* 已经重新 resume，不能关恢复后的新流 */

            pa_atomic_store(&u->close_requested, 0);
            teardown_stream_main(u);
            break;

        case AAUDIO_MESSAGE_STREAM_ERROR:
            if (pa_atomic_load(&u->stream_closing))
                break;
            if (!u->sink || !PA_SINK_IS_LINKED(u->sink->state))
                break;

            /* 主线程安全地走一次 suspend/resume：挂起只打标记，恢复时
             * state_func_main() 在主线程同步收尾旧流并通过 OPEN_STREAM 重开 */
            pa_log_info("AAudio sink: stream error %d, restarting stream.", (int) offset);
            pa_sink_suspend(u->sink, true, PA_SUSPEND_UNAVAILABLE);
            pa_sink_suspend(u->sink, false, PA_SUSPEND_UNAVAILABLE);
            break;
    }

    return 0;
}

/* ---------------- sink 消息与状态回调 ---------------- */

static int sink_process_msg(pa_msgobject *o, int code, void *data, int64_t offset, pa_memchunk *memchunk) {
    struct userdata *u = PA_SINK(o)->userdata;

    pa_assert(u);

    switch (code) {
        case SINK_MESSAGE_RENDER:
            return process_render(u, data, offset);

        case SINK_MESSAGE_OPEN_STREAM:
            if (pa_open_aaudio_stream(u) < 0) {
                pa_log("pa_open_aaudio_stream() failed.");
                return -1;
            }
            code = PA_SINK_MESSAGE_SET_FIXED_LATENCY;
            offset = get_latency(u);
            break;
    }

    return pa_sink_process_msg(o, code, data, offset, memchunk);
}

static int state_func_main(pa_sink *s, pa_sink_state_t state, pa_suspend_cause_t suspend_cause) {
    struct userdata *u = s->userdata;

    if (pa_atomic_load(&u->shutdown))
        return 0;

    if (s->state == PA_SINK_SUSPENDED && PA_SINK_IS_OPENED(state)) {
        /* 先把挂起期间的关流请求在主线程同步做完（此时 IO 线程已处于
         * SUSPENDED，且仍在 rtpoll 里应答残留的 RENDER 消息，安全） */
        if (pa_atomic_load(&u->close_requested)) {
            pa_atomic_store(&u->close_requested, 0);
            teardown_stream_main(u);
        }

        if (!u->stream) {
            if (pa_asyncmsgq_send(u->aaudio_msgq, PA_MSGOBJECT(u->sink), SINK_MESSAGE_OPEN_STREAM, NULL, 0, NULL) < 0)
                return -1;
        } else {
            /* no_close_hack：复用挂起时停在 STOPPED 的旧流 */
            pa_atomic_store(&u->stream_closing, 0);
        }
    }
    return 0;
}

static int state_func_io(pa_sink *s, pa_sink_state_t state, pa_suspend_cause_t suspend_cause) {
    struct userdata *u = s->userdata;

    if (pa_atomic_load(&u->shutdown))
        return 0;

    if (PA_SINK_IS_OPENED(s->thread_info.state) &&
        (state == PA_SINK_SUSPENDED || state == PA_SINK_UNLINKED)) {
        /* [FIX] 绝不在 IO 线程里 close/stop AAudio 流（会与正在
         * pa_asyncmsgq_send(RENDER) 等本线程回复的回调线程死锁）。
         * 只置标志并通知主线程稍后安全停流/关流；IO 线程继续跑 rtpoll。 */
        pa_atomic_store(&u->stream_closing, 1);
        pa_atomic_store(&u->close_requested, 1);
        pa_asyncmsgq_post(u->thread_mq.outq, PA_MSGOBJECT(u->msg),
                          AAUDIO_MESSAGE_CLOSE_STREAM, u, 0, NULL, NULL);
    } else if (s->thread_info.state == PA_SINK_SUSPENDED && PA_SINK_IS_OPENED(state)) {
        if (u->stream) {
            aaudio_result_t r;
            pa_atomic_store(&u->stream_closing, 0);
            r = AAudioStream_requestStart(u->stream);
            if (r < 0)
                pa_log("AAudioStream_requestStart() failed: %d", (int) r);
        } else
            pa_log_warn("AAudio sink: resume without stream.");
    } else if (s->thread_info.state == PA_SINK_INIT && PA_SINK_IS_LINKED(state)) {
        if (PA_SINK_IS_OPENED(state) && u->stream) {
            aaudio_result_t r;
            pa_atomic_store(&u->stream_closing, 0);
            r = AAudioStream_requestStart(u->stream);
            if (r < 0)
                pa_log("AAudioStream_requestStart() failed: %d", (int) r);
        }
    }
    return 0;
}

static void reconfigure_func(pa_sink *s, pa_sample_spec *ss, bool passthrough) {
    /* 流的采样率与 sink sample spec 在初始化和每次重开时对齐（见 open），
     * 保留回调以满足 core 接口；格式/声道不会变化。 */
    s->sample_spec.rate = ss->rate;
}

static void thread_func(void *userdata) {
    struct userdata *u = userdata;

    pa_assert(u);

    pa_log_debug("Thread starting up");
    pa_thread_mq_install(&u->thread_mq);

    for (;;) {
        int ret;

        if (PA_UNLIKELY(u->sink->thread_info.rewind_requested))
            pa_sink_process_rewind(u->sink, 0);

        if ((ret = pa_rtpoll_run(u->rtpoll)) < 0)
            goto fail;

        if (ret == 0)
            goto finish;
    }

fail:
    /* If this was no regular exit from the loop we have to continue
     * processing messages until we received PA_MESSAGE_SHUTDOWN */
    pa_asyncmsgq_post(u->thread_mq.outq, PA_MSGOBJECT(u->core), PA_CORE_MESSAGE_UNLOAD_MODULE, u->module, 0, NULL, NULL);
    pa_asyncmsgq_wait_for(u->thread_mq.inq, PA_MESSAGE_SHUTDOWN);

finish:
    pa_log_debug("Thread shutting down");
}

/* ---------------- AAudio 流打开/延迟 ---------------- */

static int pa_open_aaudio_stream(struct userdata *u) {
    bool want_float;
    aaudio_format_t format;
    pa_sample_spec *ss = &u->ss;
    AAudioStreamBuilder *builder = NULL;
    AAudioStream *stream = NULL;
    aaudio_result_t res;

    res = AAudio_createStreamBuilder(&builder);
    if (res != AAUDIO_OK) {
        pa_log("AAudio_createStreamBuilder() failed: %d", (int) res);
        return -1;
    }
    u->builder = builder;

    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_NONE + u->pm);
    AAudioStreamBuilder_setDataCallback(builder, data_callback, u);
    AAudioStreamBuilder_setErrorCallback(builder, error_callback, u);

    want_float = ss->format > PA_SAMPLE_S16BE;
    ss->format = want_float ? PA_SAMPLE_FLOAT32LE : PA_SAMPLE_S16LE;
    format = want_float ? AAUDIO_FORMAT_PCM_FLOAT : AAUDIO_FORMAT_PCM_I16;
    AAudioStreamBuilder_setFormat(builder, format);

    /* 首次打开：若用户没指定 rate 就不设，让 AAudio 用设备原生采样率，
     * 随后把真实采样率写进 ss 用于创建 sink；
     * 后续重开：显式请求 sink 当前采样率，保证和 sink sample spec 一致。 */
    if (u->rate)
        AAudioStreamBuilder_setSampleRate(builder, u->rate);
    else if (!u->first_open)
        AAudioStreamBuilder_setSampleRate(builder, ss->rate);

    AAudioStreamBuilder_setChannelCount(builder, ss->channels);

    res = AAudioStreamBuilder_openStream(builder, &stream);
    if (res != AAUDIO_OK) {
        pa_log("AAudioStreamBuilder_openStream() failed: %d", (int) res);
        AAudioStreamBuilder_delete(builder);
        u->builder = NULL;
        return -1;
    }

    res = AAudioStreamBuilder_delete(builder);
    u->builder = NULL;
    if (res != AAUDIO_OK)
        pa_log_warn("AAudioStreamBuilder_delete() failed: %d", (int) res);

    if (!u->first_open) {
        int32_t got = AAudioStream_getSampleRate(stream);
        if (got != (int32_t) ss->rate)
            pa_log_warn("AAudio sink: reopened stream rate %d differs from sink rate %u.",
                        got, ss->rate);
    }

    u->stream = stream;
    ss->rate = AAudioStream_getSampleRate(stream);
    u->frame_size = pa_frame_size(ss);
    u->first_open = false;

    /* 流已就绪，允许 data_callback 投递（真正开始拉数据要等 requestStart） */
    pa_atomic_store(&u->stream_closing, 0);

    return 0;
}

static pa_usec_t get_latency(struct userdata *u) {
    if (!u->latency) {
        if (!u->stream)
            return 0;
        return PA_USEC_PER_SEC * AAudioStream_getBufferSizeInFrames(u->stream) / u->ss.rate / 2;
    } else {
        return PA_USEC_PER_MSEC * u->latency;
    }
}

/* ---------------- 初始化/销毁 ---------------- */

int pa__init(pa_module *m) {
    struct userdata *u = NULL;
    pa_channel_map map;
    pa_modargs *ma = NULL;
    pa_sink_new_data data;

    pa_assert(m);

    m->userdata = u = pa_xnew0(struct userdata, 1);

    u->core = m->core;
    u->module = m;
    u->rtpoll = pa_rtpoll_new();
    u->first_open = true;
    pa_atomic_store(&u->shutdown, 0);
    pa_atomic_store(&u->stream_closing, 0);
    pa_atomic_store(&u->close_requested, 0);

    u->msg = pa_msgobject_new(aaudio_sink_msg);
    u->msg->parent.process_msg = module_process_msg;

    if (pa_thread_mq_init(&u->thread_mq, m->core->mainloop, u->rtpoll) < 0) {
        pa_log("pa_thread_mq_init() failed.");
        goto fail;
    }

    /* The queue linking the AudioTrack thread and our RT thread */
    u->aaudio_msgq = pa_asyncmsgq_new(0);
    if (!u->aaudio_msgq) {
        pa_log("pa_asyncmsgq_new() failed.");
        goto fail;
    }

    /* The msgq from the AudioTrack RT thread should have an even higher
     * priority than the normal message queues, to match the guarantee
     * all other drivers make: supplying the audio device with data is
     * the top priority -- and as long as that is possible we don't do
     * anything else */
    u->rtpoll_item = pa_rtpoll_item_new_asyncmsgq_read(u->rtpoll, PA_RTPOLL_EARLY-1, u->aaudio_msgq);

    if (!(ma = pa_modargs_new(m->argument, valid_modargs))) {
        pa_log("Failed to parse module arguments.");
        goto fail;
    }

    u->ss = m->core->default_sample_spec;
    map = m->core->default_channel_map;
    pa_modargs_get_sample_rate(ma, &u->rate);

    pa_modargs_get_value_u32(ma, "latency", &u->latency);

    u->pm = AAUDIO_PERFORMANCE_MODE_LOW_LATENCY - AAUDIO_PERFORMANCE_MODE_NONE;
    pa_modargs_get_value_u32(ma, "pm", &u->pm);

    pa_modargs_get_value_boolean(ma, "no_close_hack", &u->no_close);

    if (pa_open_aaudio_stream(u) < 0)
        goto fail;

    pa_sink_new_data_init(&data);
    data.driver = __FILE__;
    data.module = m;
    pa_sink_new_data_set_name(&data, pa_modargs_get_value(ma, "sink_name", DEFAULT_SINK_NAME));
    pa_sink_new_data_set_sample_spec(&data, &u->ss);
    pa_sink_new_data_set_alternate_sample_rate(&data, u->ss.rate);
    pa_sink_new_data_set_channel_map(&data, &map);
    pa_proplist_sets(data.proplist, PA_PROP_DEVICE_DESCRIPTION, _("AAudio Output"));
    pa_proplist_sets(data.proplist, PA_PROP_DEVICE_CLASS, "abstract");

    if (pa_modargs_get_proplist(ma, "sink_properties", data.proplist, PA_UPDATE_REPLACE) < 0) {
        pa_log("Invalid properties");
        pa_sink_new_data_done(&data);
        goto fail;
    }

    u->sink = pa_sink_new(m->core, &data, 0);
    pa_sink_new_data_done(&data);

    if (!u->sink) {
        pa_log("Failed to create sink object.");
        goto fail;
    }

    u->sink->parent.process_msg = sink_process_msg;
    u->sink->set_state_in_main_thread = state_func_main;
    u->sink->set_state_in_io_thread = state_func_io;
    u->sink->reconfigure = reconfigure_func;
    u->sink->userdata = u;

    pa_sink_set_asyncmsgq(u->sink, u->thread_mq.inq);
    pa_sink_set_rtpoll(u->sink, u->rtpoll);
    pa_sink_set_fixed_latency(u->sink, get_latency(u));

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

    /* [FIX] 先置销毁标志：所有 AAudio 回调立刻返回 STOP，不再投递消息 */
    pa_atomic_store(&u->shutdown, 1);
    pa_atomic_store(&u->stream_closing, 1);
    pa_atomic_store(&u->close_requested, 0);

    if (u->sink)
        pa_sink_unlink(u->sink);

    /* [FIX] 此时 IO 线程仍活着且在 rtpoll 里应答 data_callback 的同步消息，
     * 在主线程停流 + 等 STOPPED 才是安全的；绝不能先停线程再关流
     * （回调线程会永远卡在 pa_asyncmsgq_send 上） */
    teardown_stream_main(u);

    if (u->thread) {
        pa_asyncmsgq_send(u->thread_mq.inq, NULL, PA_MESSAGE_SHUTDOWN, NULL, 0, NULL);
        pa_thread_free(u->thread);
        u->thread = NULL;
    }

    pa_thread_mq_done(&u->thread_mq);

    if (u->msg) {
        pa_msgobject_free(PA_MSGOBJECT(u->msg));
        u->msg = NULL;
    }

    if (u->sink) {
        pa_sink_unref(u->sink);
        u->sink = NULL;
    }

    if (u->rtpoll_item) {
        pa_rtpoll_item_free(u->rtpoll_item);
        u->rtpoll_item = NULL;
    }

    if (u->aaudio_msgq) {
        pa_asyncmsgq_unref(u->aaudio_msgq);
        u->aaudio_msgq = NULL;
    }

    if (u->rtpoll) {
        pa_rtpoll_free(u->rtpoll);
        u->rtpoll = NULL;
    }

    pa_xfree(u);
    m->userdata = NULL;
}