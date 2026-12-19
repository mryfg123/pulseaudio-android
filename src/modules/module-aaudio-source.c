/***
  This file is part of PulseAudio.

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
 * module-aaudio-source.c — Android AAudio 输入源（常规拷贝读模式，空闲关流）
 *
 * 架构与关键设计：
 *
 * 1. 常规拷贝模式（copy mode）：
 *    不设置 AAudio data callback / error callback。采集线程只在流处于
 *    AAUDIO_STREAM_STATE_STARTED 时调用 AAudioStream_read() 阻塞读，
 *    直接读入从 PA mempool 分配的 memblock（AAudio 内部 -> memblock 一次拷贝），
 *    再通过 asyncmsgq 把 memchunk 投递到 PA IO 线程执行 pa_source_post()。
 *    没有 RT 回调里的内存分配、锁或同步消息，也没有 memblockq 锁竞争。
 *
 * 2. AAudio 流单一所有权：
 *    AAudioStream 的 open / requestStart / read / requestStop / close 全部只在
 *    采集线程执行；PA 的 source / PA IO 线程只通过原子标志 + cond 通知采集线程。
 *    不使用 error_callback，错误由 AAudioStream_read() 返回值和流状态发现，
 *    不会出现 AAudio 线程跨线程调用 pa_source_suspend() 的断言/死锁问题。
 *
 * 3. 状态门控（正常空闲保持流打开但不启动/不读取；idle 挂起和卸载时关流）：
 *    - PA_SOURCE_IDLE（常规正常运行空闲状态）：保持 AAudio 流打开但不读取；
 *      若流尚未打开则打开它（OPEN 状态，不 requestStart），之前 RUNNING 留下的流
 *      先 requestStop 等到 STOPPED。OPEN/STOPPED（未 STARTED）不会计入 AppOps
 *      RECORD_AUDIO 时长，也不会点亮麦克风隐私指示；
 *    - PA_SOURCE_RUNNING（有活跃录音客户端）：确保流已打开，requestStart 后
 *      AAudioStream_read() 常规拷贝读并投递；
 *    - PA_SOURCE_SUSPENDED（idle 挂起，如 module-suspend-on-idle）：直接
 *      requestStop -> 等 STOPPED -> AAudioStream_close()，stream = NULL；
 *    - 模块卸载（pa__done）：置 shutdown 唤醒采集线程，采集线程关闭流并退出后
 *      再清理模块；流打开/启动失败或中途断开时按固定退避自动重开，不永久卡死。
 *
 * 4. 延迟：
 *    flags 使用 PA_SOURCE_LATENCY | PA_SOURCE_DYNAMIC_LATENCY（不调用 set_fixed_latency），
 *    PA_SOURCE_MESSAGE_GET_LATENCY 返回采集线程根据
 *    AAudioStream_getFramesWritten() - AAudioStream_getFramesRead() 换算的近似延迟
 *    （加半个读块），不会出现 fixed latency 与动态 GET_LATENCY 互相矛盾。
 *
 * 5. 采样规格：
 *    默认 48000 Hz / 单声道 / FLOAT32LE（AAudio/AudioFlinger 可重采样），
 *    可通过 rate/channels/format/channel_map 覆盖。打开流时显式请求与 source
 *    一致的 rate/channels/format，避免旧版 open-first 后 source spec 漂移；
 *    不实现 reconfigure（旧版 reconfigure 只改 rate 会与流脱节）。
 *
 * 6. 销毁顺序：
 *    shutdown 标志 + cond 唤醒采集线程 -> join（确保流已 stop/close）->
 *    pa_source_unlink() -> 通知 PA IO 线程 SHUTDOWN 并 join -> pa_thread_mq_done() ->
 *    unref source、释放 rtpoll item / aaudio_msgq / rtpoll / mutex / cond。
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <unistd.h>

#include <pulse/rtclock.h>
#include <pulse/sample.h>
#include <pulse/timeval.h>
#include <pulse/util.h>
#include <pulse/xmalloc.h>

#include <pulsecore/i18n.h>
#include <pulsecore/macro.h>
#include <pulsecore/mutex.h>
#include <pulsecore/memblock.h>
#include <pulsecore/source.h>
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
PA_MODULE_DESCRIPTION("Android AAudio source (copy mode, idle-gated)");
PA_MODULE_VERSION(PACKAGE_VERSION);
PA_MODULE_LOAD_ONCE(false);
PA_MODULE_USAGE(
        "source_name=<name for the source> "
        "source_properties=<properties for the source> "
        "rate=<sampling rate> "
        "channels=<number of channels> "
        "format=<sample format: float32le|s16le> "
        "channel_map=<channel map> "
        "latency=<AAudio buffer capacity in ms, 0 = AAudio default> "
        "pm=<performance mode: 0=NONE, 1=POWER_SAVING, 2=LOW_LATENCY>");

#define DEFAULT_SOURCE_NAME "AAudio Input"

#define READ_BLOCK_MSEC 10
#define READ_TIMEOUT_NS (20 * 1000 * 1000LL)     /* 读取阻塞上限，保证空闲/销毁响应 */
#define MAX_QUEUED_CHUNKS 64                     /* 最多积压约 640ms 数据 */
#define OPEN_RETRY_USEC (300 * PA_USEC_PER_MSEC)
#define START_TIMEOUT_USEC (1000 * PA_USEC_PER_MSEC)
#define STOP_TIMEOUT_USEC (200 * PA_USEC_PER_MSEC)
#define MIN_LATENCY_USEC 1000
#define MAX_LATENCY_USEC (2 * PA_USEC_PER_SEC)

