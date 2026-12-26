# 故障排查

小米平板 8 Pro 上 macOS 27 的常见卡点，来自实机调试中真实
遇到的坑。先用下表定位，再按对应章节处理。

## 快速分诊

| 现象 | 首查命令 | 对应章节 |
| --- | --- | --- |
| 卡苹果进度条，`WindowServer` 每 30 秒崩溃，日志有 `PianoA830: ... FW bad` | `grep -i 'FW bad' <boot-log>` | [1. GPU 固件校验失败](#1-开机卡苹果进度条--pianoa830-s051-gpu-固件校验失败-fw-bad-0xe00002ca) |
| 持久模式更新镜像后卡进度条，`PianoA830` 已激活但报 `Metal device initially absent.` | `ioreg -rn PianoA830`；`codesign -dvvv /Library/GPUBundles/NativeAdrenoMetalV2.bundle` | [2. 盘上旧 bundle 与新 trustcache 不匹配](#2-持久模式-data-persist2-更新镜像后卡进度条--盘上旧-nativeadrenometalv2bundle-与新-trustcache-cdhash-不匹配) |
| KC 链接报 `kc_reloc.Unresolvable _gIOPlatformRootUnmountActionKey` | `grep -n AppleSEPManager ARMPlatformStandIn.json` | [3. KC 链接报 _gIOPlatformRootUnmountActionKey](#3-kc-链接报-kc_relocunresolvable-_gioplatformrootunmountactionkey) |
| KC 链接报 `_native_ufs_store_write_tracked` / `_native_ufs_store_write_cached` 未解析 | `head -20 configs/k27-native-kexts.txt` | [4. KC 链接报 _native_ufs_store_write_tracked--_native_ufs_store_write_cached-未解析](#4-kc-链接报-_native_ufs_store_write_tracked--_native_ufs_store_write_cached-未解析) |
| 不同内存或分区命名导致 `check_store_size` 拒打镜像 / 内存容量异常 | `grep -n DARWIN_WINDOW_MAX tooling/adt/check-ram-window.py` | [5. 内存或分区命名导致 check_store_size-拒打镜像](#5-不同内存或分区命名导致-check_store_size-拒打镜像--内存容量异常) |
| 平板 macOS 终端执行 `python3` / `clang` / `swift` 卡死 | `which python3 clang swift`；`ls -l /usr/bin/python3` | [6. 调试终端 python3clangswift-卡死或无响应](#6-平板-macos-调试终端执行-python3clangswift-卡死或无响应) |
| seed 被弄脏 / 构建不可复现 | `sha256sum out/inputs/scratch-data.img` | [7. 宿主机环境混用导致脏-seed-构建不可复现](#7-宿主机环境混用导致脏-seed--构建不可复现) |
| USB 调试串口与网络快速诊断 | `uptime`；`ifconfig`（在 `PIANODBG3` 上） | [8. USB-调试串口与网络快速诊断](#8-usb-调试串口与网络快速诊断速查-pianodbg1--pianodbg3--pianodbg5--ssh) |
| 升级后缺摄像头/AirDrop/NPU、4 引导菜单不显示磁吸键盘/开机图、物理按键无效或可选面容 ID 复刻 | `ioreg -r -c PianoInput`；检查 `/boot/efi/EFI/UniXNU/unixnu.toml` | [9. v0.7.5 高频复刻与升级防坑速查](#9-v075-高频复刻与升级防坑速查) |

---

## 1. 开机卡苹果进度条 — `PianoA830` S0.51 GPU 固件校验失败 (`FW bad` / `0xe00002ca`)

**症状**

内核、Wi-Fi、USB 串口均正常启动，屏幕停在苹果进度条。
`WindowServer` 每 30 秒崩溃一次，崩溃报告在
`__WSSystemCanCompositeWithMetal_block_invoke`，报错
`No suitable Metal devices present after 30 seconds.`；
启动日志出现：

```text
PianoA830: row0 GPU S0.51 INPUTS FAIL E00002CA ... row1 ... FW bad
```

**根因**

上游 `piano-gpu-firmware.json` 钉的是 HyperOS OS3.0.303 的
固件哈希（例如 `gen80000_sqe.fw` 111,476 字节），而
OS4.0.5 随附的固件 blob 已更新（例如 111,892 字节）。
`stage-piano-gpu-firmware.py` 在哈希校验失败之前就写好了
`gen/PianoGpuFirmwarePins.h`；如果后续构建跳过 staging，
`PianoA830Board.o` 就会用 OS3.0.303 的 SHA-256 钉校验
OS4.0.5 的 blob，固件校验必然失败。

**排查命令**

```bash
sha256sum out/native-kexts/PianoA830/firmware/* \
          gen/PianoA830Firmware.c gen/PianoGpuFirmwarePins.h
```

**解决方法**

核对 4 个固件 blob（`GMU`、`SQE`、`AQE`、`ZAP`）在
`drivers/PianoA830/firmware/`、`gen/PianoA830Firmware.c`
与 `gen/PianoGpuFirmwarePins.h` 三处字节大小与 SHA-256
完全一致，然后重新构建 `PianoA830` 并重连 KC。正确做法
是让 `tooling/metal/stage-piano-gpu-firmware.py --auto-pins`
从你自己提取的固件 blob 自动生成匹配的 `Pins.h` +
`Firmware.c`（OS3.0.303 与 OS4.0.5 都支持），并通过
`tools/check-kc-gates.py` 的固件钉门禁。提取出的专有
固件 blob 永远不要提交到仓库。

## 2. 持久模式 (`data-persist=2`) 更新镜像后卡进度条 — 盘上旧 `NativeAdrenoMetalV2.bundle` 与新 `trustcache` CDHash 不匹配

**症状**

`PianoA830` 在 `ioreg` 中显示 `registered, matched, active`，
但 `WindowServer` 日志报 `Metal device initially absent.`，
每 30 秒中止一次。

**根因**

`data-persist=2` 挂载持久 Data 卷，不会用
`scratch-data.img` 里的内容覆盖
`/Library/GPUBundles/NativeAdrenoMetalV2.bundle`。如果新
镜像的 `trustcache` 只包含新 bundle 的 CDHash，AMFI 就会
拒绝加载磁盘上较旧的 bundle。

**排查命令**

```bash
ioreg -rn PianoA830
codesign -dvvv /Library/GPUBundles/NativeAdrenoMetalV2.bundle
```

**解决方法**

通过 `PIANODBG3` root shell 或 SSH：先备份
`/Library/GPUBundles/NativeAdrenoMetalV2.bundle`，部署与
新 `trustcache` 匹配的 `NativeAdrenoMetalV2` 二进制、
`Info.plist` 与 `Contents/Resources/NativeAdrenoMetalV2.publish`，
验证 `codesign -dvvv` 的 CDHash 与新 `trustcache` 一致，
然后：

```bash
launchctl kickstart -kp system/com.apple.WindowServer
```

注意：`WindowServer` 反复崩溃后 launchd 会指数退避
（`minimum runtime`），重启可能需要等待。

## 3. KC 链接报 `kc_reloc.Unresolvable _gIOPlatformRootUnmountActionKey`

**症状**

KC 链接时报 `kc_reloc.Unresolvable _gIOPlatformRootUnmountActionKey`。

**根因**

`ARMPlatformStandIn.json` 缺少 `stands_in_for` 中的
`com.apple.driver.AppleSEPManager`，或 `objects.json` 中
缺少对应的 stand-in 对象。

**排查命令**

```bash
grep -n AppleSEPManager ARMPlatformStandIn.json
grep -n AppleSEPManager objects.json
```

**解决方法**

恢复 `AppleSEPManager` 到 `stands_in_for`，核对全部
stand-in 对象条目齐全，然后重新链接。重连前先跑
`tools/check-kc-gates.py`，它会把 keep-set 闭包缺失
直接挡在链接之前。

## 4. KC 链接报 `_native_ufs_store_write_tracked` / `_native_ufs_store_write_cached` 未解析

**症状**

KC 链接时报 `_native_ufs_store_write_tracked` /
`_native_ufs_store_write_cached` 未解析。

**根因**

kext 描述符按字母序 glob 传入，而不是
`configs/k27-native-kexts.txt` 的顺序（`NativeUfs` 必须
先于 `NativeRamBlock`），或 `NativeRamBlock.o` /
`NativeUfs.o` 符号不匹配。

**排查命令**

```bash
head -20 configs/k27-native-kexts.txt
nm NativeRamBlock.o | grep native_ufs_store_write
nm NativeUfs.o | grep native_ufs_store_write
```

**解决方法**

严格按 `configs/k27-native-kexts.txt` 顺序传入 kext
描述符；确保 `NativeRamBlock` 与 `NativeUfs` 的符号 ABI
匹配；没有必需的平台工具包时不要运行
`build-native-ufs.sh`。

## 5. 不同内存 (12/16/24 GB) 或不同分区命名导致 `check_store_size` 拒打镜像 / 内存容量异常

**症状**

换一台 12 / 16 GB 设备或不同分区命名时，`check_store_size`
拒绝打包镜像，或内存容量与预期不符。

**根因**

写死的 `DARWIN_WINDOW_MAX` 或写死的分区名
（如 `linux_root`）在 24 GB / 1 TB 设备或非默认
`macos` 分区标签上失效。

**排查命令**

```bash
grep -n DARWIN_WINDOW_MAX tooling/adt/check-ram-window.py
```

**解决方法**

按 [安装教程](install.md) 的内存窗口表适配
（12 GB → 9 GiB、16 GB → 13 GiB、24 GB → 21 GiB）；
`data-store-lba` 按实际 GPT `macos` 分区的结束 LBA
动态计算，不要写死本机数值；永不触碰预留的操作系统
分区（如 `windows`）。

## 6. 平板 macOS 调试终端执行 `python3`/`clang`/`swift` 卡死或无响应

**症状**

在平板 macOS 的调试终端里执行 `python3`、`clang` 或
`swift` 卡死或无响应。

**根因**

`/usr/bin/python3` 等是 Xcode CLT 的存根 shim，未安装
Command Line Tools 时会挂起或弹出安装提示。

**排查命令**

```bash
which python3 clang swift
ls -l /usr/bin/python3
```

**解决方法**

优先使用内置工具：`/usr/bin/perl`、`sh`、`ioreg`、
`dmesg`、`codesign`。所有 `log show` 都套一层超时：

```bash
perl -e 'alarm 12; exec @ARGV' log show --last 10m
```

`PIANODBG3` 的 USB 串口写入要分小块发送（每块
≤ 24–32 字节，间隔 15–25 ms），避免 CDC FIFO 丢包。

## 7. 宿主机环境混用导致脏 seed / 构建不可复现

**症状**

seed 被弄脏，同一输入在不同机器上构建结果不一致。

**根因**

在宿主 macOS 上混用旧版 macOS staging 脚本或手动挂载修改镜像，而不是统一在纯 Linux 构建环境（`make-k273-data-seed-linux.sh` + `stage.py`）中构建。

**排查命令**

```bash
sha256sum out/inputs/scratch-data.img
```

**解决方法**

所有编译、签名、trustcache 生成与 RAM 镜像打包都在
Linux aarch64 构建环境（容器就绪后在容器内）完成；
宿主机只拉取最终产物并校验 SHA-256。

## 8. USB 调试串口与网络快速诊断速查 (`PIANODBG1` / `PIANODBG3` / `PIANODBG5` & SSH)

**症状**

不知道该用哪个调试通道，或保存的 SSH 地址超时。

**根因 / 说明**

| 通道 | 用途 |
| --- | --- |
| `PIANODBG1` | 控制台日志 |
| `PIANODBG3` | root shell（可执行命令、查 `ifconfig`） |
| `PIANODBG5` | HID / 输入调试 |

DHCP 会改变 IP：保存的 SSH 地址超时时，先在
`PIANODBG3` 上执行 `ifconfig` 查当前地址。

**安全诊断清单（5 行）**

```bash
uptime
ioreg -rn PianoA830
codesign -dvvv /Library/GPUBundles/NativeAdrenoMetalV2.bundle
ls -lt ~/Library/Logs/DiagnosticReports/WindowServer-*.ips | head -3
perl -e 'alarm 12; exec @ARGV' log show --last 10m
```

## 9. `v0.7.5` 高频复刻与升级防坑速查

按社区复刻与升级中最容易遗漏的 6 个环节整理，完整背景见根目录 [README.md](../../README.md)。

1. **跨版本升级必跑 `apply-update.sh`（漏跑会导致用户态不匹配或卡进度条）**
   - 仅替换内核或引导不会同步用户态组件（1080p30 摄像头扩展、AirDrop 蓝牙补丁、NPU 守护进程、新版 Metal V2 及旧组件清理）。
   - 先在当前可进入的 macOS 中执行：

     ```bash
     tar -xf userland-update.tar
     sudo sh apply-update.sh
     ```

   - 再重启并切换至新镜像或更新 ESP 引导载荷。

2. **AirDrop / 隔空投送未生效**
   - 构建时必须传入有效的个人三码（`--serial` / `--mlb` / `--rom`，`ROM` 需与真实网卡身份对齐；仓库不自带三码）。
   - 完整跑完 `build-all-linux.sh` 的 `parity` 步（提取并重签 `bluetoothd` + 写入 TrustCache），再在 macOS 中执行 `sudo sh apply-update.sh` 并重启。

3. **Hexagon NPU（实况文本 / 拷贝对象）未编入或不可用**
   - `build-all-linux.sh` 仅在编译机同时具备支持 `--target=hexagon` 的 `clang` **且**提供本机 `dsp` 分区提取结果（`extract_dsp_ext4.py` / `PIANO_DSP_IMG` / `PIANO_DSP_DIR`）时才编入 `piano-npud` 与 Hexagon DSP 运行时；缺少 Hexagon `clang` 时脚本会自动跳过而不报错。

4. **脱机 4 系统多引导（Silk 60 FPS）、磁吸键盘与开机图**
   - `build-all-linux.sh` 默认产出临时 RAM 镜像；如需开机直出 4 项菜单（`macOS / HyperOS / Linux / Fastboot`）：
     1. 用 `tooling/switch/pack-selector.py` 将本机原厂 Android `boot.img` + `firmware/selector` + 新版 `PIANO.fd` 合并为双启动 `boot.img` 并刷入当前活动 `boot` 槽位；
     2. 在 Linux 下挂载 FAT32 ESP（如 `/boot/efi`），运行 `tooling/linux/deploy-esp-multiboot.py` 写入 `EFI/UniXNU/`（自动探测 `adopted` 内存模式、`--data-store-lba`、`--linux-kernel` / `--linux-dtb`，自动带入磁吸键盘固件 `/lib/firmware/nanosic/piano/MCU_Upgrade.bin`；可用 `--logo-bmp` 自定义开机图并自动写入 `logo = true`）。
   - 若升级了内核或 ADT，`deploy-esp-multiboot.py` 会在 `kernel.macho.gpuaddon` 与 ADT `/chosen/memory-map/GpuAddon` 之间做双向强校验，避免残留文件导致启动异常。

5. **平板物理按键（电源键 / 音量+ / 音量-）无响应**
   - `v0.7.5` 的 `configs/profiles/piano-120hz-v2.toml` 已默认包含 `piano-input=1`；重新运行 `deploy-esp-multiboot.py` 会自动将其保留在 `unixnu.toml` 的 `macos` `args` 行中（split-ADT 下总长 `< 1008 B`）。
   - 老版本升级用户可在 Linux 下挂载 ESP，确认 `/boot/efi/EFI/UniXNU/unixnu.toml` 的 `macos` `args` 含 `piano-input=1` 且整行 `< 1024 B`；重启进 macOS 后运行 `ioreg -r -c PianoInput` 验证。

6. **可选面容 ID（独立 GPL-3.0 仓 `RecognizeMe-piano`）**
   - 在平板 macOS 上拉取仓库并同步子模块与 LFS 模型：

     ```bash
     git clone --recurse-submodules -b feat/piano-camera-native-ui https://github.com/mccding/RecognizeMe-piano.git
     cd RecognizeMe-piano
     git lfs pull && git submodule foreach git lfs pull
     ```

   - 使用实测可用的两个 scheme（`RecognizeMe` 与 `RecognizeMeSettings`）编译：

     ```bash
     xcodebuild -project RecognizeMe.xcodeproj -scheme RecognizeMe -configuration Release -arch arm64 -derivedDataPath build CODE_SIGN_IDENTITY="-" CODE_SIGNING_REQUIRED=NO CODE_SIGNING_ALLOWED=YES ENABLE_HARDENED_RUNTIME=NO ENABLE_ENHANCED_SECURITY=NO AD_HOC_CODE_SIGNING_ALLOWED=YES build
     xcodebuild -project RecognizeMe.xcodeproj -scheme RecognizeMeSettings -configuration Release -arch arm64 -derivedDataPath build CODE_SIGN_IDENTITY="-" CODE_SIGNING_REQUIRED=NO CODE_SIGNING_ALLOWED=YES ENABLE_HARDENED_RUNTIME=NO ENABLE_ENHANCED_SECURITY=NO AD_HOC_CODE_SIGNING_ALLOWED=YES build
     ```

   - 重签并安装到 `/Applications/RecognizeMe.app` 与 `/Library/PreferencePanes/RecognizeMe.prefPane`，在「系统设置 → 隐私与安全性」授予**相机**与**辅助功能**权限，配置 `~/Library/LaunchAgents/ryo.RecognizeMe.agent.plist`（`--background`），然后在「系统设置 → 面容 ID」录入人脸（内置锁屏灵动岛动画开箱即用）。

---

没有解决？先按上表收集日志，再到
[GitHub Issues](https://github.com/mccding/Snapdragon8Elite-Hackintosh/issues)
提交反馈（用模板，注明内存等级、系统版本与镜像 SHA-256）。
