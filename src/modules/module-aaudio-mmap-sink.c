/*
 * module-aaudio-mmap-sink.c  —— 高级模式：共享缓冲 / 零拷贝 AAudio sink
 *
 * 配套模块：
 *   module-aaudio-sink.c        普通模式：RT 线程 pa_sink_render() + AAudioStream_write()，
 *                              有一次拷贝，线程模型与 module-null-sink 一致。
 *   本文件（mmap / shared buffer）  注册 data callback，把 AAudio 底层 buffer 用
 *                              pa_memblock_new_fixed() 包成 memchunk，PA 直接渲染进去，
 *                              回调线程用 pa_asyncmsgq_send() 同步等待，零拷贝。
 *
 * 说明：
 *   1. 渲染核心逻辑（process_render / data_callback 的零拷贝投递 / 拉流参数 /
 *      latency 计算 / suspend-resume 策略）一律保持原样，未做改动。
 *   2. 本版本只修三件事：
 *      a) pa__done() 的销毁顺序：先摘 sink → 停 AAudio 并等其真正 STOPPED →
 *         再停 RT 线程 → 最后才 close 流、拆资源、丢 sink；
 *      b) 加一个 shutdown 原子标志：进入销毁后，所有 AAudio 回调只准直接返回，
 *         不再触碰任何 PA 对象（避免 close 期间的回调打到已释放内存）；
 *      c) 让 no_close_hack 参数真正生效（跳过 AAudioStream_close，规避
 *         libaaudio 在 close 时崩溃）。
 *   3. 生命周期约定（按需求）：
 *        - suspend / idle：只把 AAudio 停在 STOPPED，流保留，resume 时 requestStart；
 *        - 只有收到“模块卸载请求”（pa__done）时才真正 AAudioStream_close()。
 *   4. 对照 module-null-sink.c 的 pa__done() 顺序：unlink sink → shutdown thread
 *      → thread_mq_done → sink unref → 释放私有资源 → xfree。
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
#include <pulsecore/atomic.h>

#include <android/versioning.h>
#undef __INTRODUCED_IN
#define __INTRODUCED_IN(api_level)
#include <aaudio/AAudio.h>

PA_MODULE_AUTHOR("Tom Yan");
PA_MODULE_DESCRIPTION("Android AAudio mmap sink (shared buffer, zero-copy)");
PA_MODULE_VERSION("17.0-android");
PA_MODULE_LOAD_ONCE(false);
PA_MODULE_USAGE(
    "sink_name=<name for the sink> "
    "sink_properties=<properties for the sink> "
    "rate=<sampling rate> "
    "latency=<buffer length> "
    "pm=<performance mode> "
    "no_close_hack=<avoid segfault caused by AAudioStream_close()> "
);

#define DEFAULT_SINK_NAME "AAudio mmap sink"

enum {
    SINK_MESSAGE_RENDER = PA_SINK_MESSAGE_MAX,
    SINK_MESSAGE_OPEN_STREAM
};

struct userdata {
    pa_core *core;
    pa_module *module;
    pa_sink *sink;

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

    AAudioStreamBuilder *builder;
    AAudioStream *stream;
    pa_sample_spec ss;

    pa_mutex *mutex;
    pa_memblockq *memblockq;

    /* [FIX] 进入销毁流程后置 1；AAudio 回调只允许读这个标志然后直接返回 */
    pa_atomic_t shutdown;
};

static const char* const valid_modargs[] = {
    "sink_name", "sink_properties", "rate", "latency", "pm", "no_close_hack", NULL
};

// 前向声明
void pa__done(pa_module *m);
static int pa_open_aaudio_stream(struct userdata *u);
static pa_usec_t get_latency(struct userdata *u);
static bool stream_stop_and_wait(struct userdata *u, pa_usec_t timeout_usec);