enum {
    SOURCE_MESSAGE_POST = PA_SOURCE_MESSAGE_MAX,
};

struct userdata {
    pa_core *core;
    pa_module *module;
    pa_source *source;

    pa_thread *thread;             /* PA IO 线程：处理 PA 消息并调用 pa_source_post() */
    pa_thread_mq thread_mq;
    pa_rtpoll *rtpoll;
    pa_rtpoll_item *rtpoll_item;
    pa_asyncmsgq *aaudio_msgq;     /* 采集线程 -> PA IO 线程的 memchunk 消息队列 */

    pa_thread *capture_thread;     /* 采集线程：唯一操作 AAudioStream 的线程 */
    pa_mutex *mutex;
    pa_cond *cond;

    pa_sample_spec ss;
    pa_channel_map map;
    size_t frame_size;
    int32_t frames_per_read;
    pa_usec_t block_usec;

    uint32_t pm;
    uint32_t buffer_capacity_frames;

    pa_atomic_t shutdown;          /* 模块销毁中 */
    pa_atomic_t source_state;      /* 当前 PA source 状态（IDLE 保持流不读；SUSPENDED 关流） */
    pa_atomic_t queued_chunks;     /* 已投递到 aaudio_msgq 但尚未处理的 chunk 数 */
    pa_atomic_t latency_usec;      /* 最近一次读取后估算的延迟（微秒） */

    bool thread_mq_initialized;
};

static const char* const valid_modargs[] = {
    "source_name",
    "source_properties",
    "rate",
    "channels",
    "format",
    "channel_map",
    "latency",
    "pm",
    NULL
};

static aaudio_format_t sample_format_to_aaudio(pa_sample_format_t format) {
    return format == PA_SAMPLE_FLOAT32LE ? AAUDIO_FORMAT_PCM_FLOAT : AAUDIO_FORMAT_PCM_I16;
}

/* 采集线程：尝试用一种 preset 打开 AAudio 输入流（read 模式，无任何 callback）。 */
static AAudioStream *try_open_input_stream(struct userdata *u, aaudio_input_preset_t preset) {
    AAudioStreamBuilder *builder = NULL;
    AAudioStream *stream = NULL;
    aaudio_result_t res;

    res = AAudio_createStreamBuilder(&builder);
    if (res != AAUDIO_OK) {
        pa_log("AAudio_createStreamBuilder() failed: %d (%s)", (int) res, AAudio_convertResultToText(res));
        return NULL;
    }

    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_INPUT);
    AAudioStreamBuilder_setPerformanceMode(
        builder, (aaudio_performance_mode_t) (AAUDIO_PERFORMANCE_MODE_NONE + (int32_t) u->pm));
    /* 注意：不设置 data callback / error callback —— 使用 AAudioStream_read() 常规拷贝读 */

    AAudioStreamBuilder_setFormat(builder, sample_format_to_aaudio(u->ss.format));
    AAudioStreamBuilder_setSampleRate(builder, (int32_t) u->ss.rate);
    AAudioStreamBuilder_setChannelCount(builder, (int32_t) u->ss.channels);
    if (u->buffer_capacity_frames > 0)
        AAudioStreamBuilder_setBufferCapacityInFrames(builder, (int32_t) u->buffer_capacity_frames);
    AAudioStreamBuilder_setInputPreset(builder, preset);

    res = AAudioStreamBuilder_openStream(builder, &stream);
    AAudioStreamBuilder_delete(builder);

    if (res != AAUDIO_OK) {
        pa_log_debug("AAudio input openStream(preset=%d) failed: %d (%s)",
                     (int) preset, (int) res, AAudio_convertResultToText(res));
        return NULL;
    }

    return stream;
}

/* openStream 成功后同步一次客户端状态；刚打开的成功流至少视为 OPEN。 */
static aaudio_stream_state_t stream_state_after_open(AAudioStream *stream) {
    aaudio_stream_state_t state = AAudioStream_getState(stream);
    aaudio_stream_state_t next = state;

    if (AAudioStream_waitForStateChange(stream, AAUDIO_STREAM_STATE_UNKNOWN, &next, 0) == AAUDIO_OK)
        state = next;

    if (state == AAUDIO_STREAM_STATE_UNINITIALIZED || state == AAUDIO_STREAM_STATE_UNKNOWN)
        state = AAUDIO_STREAM_STATE_OPEN;

    return state;
}

