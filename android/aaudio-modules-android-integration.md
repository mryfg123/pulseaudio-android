# AAudio 三个模块接入 PulseAudio 17.0（Android / API 28）

## 0. 改名后的三个模块

| 源文件 | 模块名 | 模式 | 默认 sink 名 | 来源 |
|---|---|---|---|---|
| `module-null-sink.c` | `module-null-sink` | 时钟空 sink | `null` | 上游原样，未改动 |
| `module-aaudio-sink.c` | `module-aaudio-sink` | **普通**：RT 线程 `pa_sink_render()` + `AAudioStream_write()` 阻塞写，有一次拷贝 | `AAudio sink` | 由原 `module-aaudio-sink-write.c` 改名 |
| `module-aaudio-mmap-sink.c` | `module-aaudio-mmap-sink` | **高级**：共享缓冲 / 零拷贝，注册 data callback，用 `pa_memblock_new_fixed()` 把 AAudio buffer 包成 memchunk | `AAudio mmap sink` | 由原 `module-aaudio-sink.c` 改名 |

加载：

```
load-module module-aaudio-sink      sink_name=aaudio      rate=48000 latency=50
load-module module-aaudio-mmap-sink sink_name=aaudio_mmap rate=48000 latency=50
```

两个模块可以同时加载，默认 sink 名不冲突。

## 1. meson 接入（已包含在补丁里）

`src/modules/meson.build`：

```meson
# [android-patch] NDK sysroot 里自带 libaaudio.so（API 26+）
aaudio_dep = cc.find_library('aaudio', required : true)

all_modules = [
  ...
  [ 'module-null-sink', 'module-null-sink.c' ],
  # [android-patch] 两个 AAudio sink：普通（阻塞写）与高级（mmap / 共享缓冲零拷贝）
  [ 'module-aaudio-sink', 'module-aaudio-sink.c', [], [], [aaudio_dep] ],
  [ 'module-aaudio-mmap-sink', 'module-aaudio-mmap-sink.c', [], [], [aaudio_dep] ],
```

模块入口符号由 meson 传入的 `-DPA_MODULE_NAME=<name>` 展开，产物里是
`module_aaudio_sink_LTX_pa__init` / `module_aaudio_mmap_sink_LTX_pa__init`，daemon 能正常 `dlsym`。

## 2. 已知错误与修法（6 条，全部在补丁内）

| # | 现象 | 根因 | 修法 |
|---|---|---|---|
| 1 | `ERROR: C shared or static library 'intl' not found` | bionic 无 GNU gettext，上游 `cc.find_library('intl')` 是 `required:true` | 改成 `required:false`，找不到就置空列表 |
| 2 | `i18n.h: fatal error: 'libintl.h' file not found`（libpulsecommon 全线编不过） | 上游无条件 `cdata.set('ENABLE_NLS', 1)` | Android 上不定义 `ENABLE_NLS`，`_()` 退化为恒等宏 |
| 3 | `log.c: implicit declaration of function 'backtrace'` | NDK 的 `execinfo.h` 把 `backtrace()` 挂在 `__INTRODUCED_IN(33)`，API28 下声明不可见 | Android 上从 header 探测列表里跳过 `execinfo.h` |
| 4 | `mutex-posix.c: implicit declaration of 'pthread_mutexattr_setprotocol'` | bionic 不支持 `PTHREAD_PRIO_INHERIT` | Android 上不定义 `HAVE_PTHREAD_PRIO_INHERIT` |
| 5 | `caps.c: use of undeclared identifier 'cap_t'` | NDK 确实有 `sys/capability.h`，但那是 Android 的 capget/capset API，不是 libcap 的 `cap_t/cap_init` | Android 上跳过 `sys/capability.h`。**这条正是“built without capabilities support”那条告警的来源**：caps.c 走 fallback 分支，运行时就打印它 |
| 6 | `ld.lld: version script assignment of 'PULSE_0' to symbol 'pa_simple_drain' failed` | `src/pulse/map-file` 列了 `pa_glib_mainloop_*` / `pa_simple_*`，`-Dglib=disabled` 时这些符号不存在 | 全局加 `add_project_link_arguments('-Wl,--undefined-version')` |

依赖侧还有一条**构建参数**要求（不属于源码补丁）：

- 给 PA 链接的 **libltdl 必须用 `-fPIC` 编译**，否则 `libpulsecore.so` 链接时报
  `relocation R_AARCH64_ADR_PREL_PG_HI21 ... recompile with -fPIC`。

## 3. API 版本 28

交叉文件用 `aarch64-linux-android28`：