// ----------------- 核心：同步零拷贝渲染 -----------------
static int process_render(struct userdata *u, void *audioData, int64_t numFrames) {
    pa_assert(u->sink->thread_info.state != PA_SINK_INIT);

    if (!PA_SINK_IS_LINKED(u->sink->thread_info.state))
        return AAUDIO_CALLBACK_RESULT_STOP;

    // 直接将 AAudio 的底层指针包装成 PA 的 memchunk，做到真正零拷贝
    u->memchunk.memblock = pa_memblock_new_fixed(u->core->mempool, audioData, u->frame_size * numFrames, false);
    u->memchunk.length = pa_memblock_get_length(u->memchunk.memblock);

    // 强制性把数据填满（如果有静音，PA 内部会处理，但通常会等 VLC 数据）
    pa_sink_render_into_full(u->sink, &u->memchunk);
    pa_memblock_unref_fixed(u->memchunk.memblock);

    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

// AAudio 回调（使用同步 send，强制等待 RT 线程渲染完成）
static aaudio_data_callback_result_t data_callback(AAudioStream *stream, void *userdata, void *audioData, int32_t numFrames) {
    struct userdata* u = userdata;
    int r;

    if (!u)
        return AAUDIO_CALLBACK_RESULT_STOP;

    /* [FIX] 销毁中 / 流已被替换：直接让 AAudio 停回调，绝不触碰 PA 对象 */
    if (pa_atomic_load(&u->shutdown) || stream != u->stream)
        return AAUDIO_CALLBACK_RESULT_STOP;

    // 同步投递，这里会阻塞直到 RT 线程把数据填满 audioData
    r = pa_asyncmsgq_send(u->aaudio_msgq, PA_MSGOBJECT(u->sink), SINK_MESSAGE_RENDER, audioData, numFrames, NULL);

    /* [FIX] 规范返回值：负值（队列已不可用等）一律当 STOP，不要强转成枚举 */
    if (r < 0)
        return AAUDIO_CALLBACK_RESULT_STOP;
    return r > 0 ? AAUDIO_CALLBACK_RESULT_STOP : AAUDIO_CALLBACK_RESULT_CONTINUE;
}

// ----------------- 核心：彻底移除死循环的 Error 处理 -----------------
static void error_callback(AAudioStream *stream, void *userdata, aaudio_result_t error) {
    struct userdata* u = userdata;
    if (!u) return;

    /* [FIX] 销毁流程中（尤其 AAudioStream_close() 内部会抛 DISCONNECTED）：
       此时 u->sink 可能已被释放，绝不能继续往下走 */
    if (pa_atomic_load(&u->shutdown))
        return;

    if (error != AAUDIO_ERROR_DISCONNECTED)
        pa_log_debug("AAudio error: %d", error);

    /* 注意：这里运行在 AudioServer 的回调线程，不是 PA 主循环线程；
       pa_sink_suspend() 属于主循环侧 API，跨线程调用本身就不安全。
       保留原有“断流即挂起”的语义，但仅在非销毁阶段执行。
       若后续要彻底消除跨线程风险，可改为 post 到主循环 defer 事件里调用。 */
    if (u->sink) {
        pa_sink_suspend(u->sink, true, PA_SUSPEND_UNAVAILABLE);
    }
}

static int sink_process_msg(pa_msgobject *o, int code, void *data, int64_t offset, pa_memchunk *memchunk) {
    struct userdata* u = PA_SINK(o)->userdata;
    pa_assert(u);

    switch (code) {
        case SINK_MESSAGE_RENDER:
            // data 是 audioData 指针，offset 是 numFrames
            return process_render(u, data, offset);

        case SINK_MESSAGE_OPEN_STREAM:
            if (pa_open_aaudio_stream(u) < 0) {
                pa_log("pa_open_aaudio_stream() failed.");
                return -1;
            }
            code = PA_SINK_MESSAGE_SET_FIXED_LATENCY;
            offset = get_latency(u);
            break;

        // 动态延迟计算
        case PA_SINK_MESSAGE_GET_LATENCY: {
            pa_usec_t latency = 0;
            if (u->stream) {
                int32_t rate = AAudioStream_getSampleRate(u->stream);
                int64_t frames_written = AAudioStream_getFramesWritten(u->stream);
                int64_t frames_read = AAudioStream_getFramesRead(u->stream);
                if (frames_written > frames_read && rate > 0) {
                    latency += (pa_usec_t)((frames_written - frames_read) * PA_USEC_PER_SEC / rate);
                }
            }
            if (data) *((pa_usec_t*)data) = latency;
            return 0;
        }
    }

    return pa_sink_process_msg(o, code, data, offset, memchunk);
}

static void thread_func(void *userdata) {
    struct userdata *u = userdata;
    pa_thread_mq_install(&u->thread_mq);

    for (;;) {
        int ret;
        if (PA_UNLIKELY(u->sink->thread_info.rewind_requested))
          pa_sink_process_rewind(u->sink, 0);

        if ((ret = pa_rtpoll_run(u->rtpoll)) < 0) goto fail;
        if (ret == 0) goto finish;
    }

fail:
    pa_asyncmsgq_post(u->thread_mq.outq, PA_MSGOBJECT(u->core), PA_CORE_MESSAGE_UNLOAD_MODULE, u->module, 0, NULL, NULL);
    pa_asyncmsgq_wait_for(u->thread_mq.inq, PA_MESSAGE_SHUTDOWN);
finish:
    return;
}

static int pa_open_aaudio_stream(struct userdata *u) {
    bool want_float;
    aaudio_format_t format;
    pa_sample_spec *ss = &u->ss;
    aaudio_result_t res;

    res = AAudio_createStreamBuilder(&u->builder);
    if (res != AAUDIO_OK) return -1;

    AAudioStreamBuilder_setDirection(u->builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setPerformanceMode(u->builder, AAUDIO_PERFORMANCE_MODE_NONE + u->pm);
    AAudioStreamBuilder_setDataCallback(u->builder, data_callback, u);
    AAudioStreamBuilder_setErrorCallback(u->builder, error_callback, u);

    want_float = ss->format > PA_SAMPLE_S16BE;
    ss->format = want_float ? PA_SAMPLE_FLOAT32LE : PA_SAMPLE_S16LE;
    format = want_float ? AAUDIO_FORMAT_PCM_FLOAT : AAUDIO_FORMAT_PCM_I16;
    AAudioStreamBuilder_setFormat(u->builder, format);

    if (u->rate) AAudioStreamBuilder_setSampleRate(u->builder, u->rate);
    AAudioStreamBuilder_setChannelCount(u->builder, ss->channels);

    // 加大底层缓冲，防止同步机制偶尔被系统调度打断导致爆音
    AAudioStreamBuilder_setBufferCapacityInFrames(u->builder, 4096);

    res = AAudioStreamBuilder_openStream(u->builder, &u->stream);
    if (res != AAUDIO_OK) {
        AAudioStreamBuilder_delete(u->builder);
        u->builder = NULL;
        u->stream = NULL;
        return -1;
    }
    AAudioStreamBuilder_delete(u->builder);
    u->builder = NULL;

    ss->rate = AAudioStream_getSampleRate(u->stream);
    u->frame_size = pa_frame_size(ss);

    return 0;
}

static pa_usec_t get_latency(struct userdata *u) {
    if(!u->latency) {
        return PA_USEC_PER_SEC * AAudioStream_getBufferSizeInFrames(u->stream) / u->ss.rate / 2;
    } else {
        return PA_USEC_PER_MSEC * u->latency;
    }
}

/*
 * [FIX] 请求停止并等待流真正进入 STOPPED。
 *
 * 策略（按“只有模块退出才 close”的约定）：
 *   - suspend / idle：只把 AAudio 停在 STOPPED，流本身保留，resume 时 requestStart
 *     即可恢复，全程不 close；
 *   - 模块卸载（pa__done）：再走完整等待，确认 STOPPED 之后才 close。
 *
 * timeout_usec 控制最长等待：IO 线程里用短超时（避免卡住渲染线程），
 * 卸载路径用长超时（确保 close 之前绝无回调在飞）。
 * 返回 true 表示已经是（或已到达）STOPPED / CLOSED。
 */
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
        cur == AAUDIO_STREAM_STATE_UNKNOWN)
        return true;

    if (AAudioStream_requestStop(u->stream) == AAUDIO_OK)
        pa_log_info("AAudio mmap sink: Stop requested (state=%d)", (int) cur);

    cur = AAUDIO_STREAM_STATE_STOPPING;
    while (spent < timeout_usec) {
        next = cur;
        if (AAudioStream_waitForStateChange(u->stream, cur, &next, (int64_t) step_usec * 1000) != AAUDIO_OK)
            break;
        if (next == AAUDIO_STREAM_STATE_STOPPED || next == AAUDIO_STREAM_STATE_CLOSED) {
            pa_log_info("AAudio mmap sink: Stopped (state=%d)", (int) next);
            return true;
        }
        cur = next;
        spent += step_usec;
    }

    pa_log_warn("AAudio mmap sink: stream did not reach STOPPED within %lu us",
                (unsigned long) timeout_usec);
    return false;
}