/* 采集线程：按 preset 降级顺序打开输入流。 */
static AAudioStream *open_input_stream_capture(struct userdata *u) {
    static const aaudio_input_preset_t presets[] = {
        AAUDIO_INPUT_PRESET_VOICE_RECOGNITION,
        AAUDIO_INPUT_PRESET_GENERIC,
    };
    unsigned i;

    for (i = 0; i < PA_ELEMENTSOF(presets); i++) {
        AAudioStream *stream = try_open_input_stream(u, presets[i]);
        if (stream) {
            int32_t rate = AAudioStream_getSampleRate(stream);
            int32_t channels = AAudioStream_getChannelCount(stream);

            if (rate != (int32_t) u->ss.rate || channels != (int32_t) u->ss.channels)
                pa_log_warn("AAudio source: opened stream spec %d Hz/%d ch differs from source spec %u Hz/%u ch",
                            rate, channels, u->ss.rate, u->ss.channels);

            pa_log_info("AAudio source stream opened: rate=%d channels=%d format=%s preset=%d",
                        rate, channels, pa_sample_format_to_string(u->ss.format), (int) presets[i]);
            return stream;
        }
    }

    return NULL;
}

static bool stream_state_needs_stop(aaudio_stream_state_t state) {
    return state == AAUDIO_STREAM_STATE_STARTING ||
           state == AAUDIO_STREAM_STATE_STARTED ||
           state == AAUDIO_STREAM_STATE_PAUSING ||
           state == AAUDIO_STREAM_STATE_PAUSED ||
           state == AAUDIO_STREAM_STATE_STOPPING ||
           state == AAUDIO_STREAM_STATE_FLUSHING ||
           state == AAUDIO_STREAM_STATE_FLUSHED;
}

/* 采集线程：请求停流并等待到 STOPPED（有界），不关闭流，返回最终流状态。 */
static aaudio_stream_state_t stop_stream_wait_stopped(AAudioStream *stream, aaudio_stream_state_t state) {
    aaudio_result_t res;
    pa_usec_t deadline;

    if (!stream || !stream_state_needs_stop(state))
        return state;

    res = AAudioStream_requestStop(stream);
    if (res != AAUDIO_OK)
        pa_log_debug("AAudioStream_requestStop() returned %d (%s)",
                     (int) res, AAudio_convertResultToText(res));

    deadline = pa_rtclock_now() + STOP_TIMEOUT_USEC;
    while (state != AAUDIO_STREAM_STATE_STOPPED &&
           state != AAUDIO_STREAM_STATE_CLOSED &&
           state != AAUDIO_STREAM_STATE_DISCONNECTED &&
           state != AAUDIO_STREAM_STATE_OPEN &&
           state != AAUDIO_STREAM_STATE_UNINITIALIZED &&
           state != AAUDIO_STREAM_STATE_UNKNOWN) {
        aaudio_stream_state_t next = state;

        if (pa_rtclock_now() >= deadline) {
            pa_log_debug("AAudio input stop timed out (state=%d)", (int) state);
            break;
        }

        res = AAudioStream_waitForStateChange(stream, state, &next, 20 * 1000 * 1000);
        if (res == AAUDIO_OK)
            state = next;
        else
            state = AAudioStream_getState(stream);
    }

    return state;
}

/* 采集线程：停流（等待 STOPPED，有界）并关闭释放输入流。 */
static void close_stream_capture(struct userdata *u, AAudioStream **pstream) {
    AAudioStream *stream;
    aaudio_stream_state_t state;
    aaudio_result_t res;

    pa_assert(u);
    if (!pstream || !*pstream)
        return;

    stream = *pstream;
    *pstream = NULL;

    state = AAudioStream_getState(stream);
    state = stop_stream_wait_stopped(stream, state);
    (void) state;

    res = AAudioStream_close(stream);
    if (res != AAUDIO_OK)
        pa_log_warn("AAudioStream_close() returned %d (%s)", (int) res, AAudio_convertResultToText(res));

    pa_atomic_store(&u->latency_usec, 0);
}

static void update_latency_capture(struct userdata *u, AAudioStream *stream) {
    int64_t written, read, buffered;
    pa_usec_t latency;

    written = AAudioStream_getFramesWritten(stream);
    read = AAudioStream_getFramesRead(stream);
    buffered = written - read;
    if (buffered < 0)
        buffered = 0;

    /* AAudio 内部缓冲剩余帧 + 半个读块（近似值） */
    latency = u->block_usec / 2;
    if (u->ss.rate > 0)
        latency += (pa_usec_t) (buffered * (int64_t) PA_USEC_PER_SEC / (int64_t) u->ss.rate);

    if (latency > MAX_LATENCY_USEC)
        latency = MAX_LATENCY_USEC;

    pa_atomic_store(&u->latency_usec, (int) latency);
}

