# module-aaudio-sink-write.c 现场交叉编译验证记录

结论先行：**模块源码不需要任何修改，用真 NDK + 真 PulseAudio 17.0 + 真 AAudio 头文件，零警告编译，并按 PA 的模块链接规则（含 `-Wl,--no-undefined`）成功产出 `module-aaudio-sink-write.so`。**
需要打补丁的只有 PulseAudio 上游在 bionic 下的既有缺口（与这个模块无关）。

## 1. 环境

| 项 | 值 |
|---|---|
| NDK | android-ndk-r27c（clang 18） |
| 目标三元组 | `aarch64-linux-android26`（`--sysroot=<ndk>/.../sysroot`） |
| PulseAudio | 17.0 官方源码包 `pulseaudio-17.0.tar.xz` |
| 额外依赖 | libsndfile 1.2.2（cmake 交叉编 static）、libltdl（libtool 2.4.7，`-fPIC` 编 static） |
| meson / ninja | 1.12.1 / 1.10.1 |

交叉文件要点（`android-cross.ini`）：

```ini
[binaries]
c        = '<ndk>/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android26-clang'
ar       = '<ndk>/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-ar'
pkgconfig= '/usr/bin/pkg-config'

[host_machine]
system='android'  cpu_family='aarch64'  cpu='aarch64'  endian='little'

[built-in options]
c_args      = ['-I<prefix>/include', '-DANDROID']
c_link_args = ['-L<prefix>/lib']
```

configure 命令（关闭所有可有可无的依赖）：

```
meson setup pa-build pulseaudio-17.0 --cross-file android-cross.ini \
  -Ddoxygen=false -Ddatabase=simple -Ddaemon=true -Dclient=true \
  -Dtests=false -Dman=false -Dhal-compat=false -Dvalgrind=disabled \
  -Ddbus=disabled -Dglib=disabled -Dx11=disabled -Dalsa=disabled -Dbluez5=disabled \
  -Dgstreamer=disabled -Dgtk=disabled -Djack=disabled -Dlirc=disabled -Dopenssl=disabled \
  -Dsystemd=disabled -Dudev=disabled -Doss-output=disabled -Davahi=disabled \
  -Dwebrtc-aec=disabled -Dfftw=disabled -Dorc=disabled -Dsamplerate=disabled \
  -Dsoxr=disabled -Dspeex=disabled -Dasyncns=disabled
```

## 2. 模块接入 meson 的方式（与他们树的写法一致）

`src/modules/meson.build`：

```meson
aaudio_dep = cc.find_library('aaudio', required : true)
...
[ 'module-aaudio-sink-write', 'module-aaudio-sink-write.c', [], [], [aaudio_dep] ],
```

configure 输出里可以看到 `Library aaudio found: YES`，说明 NDK sysroot 的 `libaaudio.so` 被正常识别。

## 3. 构建结果

```
[1/1] Compiling C object src/modules/module-aaudio-sink-write.so.p/module-aaudio-sink-write.c.o   ← 零警告
[3/3] Linking target src/modules/module-aaudio-sink-write.so
```

产物：

```
ELF 64-bit LSB shared object, ARM aarch64
NEEDED: libpulse.so / libpulsecommon-17.0.so / libpulsecore-17.0.so / libaaudio.so / libc.so
导出:   module_aaudio_sink_write_LTX_pa__init / __done / __get_n_used / __get_author / ...
```

同时整条链也跑通了：

```
src/pulse/libpulse.so
src/pulsecore/libpulsecore-17.0.so
src/daemon/pulseaudio          ← ELF aarch64 PIE，interpreter /system/bin/linker64
```

## 4. 为让上游 PA 在 bionic 下编过，必须补的 5 处（都是 PA 自身的问题）

| # | 位置 | 现象 | 处理 |
|---|---|---|---|
| 1 | `meson.build` intl 段 | bionic 无 `dgettext`，上游是 `find_library('intl')` 且 `required:true` → `ERROR: C library 'intl' not found` | 改成 `required:false`，找不到就 `[]` |
| 2 | `meson.build:175` `cdata.set('ENABLE_NLS', 1)` | `i18n.h` 无条件 `#include <libintl.h>` → 整个 libpulsecommon 编不过 | Android 上不定义 `ENABLE_NLS`（`_()` 退化为恒等宏） |
| 3 | `config.h` `HAVE_EXECINFO_H` | NDK 的 `execinfo.h` 把 `backtrace()` 声明挂在 `__INTRODUCED_IN(33)`，API26 下不可见 → `log.c` 报 implicit declaration | `#undef HAVE_EXECINFO_H` |
| 4 | `config.h` `HAVE_PTHREAD_PRIO_INHERIT` | bionic 无 `pthread_mutexattr_setprotocol` → `mutex-posix.c` 编不过 | `#undef HAVE_PTHREAD_PRIO_INHERIT` |
| 5 | `config.h` `HAVE_SYS_CAPABILITY_H` | NDK 确实有 `sys/capability.h`，但那是 Android 自己的 capget/capset API，不是 libcap 的 `cap_t/cap_init` → `caps.c` 编不过 | `#undef HAVE_SYS_CAPABILITY_H`。**这一条正是你最早看到的那句 “built without capabilities support” 的来源**：caps.c 走 fallback 分支，运行时就会打印它 |

另外两处工程性细节：

- libpulse 的 version script（`libpulse.sym`）里列了 `pa_glib_mainloop_*`、`pa_simple_*`，在 `-Dglib=disabled` 时会变成未定义版本符号 → lld 报 `version script assignment ... failed`。加 `-Wl,--undefined-version` 即可。
- 给 PA 链的 libltdl 必须用 `-fPIC` 编，否则 `libpulsecore.so` 链接时 `R_AARCH64_ADR_PREL_PG_HI21` 报 `recompile with -fPIC`。

## 5. 模块本身被验证过的点

- 所有 `<pulsecore/*>` 结构体成员、回调签名、`pa_modargs_*` / `pa_sink_*` / `pa_thread_mq_*` 调用与 17.0 真实头文件一致（`pa_thread_mq_init` 在 17.0 就是返回 `int`，`pa_asyncmsgq_post` 是 7 参、返回 void）。
- `AAudioStream_write / getState / waitForStateChange / requestStart / requestStop / getSampleRate / getFramesPerBurst / getBufferSizeInFrames` 全部在 API26 的 `libaaudio.so` 里存在（`--no-undefined` 能链接成功即是证明，少一个符号必定失败）。
- `PA_MODULE_NAME` 展开成 `module_aaudio_sink_write_LTX_pa__*`，模块入口可被 daemon `dlsym` 找到。
- 编译期零警告（`-Wall -Wextra`，meson 默认还带 `-Winvalid-pch` 等）。