static int state_func_main(pa_sink *s, pa_sink_state_t state, pa_suspend_cause_t suspend_cause) {
    struct userdata *u = s->userdata;

    /* [FIX] 销毁中不再重新打开流 */
    if (pa_atomic_load(&u->shutdown))
        return 0;

    if (s->state == PA_SINK_SUSPENDED && PA_SINK_IS_OPENED(state)) {
        if (pa_asyncmsgq_send(u->aaudio_msgq, PA_MSGOBJECT(u->sink), SINK_MESSAGE_OPEN_STREAM, NULL, 0, NULL) < 0)
            return -1;
        s->alternate_sample_rate = u->ss.rate;
        pa_sink_reconfigure(s, &u->ss, false);
        s->default_sample_rate = u->ss.rate;
    }
    return 0;
}

static int state_func_io(pa_sink *s, pa_sink_state_t state, pa_suspend_cause_t suspend_cause) {
    struct userdata *u = s->userdata;

    /* [FIX] 销毁中不再请求启停，交给 pa__done() 的 stream_stop_and_wait() 统一收尾 */
    if (pa_atomic_load(&u->shutdown))
        return 0;

    if (state == PA_SINK_SUSPENDED || state == PA_SINK_UNLINKED) {

        // 👇 核心修复：挂起/注销时永远不关闭流，只把 AAudio 停在 STOPPED
        if (PA_SINK_IS_OPENED(s->thread_info.state) && u->stream) {
            /* IO 线程里只做有限等待（100ms），避免长时间卡住渲染线程；
               真正的“确保已 STOPPED 再 close”放在 pa__done() 里做 */
            stream_stop_and_wait(u, 100 * PA_USEC_PER_MSEC);
            pa_log_info("AAudio mmap sink: Suspended (STOPPED, stream kept open)");
        }

    } else if (s->thread_info.state == PA_SINK_SUSPENDED && PA_SINK_IS_OPENED(state)) {

        // 唤醒时重新启动（只在流确实处于停止态时才 start，避免重复 start）
        if (u->stream) {
            aaudio_stream_state_t st = AAudioStream_getState(u->stream);
            if (st == AAUDIO_STREAM_STATE_STOPPED ||
                st == AAUDIO_STREAM_STATE_STOPPING ||
                st == AAUDIO_STREAM_STATE_PAUSED ||
                st == AAUDIO_STREAM_STATE_DISCONNECTED) {
                if (AAudioStream_requestStart(u->stream) < 0)
                    pa_log("AAudioStream_requestStart() failed.");
                pa_log_info("AAudio mmap sink: Resumed (Start requested)");
            }
        }

    } else if (s->thread_info.state == PA_SINK_INIT && PA_SINK_IS_LINKED(state)) {
        if (PA_SINK_IS_OPENED(state) && u->stream) {
            if (AAudioStream_requestStart(u->stream) < 0)
                pa_log("AAudioStream_requestStart() failed.");
        }
    }
    return 0;
}