/* 采集线程主循环：唯一接触 AAudioStream 的地方。 */
static void capture_thread_func(void *userdata) {
    struct userdata *u = userdata;
    AAudioStream *stream = NULL;
    aaudio_stream_state_t stream_state = AAUDIO_STREAM_STATE_UNINITIALIZED;
    pa_usec_t retry_after = 0;
    pa_usec_t start_deadline = 0;
    bool start_requested = false;
    unsigned zero_reads = 0;
    aaudio_result_t res;

    pa_assert(u);
    pa_log_debug("AAudio capture thread starting");

    for (;;) {
        int target;

        if (pa_atomic_load(&u->shutdown))
            break;

        target = pa_atomic_load(&u->source_state);

        /* ---- RUNNING：打开/保持流并启动读取 ---- */
        if (target == PA_SOURCE_RUNNING) {
            if (!stream) {
                if (retry_after > 0 && pa_rtclock_now() < retry_after) {
                    pa_msleep(20);
                    continue;
                }
                retry_after = 0;
                start_requested = false;

                stream = open_input_stream_capture(u);
                if (!stream) {
                    if (pa_log_ratelimit(PA_LOG_WARN))
                        pa_log_warn("Failed to open AAudio input stream, will retry.");
                    retry_after = pa_rtclock_now() + OPEN_RETRY_USEC;
                    continue;
                }

                stream_state = stream_state_after_open(stream);
                zero_reads = 0;
                start_deadline = 0;

                /* openStream 可能耗时，期间 PA 可能已改变状态：交给下一轮按新状态处理 */
                if (pa_atomic_load(&u->shutdown) ||
                    pa_atomic_load(&u->source_state) != PA_SOURCE_RUNNING)
                    continue;
            }

            if (stream_state == AAUDIO_STREAM_STATE_STARTED) {
                start_requested = false;

                /* 常规拷贝读，一次读一块（约 10ms） */
                pa_memblock *b;
                void *buf;
                aaudio_result_t got;
                size_t max_bytes = (size_t) u->frames_per_read * u->frame_size;

                b = pa_memblock_new(u->core->mempool, max_bytes);
                buf = pa_memblock_acquire(b);
                got = AAudioStream_read(stream, buf, u->frames_per_read, READ_TIMEOUT_NS);
                pa_memblock_release(b);

                if (got > 0) {
                    zero_reads = 0;
                    update_latency_capture(u, stream);

                    if (pa_atomic_load(&u->source_state) == PA_SOURCE_RUNNING &&
                        !pa_atomic_load(&u->shutdown)) {
                        if (pa_atomic_load(&u->queued_chunks) < MAX_QUEUED_CHUNKS) {
                            pa_memchunk chunk;

                            chunk.memblock = b;
                            chunk.index = 0;
                            chunk.length = (size_t) got * u->frame_size;

                            pa_atomic_inc(&u->queued_chunks);
                            pa_asyncmsgq_post(u->aaudio_msgq, PA_MSGOBJECT(u->source),
                                              SOURCE_MESSAGE_POST, NULL, 0, &chunk, NULL);
                        } else if (pa_log_ratelimit(PA_LOG_WARN))
                            pa_log_warn("AAudio source: data queue full, dropping %d frames", (int) got);
                    }

                    pa_memblock_unref(b);
                } else if (got == 0) {
                    pa_memblock_unref(b);

                    /* 连续超时无数据时同步一次流状态，及时发现对端断开/停止 */
                    if (++zero_reads >= 5) {
                        aaudio_stream_state_t next = AAUDIO_STREAM_STATE_UNKNOWN;

                        zero_reads = 0;
                        res = AAudioStream_waitForStateChange(
                            stream, AAUDIO_STREAM_STATE_UNKNOWN, &next, 0);
                        if (res == AAUDIO_OK)
                            stream_state = next;
                        else
                            stream_state = AAudioStream_getState(stream);

                        if (stream_state != AAUDIO_STREAM_STATE_STARTED)
                            pa_log_warn("AAudio source stream state changed to %d while reading",
                                        (int) stream_state);
                    }
                } else {
                    pa_memblock_unref(b);

                    if (pa_atomic_load(&u->source_state) == PA_SOURCE_RUNNING &&
                        !pa_atomic_load(&u->shutdown)) {
                        pa_log_warn("AAudioStream_read() failed: %d (%s)",
                                    (int) got, AAudio_convertResultToText(got));
                        close_stream_capture(u, &stream);
                        stream_state = AAUDIO_STREAM_STATE_UNINITIALIZED;
                        retry_after = pa_rtclock_now() + OPEN_RETRY_USEC;
                    }
                }
                continue;
            }

            /* 未启动/已停止（OPEN/STOPPED 等）：启动流 */
            if (stream_state == AAUDIO_STREAM_STATE_OPEN ||
                stream_state == AAUDIO_STREAM_STATE_STOPPED ||
                stream_state == AAUDIO_STREAM_STATE_PAUSED ||
                stream_state == AAUDIO_STREAM_STATE_FLUSHED) {
                if (pa_atomic_load(&u->shutdown) ||
                    pa_atomic_load(&u->source_state) != PA_SOURCE_RUNNING)
                    continue;

                /* 已发出 requestStart 但客户端状态尚未切到 STARTING/STARTED：
                 * 等待状态变化，绝不重复调用 requestStart */
                if (start_requested) {
                    aaudio_stream_state_t next = stream_state;

                    if (pa_rtclock_now() >= start_deadline) {
                        pa_log_warn("AAudio source start timed out (state=%d), reopening", (int) stream_state);
                        close_stream_capture(u, &stream);
                        stream_state = AAUDIO_STREAM_STATE_UNINITIALIZED;
                        start_requested = false;
                        retry_after = pa_rtclock_now() + OPEN_RETRY_USEC;
                        continue;
                    }

                    res = AAudioStream_waitForStateChange(stream, stream_state, &next, 20 * 1000 * 1000);
                    if (res == AAUDIO_OK)
                        stream_state = next;
                    else
                        stream_state = AAudioStream_getState(stream);
                    continue;
                }

                res = AAudioStream_requestStart(stream);
                if (res != AAUDIO_OK) {
                    pa_log_warn("AAudioStream_requestStart() failed: %d (%s)",
                                (int) res, AAudio_convertResultToText(res));
                    close_stream_capture(u, &stream);
                    stream_state = AAUDIO_STREAM_STATE_UNINITIALIZED;
                    start_requested = false;
                    retry_after = pa_rtclock_now() + OPEN_RETRY_USEC;
                    continue;
                }

                start_requested = true;
                start_deadline = pa_rtclock_now() + START_TIMEOUT_USEC;
                stream_state = AAudioStream_getState(stream);
                zero_reads = 0;
                continue;
            }

            /* 流断开/关闭/未知：关闭后重建 */
            if (stream_state == AAUDIO_STREAM_STATE_DISCONNECTED ||
                stream_state == AAUDIO_STREAM_STATE_CLOSED ||
                stream_state == AAUDIO_STREAM_STATE_UNINITIALIZED ||
                stream_state == AAUDIO_STREAM_STATE_UNKNOWN) {
                pa_log_warn("AAudio source stream invalid (state=%d), reopening", (int) stream_state);
                close_stream_capture(u, &stream);
                stream_state = AAUDIO_STREAM_STATE_UNINITIALIZED;
                retry_after = pa_rtclock_now() + OPEN_RETRY_USEC;
                continue;
            }

            /* 过渡态（STARTING/STOPPING/PAUSING/FLUSHING 等）：等待变化 */
            {
                aaudio_stream_state_t next = stream_state;

                if (start_deadline == 0)
                    start_deadline = pa_rtclock_now() + START_TIMEOUT_USEC;
                if (pa_rtclock_now() >= start_deadline) {
                    pa_log_warn("AAudio source start timed out (state=%d), reopening", (int) stream_state);
                    close_stream_capture(u, &stream);
                    stream_state = AAUDIO_STREAM_STATE_UNINITIALIZED;
                    retry_after = pa_rtclock_now() + OPEN_RETRY_USEC;
                    continue;
                }

                res = AAudioStream_waitForStateChange(stream, stream_state, &next, 20 * 1000 * 1000);
                if (res == AAUDIO_OK)
                    stream_state = next;
                else
                    stream_state = AAudioStream_getState(stream);
            }
            continue;
        }

        /* ---- IDLE（常规空闲）：保持流打开，不启动、不读取 ---- */
        if (target == PA_SOURCE_IDLE) {
            if (!stream) {
                if (retry_after > 0 && pa_rtclock_now() < retry_after) {
                    pa_msleep(20);
                    continue;
                }
                retry_after = 0;
                start_requested = false;

                stream = open_input_stream_capture(u);
                if (!stream) {
                    if (pa_log_ratelimit(PA_LOG_WARN))
                        pa_log_warn("Failed to open AAudio input stream in IDLE, will retry.");
                    retry_after = pa_rtclock_now() + OPEN_RETRY_USEC;
                    continue;
                }

                /* 新打开的流处于 OPEN（未 start），不计 AppOps 录音时长 */
                stream_state = stream_state_after_open(stream);
                start_deadline = 0;
                zero_reads = 0;
                continue;
            }

            /* 从 RUNNING 回到 IDLE：停掉流（STOPPED，不关闭，不再读取） */
            if (stream_state != AAUDIO_STREAM_STATE_OPEN &&
                stream_state != AAUDIO_STREAM_STATE_STOPPED) {
                pa_log_debug("AAudio source IDLE: stopping input stream without closing (state=%d)",
                             (int) stream_state);
                stream_state = stop_stream_wait_stopped(stream, stream_state);
                start_requested = false;
                pa_atomic_store(&u->latency_usec, 0);

                if (stream_state != AAUDIO_STREAM_STATE_STOPPED &&
                    stream_state != AAUDIO_STREAM_STATE_OPEN) {
                    pa_log_warn("AAudio source: failed to stop stream for IDLE (state=%d), closing",
                                (int) stream_state);
                    close_stream_capture(u, &stream);
                    stream_state = AAUDIO_STREAM_STATE_UNINITIALIZED;
                    start_requested = false;
                    retry_after = pa_rtclock_now() + OPEN_RETRY_USEC;
                    continue;
                }
            }

            /* 常规空闲：不读取流，等待状态变化（RUNNING/SUSPENDED/销毁） */
            pa_mutex_lock(u->mutex);
            while (pa_atomic_load(&u->source_state) == PA_SOURCE_IDLE &&
                   !pa_atomic_load(&u->shutdown))
                pa_cond_wait(u->cond, u->mutex);
            pa_mutex_unlock(u->mutex);
            continue;
        }

        /* ---- SUSPENDED（idle 挂起）及其它非活动状态：直接关闭流 ---- */
        if (stream) {
            pa_log_debug("AAudio source state %s: stopping and closing input stream",
                         pa_source_state_to_string((pa_source_state_t) target));
            close_stream_capture(u, &stream);
            stream_state = AAUDIO_STREAM_STATE_UNINITIALIZED;
            start_requested = false;
            zero_reads = 0;
            retry_after = 0;
        }

        /* 等待状态离开当前非活动状态或销毁 */
        pa_mutex_lock(u->mutex);
        while (pa_atomic_load(&u->source_state) == target &&
               !pa_atomic_load(&u->shutdown))
            pa_cond_wait(u->cond, u->mutex);
        pa_mutex_unlock(u->mutex);
    }

    close_stream_capture(u, &stream);
    pa_log_debug("AAudio capture thread finished");
}

