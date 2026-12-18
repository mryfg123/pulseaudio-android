# PulseAudio 17.0 Android 精简：删掉用不上的模块与选项（API 28）

> 应用顺序：已有 `0001-aaudio-android-sinks.patch` 的树 → 打 `0002-aaudio-android-trim-modules.patch`；
> 全新 17.0 tarball → 直接打 `0001-aaudio-android-full.patch`（= 0001 + 0002 合并，一次到位）。
> 两者都可 `git apply -p1`，已分别在干净源码上 `--check` 通过并完成整树构建。

---

## 1. 改了什么（一句话）

把 Android 上用不到、且依赖桌面 Linux 子系统的那批**模块连根拔掉**：
选项、pkg-config 探测、条件分支、模块条目、`default.pa.in` / `system.pa.in` 里的引用一并删除。
**x11 和 dbus 按要求保留原样**（选项和条件块都没动，配 `-Dx11=disabled -Ddbus=disabled` 时自动跳过）。

## 2. 整套移除的 systemd 相关

| 位置 | 删掉的东西 |
|---|---|
| `meson_options.txt` | `systemd`、`elogind`、`systemduserunitdir` |
| `meson.build` | `libsystemd_dep`（libsystemd 探测 + `HAVE_SYSTEMD_DAEMON/LOGIN/JOURNAL`）、`systemd_dep`（systemd pkg-config + userunitdir 推导）、`libelogind_dep`、summary 中 3 行相关输出 |
| `src/modules/meson.build` | `module-systemd-login` 整个 `if libsystemd_dep.found() or libelogind_dep.found()` 块 |
| `src/daemon/meson.build` | 可执行文件依赖里的 `libsystemd_dep`；`if systemd_dep.found()` 整块（pulseaudio.service / pulseaudio-x11.service / pulseaudio.socket 的 configure_file + install） |
| `src/meson.build`、`src/pulsecore/meson.build` | 依赖列表里的 `libsystemd_dep` |
| `src/daemon/default.pa.in` | `module-systemd-login` 的 `.ifexists` 块 |

源码里的 `#ifdef HAVE_SYSTEMD_*` 分支原样保留（宏不再定义 → 自动编掉），没有改任何 `.c`。

## 3. 连带移除的其他桌面/Linux 专有模块

| 子系统 | 删掉的模块 | 删掉的选项 | 删掉的源码块 |
|---|---|---|---|
| ALSA | `module-alsa-card/sink/source` | `alsa`、`alsadatadir` | `subdir('alsa')`、`HAVE_ALSA/HAVE_ALSA_UCM`、`PA_ALSA_DATA_DIR` |
| OSS | `module-oss`、`module-detect`（无驱动可探测） | `oss-output`、`padsplibdir`、`pulsedsp-location` | `subdir('oss')`、`HAVE_OSS_OUTPUT/HAVE_OSS_WRAPPER`、padsp (`libpulsedsp`) 构建块 |
| udev/HAL | `module-udev-detect`、`module-hal-detect`、`module-devd-detect`(FreeBSD) | `udev`、`udevrulesdir`、`hal-compat` | `udev_dep`、`HAVE_UDEV`、`HAVE_HAL_COMPAT` |
| BlueZ | `module-bluetooth-discover/policy`、`module-bluez5-device/discover` | `bluez5`、`bluez5-gstreamer`、`bluez5-native-headset`、`bluez5-ofono-headset` | `subdir('bluetooth')`、`bluez_dep/sbc_dep`、`HAVE_BLUEZ*`、`HAVE_SBC`、`HAVE_GSTLDAC/GSTAPTX` |
| Avahi | `module-zeroconf-discover/publish` | `avahi` | `avahi_dep`、`libavahi_wrap` 库构建、`HAVE_AVAHI` |
| JACK | `module-jack-sink/source`、`module-jackdbus-detect` | `jack` | `jack_dep`、`HAVE_JACK` |
| LIRC | `module-lirc` | `lirc` | `lirc_dep`、`HAVE_LIRC` |
| OpenSSL / RAOP | `module-raop-sink`、`module-raop-discover` | `openssl` | `subdir('raop')`、`openssl_dep`、`HAVE_OPENSSL` |
| GStreamer | （仅被 rtp/bluez 使用） | `gstreamer` | `gst_dep/gstapp_dep/gstrtp_dep`、`have_gstreamer`、`bluez5_gst*` |
| GSettings | `module-gsettings` | `gsettings` | `subdir('gsettings')`、`gio_dep`、`HAVE_GSETTINGS` |
| FFTW | `module-equalizer-sink`、`module-virtual-surround-sink` | `fftw` | `fftw_dep`、`HAVE_FFTW`、`qpaeq` 安装块 |
| 重采样 / AEC | `module-echo-cancel` | `orc`、`samplerate`、`soxr`、`speex`、`webrtc-aec`、`adrian-aec` | `have_orcc`、`orc_dep`、`samplerate_dep`、`soxr_dep`、`speex_dep`、`webrtc_dep`、echo-cancel 整节、`resampler/*.c` 条件编译；**新增 `cdata.set('DISABLE_ORC', 1)`**（`cpu-orc.c` 靠这个宏关掉 ORC 路径，否则 `pa_volume_func_init_orc` 未定义） |
| RTP | `module-rtp-recv`、`module-rtp-send`、`librtp` | — | `subdir('rtp')` 与 RTP 模块条目 |
| 其它 | `module-mmkbd-evdev`、`module-ladspa-sink`、`module-augment-properties`、`module-position-event-sounds`、`module-tunnel-sink(-new)`、`module-tunnel-source(-new)` | `tcpwrap`、`valgrind` | `linux/input.h` 分支、`tcpwrap_dep`、`HAVE_VALGRIND_MEMCHECK_H`、`HAVE_LIBWRAP` |

