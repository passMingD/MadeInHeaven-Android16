# MadeInHeaven — 安卓 16 / 内核 6.12.81 适配 + 控制 App

上游项目：[bszapp/MadeInHeaven](https://github.com/bszapp/MadeInHeaven)（GPL-2.0）
本仓库是针对 **荣耀 Magic8（BKQ-AN00，Android 16，内核 6.12.81-android16-6-g890797cbdad4-abogki586174351-4k）** 的移植，并附带一个 **控制 App**（浮窗 + 调速面板）。

## 特点

- 内核模块纯内存加载（`ksud insmod`），**不改 boot / 不刷分区**，重启即消失
- 控制 App 通过 KernelSU root 调用模块，**完全不需要动 SELinux 策略**
- APK 由 GitHub Actions 云端构建，本机无需 SDK/NDK

## 下载

到 [Releases](https://github.com/passMingD/MadeInHeaven-Android16/releases) 下载 `MadeInHeaven-Control.apk`（或 Actions 的 artifact）。

## 使用

1. 安装 `MadeInHeaven-Control.apk`（需要 KernelSU root）
2. 打开 App → 点「加载模块」
3. 输入倍速（如 `2`）点「应用」；或点预设按钮 `0.25x / 0.5x / 1x / 2x / 4x / 10x`
4. 「恢复 1x」清除倍速；「卸载模块」移除模块（也可重启自动消失）
5. 「悬浮窗」：授权「显示在其他应用上层」后，屏幕左上角出现小悬浮窗，随时 `−/+` 调速

命令行方式（等同 App 做的事）：

```sh
su -c /data/adb/ksud insmod /data/local/tmp/madeinheaven.ko ui_helper=
su -c /data/local/tmp/mihctl rate 2 1
su -c /data/local/tmp/mihctl status
su -c /data/local/tmp/mihctl restore
su -c /data/local/tmp/mihctl rmmod  # 实际用 toybox rmmod madeinheaven
```

## 已验证（真机，rate=2/1，物理时间由硬件计数器量身体）

| 项目 | 物理时间 |
|---|---|
| nanosleep 2s | 1.000s |
| timerfd 相对 / 绝对 2s | 1.000s / 1.000s |
| futex 相对 / 绝对 2s | 1.000s / 1.000s |
| CLOCK_MONOTONIC 推进 | 物理 2s → 虚拟 4.000s |

模块状态：`native_handoff_ready=1`、`vdso_gate_active=1`、`compat_missed=0`、
`timerfd_layout_valid=1`、77 个导入符号 CRC 与内核导出表全部匹配。

## 目录结构

- `app/` — Android 控制 App 源码（Java，无 AndroidX 依赖）
- `app/src/main/assets/madeinheaven.ko` — 已适配好的内核模块（6.12.81）
- `app/src/main/assets/mihctl` — 命令行控制器（ARM64 静态 ELF）
- `kernel/` — 模块源码（含相对上游的 6.12 适配修改：vDSO gate、timerfd 新挂法、
  futex_wait、epoll timespec64、HWC 进程名、native handoff 6.12 布局）
- `.github/workflows/build.yml` — 云端构建 APK（aapt2 + javac + d8 + apksigner）

## 已知限制

- 原项目自带的「浮窗 UI / 音频注入」依赖 KernelSU 的 `ksud sepolicy apply`，在当前
  KernelSU 3.3.2 + Android 16 上报 `policydb_read: -12`，因此本仓库改用「控制 App」
  方案（不依赖新增 SELinux 类型）。
- 音频变速（Sonic）与屏幕刷新率补偿在模块里有实现，但需要原版 UI/loader 的进程
  attach 流程（依赖 SELinux 策略）；控制 App 当前只负责时钟倍速控制、模块加载/卸载。

## 许可

GPL-2.0。上游来源与第三方说明见 `THIRD-PARTY.md`。