static int source_process_msg(pa_msgobject *o, int code, void *data, int64_t offset, pa_memchunk *chunk) {
    pa_source *s = PA_SOURCE(o);
    struct userdata *u = s->userdata;

    switch (code) {
        case PA_SOURCE_MESSAGE_GET_LATENCY:
            *((int64_t*) data) = (int64_t) pa_atomic_load(&u->latency_usec);
            return 0;

        case SOURCE_MESSAGE_POST:
            pa_atomic_dec(&u->queued_chunks);

            /* 只在 RUNNING 时投递；IDLE/SUSPENDED 的残留块直接丢弃 */
            if (chunk && chunk->memblock && s->thread_info.state == PA_SOURCE_RUNNING)
                pa_source_post(s, chunk);
            return 0;
    }

    return pa_source_process_msg(o, code, data, offset, chunk);
}

/* 在 PA IO 线程中执行：把 PA source 状态变化通知采集线程。 */
static int source_set_state_in_io_thread_cb(pa_source *s, pa_source_state_t new_state,
                                            pa_suspend_cause_t new_suspend_cause) {
    struct userdata *u;

    pa_assert(s);
    pa_assert_se(u = s->userdata);
    (void) new_suspend_cause;

    if (s->thread_info.state != new_state)
        pa_log_debug("AAudio source state %s -> %s",
                     pa_source_state_to_string(s->thread_info.state),
                     pa_source_state_to_string(new_state));

    pa_mutex_lock(u->mutex);
    pa_atomic_store(&u->source_state, (int) new_state);
    pa_cond_signal(u->cond, 1);
    pa_mutex_unlock(u->mutex);

    return 0;
}