static void reconfigure_func(pa_sink *s, pa_sample_spec *ss, bool passthrough) {
    s->sample_spec.rate = ss->rate;
}

int pa__init(pa_module*m) {
    struct userdata *u = NULL;
    pa_channel_map map;
    pa_modargs *ma = NULL;
    pa_sink_new_data data;

    pa_assert(m);

    m->userdata = u = pa_xnew0(struct userdata, 1);
    u->core = m->core;
    u->module = m;
    u->rtpoll = pa_rtpoll_new();
    pa_atomic_store(&u->shutdown, 0);          /* [FIX] 显式初始化 */

    if (pa_thread_mq_init(&u->thread_mq, m->core->mainloop, u->rtpoll) < 0) goto fail;

    u->aaudio_msgq = pa_asyncmsgq_new(0);
    if (!u->aaudio_msgq) goto fail;
    u->rtpoll_item = pa_rtpoll_item_new_asyncmsgq_read(u->rtpoll, PA_RTPOLL_EARLY-1, u->aaudio_msgq);

    if (!(ma = pa_modargs_new(m->argument, valid_modargs))) goto fail;

    u->ss = m->core->default_sample_spec;
    map = m->core->default_channel_map;
    pa_modargs_get_sample_rate(ma, &u->rate);
    pa_modargs_get_value_u32(ma, "latency", &u->latency);
    u->pm = AAUDIO_PERFORMANCE_MODE_LOW_LATENCY - AAUDIO_PERFORMANCE_MODE_NONE;
    pa_modargs_get_value_u32(ma, "pm", &u->pm);
    pa_modargs_get_value_boolean(ma, "no_close_hack", &u->no_close);

    if (pa_open_aaudio_stream(u) < 0) goto fail;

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
        pa_sink_new_data_done(&data);
        goto fail;
    }

    u->sink = pa_sink_new(m->core, &data, 0);
    pa_sink_new_data_done(&data);
    if (!u->sink) goto fail;

    u->sink->parent.process_msg = sink_process_msg;
    u->sink->set_state_in_main_thread = state_func_main;
    u->sink->set_state_in_io_thread = state_func_io;
    u->sink->reconfigure = reconfigure_func;
    u->sink->userdata = u;

    pa_sink_set_asyncmsgq(u->sink, u->thread_mq.inq);
    pa_sink_set_rtpoll(u->sink, u->rtpoll);
    pa_sink_set_fixed_latency(u->sink, get_latency(u));

    if (!(u->thread = pa_thread_new("aaudio-sink", thread_func, u))) goto fail;

    pa_sink_put(u->sink);
    pa_modargs_free(ma);
    return 0;

