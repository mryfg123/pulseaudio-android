# 版本号改为 `17.0-android`（去掉构建/仓库信息）

补丁：`0003-aaudio-android-version.patch`（在 0001+0002 之上）；`0001-aaudio-android-full.patch` 已同步更新为包含本改动的合并版。

## 改动

**`meson.build` 顶部**

```meson
# 原来：调用 git-version-gen 读 .tarball-version 或跑 git describe，
#       会产出 17.0 / 17.0-3-gad14bdb24 / 17.0-3-gad14bdb24-dirty 这类带提交数、sha、dirty 的串
project('pulseaudio', 'c',
        version : '17.0-android',
        ...)
```

- 删除 `run_command(find_program('git-version-gen'), ...)` 调用；
- 删除 `meson.add_dist_script('scripts/save-tarball-version.sh', ...)`（它只为 `meson dist` 回写 `.tarball-version`，属同一套 git/tarball 版本机制）；
- `version_split = pa_version_str.split('-')[0].split('.')` 保持不变 —— 它把 `17.0-android` 切成 `17.0`，
  所以 `pa_version_major=17`、`pa_version_minor=0`、`pa_version_major_minor=17.0` 不变，
  `libpulsecommon-17.0.so`、`libpulsecore-17.0.so` 这些 SONAME / 依赖名**不受影响**。

**`src/pulse/version.h.in`**

```c
- #define pa_get_headers_version() ("@PA_MAJOR@.@PA_MINOR@.0")
+ #define pa_get_headers_version() (@PACKAGE_VERSION@)
```

`PACKAGE_VERSION` 在 cdata 里已经是带引号的字符串，所以展开为 `("17.0-android")`。
`pa_get_library_version()` 返回的就是这个宏，`pactl/pacmd/pacat --version`、`pa_log_info("This is PulseAudio %s")` 全部统一成 `17.0-android`。
`PA_MAJOR`/`PA_MINOR`/`PA_MICRO`、`PA_API_VERSION`、`PA_PROTOCOL_VERSION` 不动。

## 现在各处的版本串

| 位置 | 值 |
|---|---|
| `meson.project_version()` / summary | `17.0-android` |
| `config.h` `PACKAGE_VERSION` | `"17.0-android"` |
| 生成头 `src/pulse/version.h` 的 `pa_get_headers_version()` | `("17.0-android")` |
| `pulseaudio --version` / 启动日志 | `pulseaudio 17.0-android` |
| `pactl/pacmd/pacat --version`（库版本） | `17.0-android` |
| `libpulse.pc` / `libpulse-simple.pc` 的 `Version:` | `17.0-android` |
| `PA_MODULE_VERSION(...)` 各模块 | `17.0-android`（两个 aaudio 模块本来就写的是这个串，现在与全局一致） |
| 库文件名 | 仍为 `libpulsecommon-17.0.so` / `libpulsecore-17.0.so`（数字版本取 `-` 前部分） |

`git-version-gen`、`.tarball-version` 两个上游文件留在源码树里没删，但已经没有任何地方引用它们。

## 验证

- `meson setup --reconfigure` 通过；`ninja -C pa-build` 全量 **279/279，NINJA_EXIT=0**，44 个模块照常产出；
- `pa-build/config.h`：`#define PACKAGE_VERSION "17.0-android"`；
- `pa-build/src/pulse/version.h`：`#define pa_get_headers_version() ("17.0-android")`；
- `pa-build/meson-info/intro-projectinfo.json`：`"version": "17.0-android"`；
- `pa-build/libpulse.pc`：`Version: 17.0-android`；
- `strings pa-build/src/daemon/pulseaudio`、`module-aaudio-sink.so`、`pactl` 中均为 `17.0-android`；
- 补丁均已在干净源码上 `git apply --check -p1` 通过。