/* PA IO 线程：只服务 PA 消息队列和 aaudio_msgq（数据投递/状态切换）。 */
static void thread_func(void *userdata) {
    struct userdata *u = userdata;

    pa_assert(u);
    pa_log_debug("AAudio source IO thread starting");
    pa_thread_mq_install(&u->thread_mq);

    for (;;) {
        int ret;

        if ((ret = pa_rtpoll_run(u->rtpoll)) < 0)
            goto fail;

        if (ret == 0)
            goto finish;
    }

fail:
    /* 非正常退出：继续处理消息直到收到 SHUTDOWN */
    pa_asyncmsgq_post(u->thread_mq.outq, PA_MSGOBJECT(u->core),
                      PA_CORE_MESSAGE_UNLOAD_MODULE, u->module, 0, NULL, NULL);
    pa_asyncmsgq_wait_for(u->thread_mq.inq, PA_MESSAGE_SHUTDOWN);

finish:
    pa_log_debug("AAudio source IO thread shutting down");
}

int pa__init(pa_module *m) {
    struct userdata *u = NULL;
    pa_modargs *ma = NULL;
    pa_source_new_data data;
    bool data_valid = false;
    const char *format_str, *cm;
    uint32_t rate = 48000, channels = 1, pm = 2, latency_msec = 0;
    bool has_channels;
    pa_sample_spec ss;
    pa_channel_map map;

    pa_assert(m);

    m->userdata = u = pa_xnew0(struct userdata, 1);
    u->core = m->core;
    u->module = m;
    u->rtpoll = pa_rtpoll_new();
    u->mutex = pa_mutex_new(false, false);
    u->cond = pa_cond_new();

    pa_atomic_store(&u->shutdown, 0);
    pa_atomic_store(&u->source_state, PA_SOURCE_INIT);
    pa_atomic_store(&u->queued_chunks, 0);
    pa_atomic_store(&u->latency_usec, 0);

    if (pa_thread_mq_init(&u->thread_mq, m->core->mainloop, u->rtpoll) < 0) {
        pa_log("pa_thread_mq_init() failed.");
        goto fail;
    }
    u->thread_mq_initialized = true;

    u->aaudio_msgq = pa_asyncmsgq_new(0);
    if (!u->aaudio_msgq) {
        pa_log("pa_asyncmsgq_new() failed.");
        goto fail;
    }

    u->rtpoll_item = pa_rtpoll_item_new_asyncmsgq_read(u->rtpoll, PA_RTPOLL_EARLY - 1, u->aaudio_msgq);

    if (!(ma = pa_modargs_new(m->argument, valid_modargs))) {
        pa_log("Failed to parse module arguments.");
        goto fail;
    }

    /* 采样规格：默认 48kHz / mono / float32le，可由 modargs 覆盖 */
    ss.format = PA_SAMPLE_FLOAT32LE;
    ss.rate = 48000;
    ss.channels = 1;

    format_str = pa_modargs_get_value(ma, "format", NULL);
    if (format_str) {
        pa_sample_format_t fmt = pa_parse_sample_format(format_str);
        if (fmt != PA_SAMPLE_FLOAT32LE && fmt != PA_SAMPLE_S16LE) {
            pa_log("Unsupported format '%s' (only float32le and s16le are supported).", format_str);
            goto fail;
        }
        ss.format = fmt;
    }

    if (pa_modargs_get_value_u32(ma, "rate", &rate) < 0 || rate < 8000 || rate > 192000) {
        pa_log("Invalid or out-of-range rate: %u", rate);
        goto fail;
    }
    ss.rate = rate;

    has_channels = pa_modargs_get_value(ma, "channels", NULL) != NULL;
    if (pa_modargs_get_value_u32(ma, "channels", &channels) < 0) {
        pa_log("Invalid channels.");
        goto fail;
    }
    if (channels < 1 || channels > 2) {
        pa_log("Unsupported channels %u (only 1 or 2 are supported for AAudio input).", channels);
        goto fail;
    }
    ss.channels = channels;

    if (pa_modargs_get_value_u32(ma, "latency", &latency_msec) < 0 || latency_msec > 2000) {
        pa_log("Invalid latency: %u ms", latency_msec);
        goto fail;
    }

    if (pa_modargs_get_value_u32(ma, "pm", &pm) < 0 || pm > 2) {
        pa_log("Invalid pm: %u (0=NONE, 1=POWER_SAVING, 2=LOW_LATENCY)", pm);
        goto fail;
    }

    cm = pa_modargs_get_value(ma, "channel_map", NULL);
    if (cm) {
        if (pa_channel_map_parse(&map, cm) < 0) {
            pa_log("Invalid channel_map '%s'.", cm);
            goto fail;
        }
        if (has_channels) {
            if (map.channels != ss.channels) {
                pa_log("channel_map has %u channels but channels=%u.", map.channels, ss.channels);
                goto fail;
            }
        } else {
            if (map.channels < 1 || map.channels > 2) {
                pa_log("Unsupported channel_map channel count %u.", map.channels);
                goto fail;
            }
            ss.channels = map.channels;
        }
    } else
        pa_channel_map_init_auto(&map, ss.channels, PA_CHANNEL_MAP_DEFAULT);

    u->ss = ss;
    u->map = map;
    u->frame_size = pa_frame_size(&u->ss);
    u->pm = pm;

    u->frames_per_read = (int32_t) ((u->ss.rate * READ_BLOCK_MSEC) / 1000);
    if (u->frames_per_read < 64)
        u->frames_per_read = 64;
    u->block_usec = (pa_usec_t) u->frames_per_read * PA_USEC_PER_SEC / u->ss.rate;

    if (latency_msec > 0) {
        uint64_t frames = (uint64_t) u->ss.rate * latency_msec / 1000;

        if (frames < (uint64_t) u->frames_per_read * 2)
            frames = (uint64_t) u->frames_per_read * 2;
        if (frames > INT32_MAX)
            frames = INT32_MAX;
        u->buffer_capacity_frames = (uint32_t) frames;
    }

    pa_source_new_data_init(&data);
    data_valid = true;
    data.driver = __FILE__;
    data.module = m;
    pa_source_new_data_set_name(&data, pa_modargs_get_value(ma, "source_name", DEFAULT_SOURCE_NAME));
    pa_source_new_data_set_sample_spec(&data, &u->ss);
    pa_source_new_data_set_channel_map(&data, &u->map);

    pa_proplist_sets(data.proplist, PA_PROP_DEVICE_DESCRIPTION, _("AAudio Input"));
    pa_proplist_sets(data.proplist, PA_PROP_DEVICE_CLASS, "sound");
    pa_proplist_sets(data.proplist, PA_PROP_DEVICE_API, "aaudio");
    pa_proplist_sets(data.proplist, "device.icon_name", "audio-input-microphone");

    if (pa_modargs_get_proplist(ma, "source_properties", data.proplist, PA_UPDATE_REPLACE) < 0) {
        pa_log("Invalid source_properties.");
        goto fail;
    }

    u->source = pa_source_new(m->core, &data,
                              PA_SOURCE_HARDWARE | PA_SOURCE_LATENCY | PA_SOURCE_DYNAMIC_LATENCY);
    pa_source_new_data_done(&data);
    data_valid = false;

    if (!u->source) {
        pa_log("Failed to create source object.");
        goto fail;
    }

    u->source->parent.process_msg = source_process_msg;
    u->source->set_state_in_io_thread = source_set_state_in_io_thread_cb;
    u->source->userdata = u;

    pa_source_set_asyncmsgq(u->source, u->thread_mq.inq);
    pa_source_set_rtpoll(u->source, u->rtpoll);
    pa_source_set_latency_range(u->source, MIN_LATENCY_USEC, MAX_LATENCY_USEC);

    if (!(u->thread = pa_thread_new("aaudio-source", thread_func, u))) {
        pa_log("Failed to create PA IO thread.");
        goto fail;
    }

    if (!(u->capture_thread = pa_thread_new("aaudio-capture", capture_thread_func, u))) {
        pa_log("Failed to create AAudio capture thread.");
        goto fail;
    }

    /* 注意：模块加载时不打开任何 AAudio 输入流；source 进入 RUNNING 才开流 */
    pa_source_put(u->source);

    pa_modargs_free(ma);
    return 0;

fail:
    if (data_valid)
        pa_source_new_data_done(&data);
    if (ma)
        pa_modargs_free(ma);

    pa__done(m);
    return -1;
}