```ini
[binaries]
c  = '<ndk>/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android28-clang'
ar = '<ndk>/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-ar'
```

两个模块在 include `<aaudio/AAudio.h>` 前都做了：

```c
#include <android/versioning.h>
#undef __INTRODUCED_IN
#define __INTRODUCED_IN(api_level)
#include <aaudio/AAudio.h>
```

这样 AAudio 的声明不受 API level 门控影响，`AAudioStream_write` /
`waitForStateChange` / `getBufferSizeInFrames` 等都能拿到原型。
实际用到的接口全部在 **API 26** 就有，定 28 只会更宽松。

## 4. 本机验证结果（NDK r27c / clang 18 / 真 PA 17.0）

```
meson configure:  Library aaudio found: YES
                  Library ltdl   found: YES
                  sndfile 1.2.2  found: YES
                  Library intl   found: NO      ← 已被补丁 #1 变成可选

ninja:
  Linking target src/modules/module-null-sink.so
  Linking target src/modules/module-aaudio-sink.so
  Linking target src/modules/module-aaudio-mmap-sink.so
  Linking target src/daemon/pulseaudio
  NINJA_EXIT=0
```

产物：

```
module-aaudio-sink.so       77880 B   NEEDED: libpulse.so libpulsecommon-17.0.so libpulsecore-17.0.so libaaudio.so libc.so
module-aaudio-mmap-sink.so  66984 B   NEEDED: 同上（含 libaaudio.so）
module-null-sink.so         62344 B
pulseaudio                  171336 B  ELF aarch64 PIE，interpreter /system/bin/linker64
```

两个 AAudio 模块编译 **零警告**（PA 自身文件有 3 条无害警告：log.c 的
`_show_backtrace` 未使用、shm.c 的 `fn` 未使用，由补丁 #3 引起，可忽略）。

## 5. 复现步骤

```bash
# 1) 依赖（都是静态库，装到 $PREFIX）
cmake -S libsndfile-1.2.2 -B snd-build \
  -DCMAKE_TOOLCHAIN_FILE=$NDK/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-28 \
  -DCMAKE_INSTALL_PREFIX=$PREFIX -DBUILD_SHARED_LIBS=OFF \
  -DBUILD_PROGRAMS=OFF -DBUILD_EXAMPLES=OFF -DBUILD_TESTING=OFF \
  -DENABLE_EXTERNAL_LIBS=OFF -DENABLE_MPEG=OFF
cmake --build snd-build -j$(nproc) && cmake --install snd-build

cd libtool-2.4.7/libltdl
CC="$NDK/.../aarch64-linux-android28-clang --sysroot=$SYS" \
  ./configure --host=aarch64-linux-android --prefix=$PREFIX \
              --disable-shared --enable-static --disable-dependency-tracking
make CC="$NDK/.../aarch64-linux-android28-clang --sysroot=$SYS" CFLAGS="-fPIC -O2"
cp .libs/libltdlc.a $PREFIX/lib/libltdl.a        # 注意 fPIC
cp ltdl.h $PREFIX/include/ && cp -r libltdl $PREFIX/include/

# 2) 打补丁
tar xf pulseaudio-17.0.tar.xz && cd pulseaudio-17.0
git apply -p1 ../0001-aaudio-android-sinks.patch

# 3) 配置（关掉所有非必需依赖）
PKG_CONFIG_LIBDIR=$PREFIX/lib/pkgconfig meson setup pa-build pulseaudio-17.0 \
  --cross-file android-cross.ini -Ddatabase=simple -Ddaemon=true -Dclient=true \
  -Dtests=false -Dman=false -Ddoxygen=false -Dhal-compat=false -Dvalgrind=disabled \
  -Ddbus=disabled -Dglib=disabled -Dx11=disabled -Dalsa=disabled -Dbluez5=disabled \
  -Dgstreamer=disabled -Dgtk=disabled -Djack=disabled -Dlirc=disabled -Dopenssl=disabled \
  -Dsystemd=disabled -Dudev=disabled -Doss-output=disabled -Davahi=disabled \
  -Dwebrtc-aec=disabled -Dfftw=disabled -Dorc=disabled -Dsamplerate=disabled \
  -Dsoxr=disabled -Dspeex=disabled -Dasyncns=disabled

# 4) 构建
ninja -C pa-build
```

装到设备上把 `module-aaudio-sink.so` / `module-aaudio-mmap-sink.so` 放进
`$modlibexecdir`（你那边是 `/data/local/tests/linux/usr/android/lib/pulseaudio/modules`）即可。