共删掉 **30 个 meson 选项**、**35 个模块条目**（12 个是之前会编的，23 个本来就被 `-D` 关掉没编，这次连条目一起清掉）。

> 源码文件（`src/modules/alsa/`、`bluetooth/`、`echo-cancel/` 等）本身没删，只是不再进入构建。

## 4. 清理配置模板

`src/daemon/default.pa.in`、`src/daemon/system.pa.in` 里对已删模块的引用同步删掉：
`module-augment-properties`、`module-alsa-*` 注释行、`module-oss*`、`module-udev-detect/module-detect/module-devd-detect` 探测链、
`module-jackdbus-detect`、`module-bluetooth-*`、`module-zeroconf-publish`、`module-gsettings`、`module-systemd-login`、
`module-position-event-sounds`、`module-esound-protocol-unix`。
这样 meson 不会再报 `HAVE_ALSA/HAVE_AVAHI/HAVE_BLUEZ/HAVE_GSETTINGS/HAVE_OSS_OUTPUT/HAVE_UDEV ... not present` 的 configure 警告，
生成的 `default.pa` 也不会去 load 不存在的模块。

## 5. 保留的模块（构建产物 44 个 .so）

```
module-aaudio-sink          module-aaudio-mmap-sink      module-null-sink        module-null-source
module-always-sink          module-always-source         module-allow-passthrough
module-device-restore       module-stream-restore        module-card-restore     module-default-device-restore
module-volume-restore       module-device-manager        module-intended-roles   module-suspend-on-idle
module-switch-on-connect    module-switch-on-port-available
module-role-cork            module-role-ducking          module-rescue-streams
module-remap-sink           module-remap-source          module-virtual-sink     module-virtual-source
module-combine              module-combine-sink          module-loopback         module-match
module-filter-apply         module-filter-heuristics     module-sine             module-sine-source
module-pipe-sink            module-pipe-source
module-native-protocol-unix/-tcp/-fd   module-cli-protocol-unix/-tcp   module-cli
module-simple-protocol-unix/-tcp       module-http-protocol-unix/-tcp
```

保留的选项：`daemon client doxygen gcov man tests system_user system_group access_group database
legacy-database-entry-format stream-restore-clear-old-devices running-from-build-tree atomic-arm-*
modlibexecdir bashcompletiondir zshcompletiondir asyncns consolekit dbus glib gtk ipv6 x11 enable-smoother-2`。

## 6. 配置命令现在可以很短

```
PKG_CONFIG_LIBDIR=<prefix>/lib/pkgconfig \
meson setup build pulseaudio-17.0 --cross-file android-cross.ini \
  -Ddatabase=simple -Dtests=false -Dman=false -Ddoxygen=false
```

不需要再传一长串 `-Dalsa=disabled -Dbluez5=disabled -Dsystemd=disabled ...`。
`dbus` / `x11` 仍是 `auto`，交叉环境里找不到 pkg-config 就自动关闭（也可继续显式 `-Ddbus=disabled -Dx11=disabled -Dglib=disabled -Dgtk=disabled -Dasyncns=disabled`）。
配置期仅剩 4 条无害提示：SIMD 模块不稳定警告、`daemon.conf.in` 的 `HAVE_DBUS`（dbus 关掉时本来就有）、`PulseAudioConfig.cmake.in` 的 `HAVE_GLIB20`（glib 关掉时本来就有），以及那条“建议启用 D-Bus”的 warning。

## 7. 验证结果

**A. 工作树增量（pa-build）**：`ninja` 全量 286 个目标 → `NINJA_EXIT=0`。
**B. 干净源码打合并补丁（/tmp/clean）**：

```
tar xf pulseaudio-17.0.tar.xz && git apply -p1 0001-aaudio-android-full.patch
meson setup build ... --cross-file android-cross.ini -Ddatabase=simple -Dtests=false -Dman=false -Ddoxygen=false
ninja -C build
[340/340] Linking target src/utils/pacmd          EXIT=0
```

产物：
- `src/modules/*.so` 共 **44 个**，其中 `module-aaudio-sink.so`（77,952 B）、`module-aaudio-mmap-sink.so`（67,056 B）在此前基础上**零改动、零警告**，NEEDED 仍为 `libpulse.so libpulsecommon-17.0.so libpulsecore-17.0.so libaaudio.so libc.so`；
- `src/daemon/pulseaudio`（170,416 B，aarch64 PIE）、`default.pa`（2890 B）、`system.pa`、`daemon.conf` 均正常生成；
- `build.ninja` 中已无任何 `systemd` 字样（grep 计数 0）。

改动文件（0002 增量补丁）：`meson.build`、`meson_options.txt`、`src/meson.build`、`src/daemon/meson.build`、
`src/daemon/default.pa.in`、`src/daemon/system.pa.in`、`src/modules/meson.build`、`src/pulsecore/meson.build`、`src/utils/meson.build`。