int pa__get_n_used(pa_module *m) {
    struct userdata *u;

    pa_assert(m);
    pa_assert_se(u = m->userdata);

    return (int) pa_source_linked_by(u->source);
}

void pa__done(pa_module *m) {
    struct userdata *u;

    pa_assert(m);

    if (!(u = m->userdata))
        return;

    /* 1) 先让采集线程停下：确保 AAudio 流 requestStop -> STOPPED -> close，
     *    空闲/退出时系统中不残留任何打开的录音流。 */
    if (u->mutex && u->cond) {
        pa_mutex_lock(u->mutex);
        pa_atomic_store(&u->shutdown, 1);
        pa_cond_signal(u->cond, 1);
        pa_mutex_unlock(u->mutex);
    } else
        pa_atomic_store(&u->shutdown, 1);

    if (u->capture_thread) {
        pa_thread_free(u->capture_thread);
        u->capture_thread = NULL;
    }

    /* 2) 此时 PA IO 线程仍存活，可安全 unlink source（会同步状态消息到 IO 线程） */
    if (u->source)
        pa_source_unlink(u->source);

    /* 3) 关闭 PA IO 线程 */
    if (u->thread) {
        pa_asyncmsgq_send(u->thread_mq.inq, NULL, PA_MESSAGE_SHUTDOWN, NULL, 0, NULL);
        pa_thread_free(u->thread);
        u->thread = NULL;
    }

    if (u->thread_mq_initialized) {
        pa_thread_mq_done(&u->thread_mq);
        u->thread_mq_initialized = false;
    }

    if (u->source) {
        pa_source_unref(u->source);
        u->source = NULL;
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

    if (u->cond) {
        pa_cond_free(u->cond);
        u->cond = NULL;
    }

    if (u->mutex) {
        pa_mutex_free(u->mutex);
        u->mutex = NULL;
    }

    pa_xfree(u);
    m->userdata = NULL;
}