fail:
    if (ma) pa_modargs_free(ma);
    pa__done(m);
    return -1;
}

int pa__get_n_used(pa_module *m) {
    struct userdata *u;
    pa_assert(m);
    pa_assert_se(u = m->userdata);
    return pa_sink_linked_by(u->sink);
}

void pa__done(pa_module*m) {
    struct userdata *u;

    pa_assert(m);

    if (!(u = m->userdata))
        return;

    /* [FIX] 0) 先立旗：此后任何 AAudio 回调（data / error）只准直接返回，
     *         不再触碰 sink、msgq 等任何 PA 对象。 */
    pa_atomic_store(&u->shutdown, 1);

    /* [FIX] 1) 先从 core 中注销 sink。此时 RT 线程还活着，
     *         能正常处理 SET_STATE 消息，也能把 data_callback 里
     *         阻塞中的 pa_asyncmsgq_send() 应答掉（状态非 LINKED → 返回 STOP）。 */
    if (u->sink)
        pa_sink_unlink(u->sink);

    /* [FIX] 2) 停 AAudio，并等它真正进入 STOPPED。
     *         必须在停 RT 线程之前做：否则 close 时还有 send 在飞。
     *         这里是唯一会 close 流的地方（模块退出请求），
     *         普通 suspend / idle 只把流停在 STOPPED，不会再 close。 */
    stream_stop_and_wait(u, 2 * PA_USEC_PER_SEC);

    /* [FIX] 3) 再终止 RT 线程（与 module-null-sink 的收尾顺序一致） */
    if (u->thread) {
        pa_asyncmsgq_send(u->thread_mq.inq, NULL, PA_MESSAGE_SHUTDOWN, NULL, 0, NULL);
        pa_thread_free(u->thread);
        u->thread = NULL;
    }
    pa_thread_mq_done(&u->thread_mq);

    /* [FIX] 4) 回调线程已完全静止，此时 close 才安全；
     *         no_close_hack=1 时跳过 close（进程即将退出，泄漏一条流换取不崩） */
    if (u->stream) {
        if (u->no_close) {
            pa_log_info("AAudio mmap sink: no_close_hack enabled, leaking stream to avoid close() crash");
        } else {
            AAudioStream_close(u->stream);
        }
        u->stream = NULL;
    }
    if (u->builder) {
        AAudioStreamBuilder_delete(u->builder);
        u->builder = NULL;
    }

    /* [FIX] 5) 拆 rtpoll 相关资源（线程已停，不会再有投递） */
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

    /* [FIX] 6) 最后才释放 sink，并且务必置 NULL ——
     *         让任何迟到回调里的 if (u->sink) 判断失效，避免 use-after-free */
    if (u->sink) {
        pa_sink_unref(u->sink);
        u->sink = NULL;
    }

    /* 原代码里这两个字段从未被初始化使用，保留兼容清理逻辑 */
    if (u->memblockq) {
        pa_memblockq_free(u->memblockq);
        u->memblockq = NULL;
    }
    if (u->mutex) {
        pa_mutex_free(u->mutex);
        u->mutex = NULL;
    }

    pa_xfree(u);
    m->userdata = NULL;
}
