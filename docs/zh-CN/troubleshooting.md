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
| Computer Use 截图成功，三项权限已允许，仍提示授权 | `/bin/bash "$HOME/Downloads/piano-cua-check.sh"` | [10. Computer Use 授权循环](#10-computer-use-授权循环) |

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
   - **优先推荐：新手零编译一键安装（2 步完成）**

     前往正式发布页 [RecognizeMe-piano v0.7.5 Release](https://github.com/mccding/RecognizeMe-piano/releases/tag/v0.7.5) 下载成品包：

     1. **面容 ID 本体（必装，GPL-3.0 开源）**：下载 **`RecognizeMe-piano-v0.7.5-arm64.zip`** → 解压并双击 **`install.command`**（输入一次开机密码）→ 弹窗时在「系统设置 → 隐私与安全性」授予**相机**与**辅助功能**权限 → 打开「系统设置 → 面容 ID」录入人脸即可锁屏刷脸解锁。
     2. **定制灵动岛解锁动画（可选，独立闭源预编译附加包）**：下载 **`PianoIslandFaceID-v0.7.5-arm64e.zip`** → 解压并双击 **`install.command`** → **无需重启、无需修改 ESP**，安装完锁屏立刻生效（不装则自动使用 RecognizeMe 自带内置动画；如需卸载恢复内置动画，双击 **`uninstall.command`**）。

   - **开发者从源码用 Xcode 编译（可选）**

     拉取仓库并同步子模块与 LFS 权重，使用 `RecognizeMe` 与 `RecognizeMeSettings` 两个 scheme 编译、ad-hoc 重签并安装到 `/Applications/RecognizeMe.app` 与 `/Library/PreferencePanes/RecognizeMe.prefPane`：

     ```bash
     git clone --recurse-submodules -b feat/piano-camera-native-ui https://github.com/mccding/RecognizeMe-piano.git
     cd RecognizeMe-piano && git lfs pull && git submodule foreach git lfs pull
     xcodebuild -project RecognizeMe.xcodeproj -scheme RecognizeMe -configuration Release -arch arm64 -derivedDataPath build CODE_SIGN_IDENTITY="-" CODE_SIGN_REQUIRED=NO CODE_SIGNING_ALLOWED=YES ENABLE_HARDENED_RUNTIME=NO ENABLE_ENHANCED_SECURITY=NO AD_HOC_CODE_SIGNING_ALLOWED=YES build
     xcodebuild -project RecognizeMe.xcodeproj -scheme RecognizeMeSettings -configuration Release -arch arm64 -derivedDataPath build CODE_SIGN_IDENTITY="-" CODE_SIGN_REQUIRED=NO CODE_SIGNING_ALLOWED=YES ENABLE_HARDENED_RUNTIME=NO ENABLE_ENHANCED_SECURITY=NO AD_HOC_CODE_SIGNING_ALLOWED=YES build
     ```

     在「系统设置 → 隐私与安全性」授予**相机**与**辅助功能**权限，配置 `~/Library/LaunchAgents/ryo.RecognizeMe.agent.plist`（`--background`），再打开「系统设置 → 面容 ID」录入人脸。

---

## 10. Computer Use 授权循环

### 小米平板 8 Pro 上已经验证的组合

[Issue #73](https://github.com/mccding/Snapdragon8Elite-Hackintosh/issues/73) 报告屏幕录制、
辅助功能和输入监听均已允许，截图成功，Computer Use 仍停在授权流程。
在一台 macOS 27.3 Beta 1（`26C5035r`）的 144 Hz 安装版平板上，第 5 版启动器完成了以下四轮对照。
四轮均使用已安装的 ChatGPT `26.1218.102019` 和同一个独立配置目录。操作者确认账号、模型、
供应商、插件与系统权限保持不变。每轮先完全退出应用和助手，再用新的四位数测试计算器。

| 顺序及入口 | 部署策略 | 观察到的运行服务 | 读数和实际点击 |
| --- | --- | --- | --- |
| 1. `--compat` | `refresh` | 旧版 `26.1204.1002225` | 读数匹配，逐键点击后结果正确 |
| 2. `--launch` | `reuse` | 旧版 `26.1204.1002225` | 完全退出后重启，读数匹配，点击结果正确 |
| 3. `--current` | `bundled` | 原配 `26.1222.1002638` | 读数时卡在授权至少 45 秒，未发起点击 |
| 4. `piano-cua.command` 无参数 | `refresh` | 旧版 `26.1204.1002225` | 切回后恢复读数和点击，结果正确 |

请求、读数和点击阶段共 11 个采样点，均确认同一版本的已安装主程序，以及来自独立部署目录的服务。
其中 9 次为 `pair=compat`，原配对照的 2 次为 `pair=current`。各阶段磁盘上的服务和客户端文件
均通过对应版本的签名检查。11 次均未捕获短时客户端进程，无法确认运行中的客户端版本。
第二轮三个采样点的两份文件标识都与启动前相同。另一次单独的快捷重启也通过了读数和点击。
第四轮由 Bash 调用快捷文件，未测试访达双击。

对照更换了整套签名助手，包括服务、配套客户端和资源。结果支持在上述组合上短时使用旧助手，
无法单独定位某个组件，也不能外推到其他应用或系统构建。旧助手可能缺少安全更新。
先关闭敏感窗口，仅操作计算器。首次使用请参阅[首次验证及恢复](#首次验证及恢复)。

### 快捷重启仍卡授权时

较早的快捷入口曾在读数请求时停在授权，未进行点击。当时未核实运行服务，无法确认故障时的配对。
上述固定版本的主程序在显式指定外部助手来源时，默认会重新部署整套助手。第 5 版将主动重新部署和
快捷复用分开。四轮对照中两种方式均能成功，现有证据无法证明重复部署是此前停滞的原因。

如果仍卡在授权，保持窗口打开，在另一个终端运行以下只读命令。脚本位置按实际存放目录调整。

```bash
/bin/bash "$HOME/Downloads/piano-cua-trial.sh" --status
```

- `live.host`、`live.service`、`live.client` 表示运行中的版本和位置。`trial` 是旧版，`current` 是原配版。
  服务的 `source=deployed` 指独立目录内的部署副本，`default` 指默认目录，`embedded` 指已安装主程序内的助手。
  `trial` 来源在旧版试验目录中，`external` 来源在其他位置。只报告类别。
- `disk.service` 和 `disk.client` 分别校验新版主程序独立目录中两份文件，即使没有捕获进程也会报告。
  两个 `trial` 只能证明旧版文件在该目录中，不能单独证明进程来源或授权结果。
- `pair=inconclusive` 时查看 `pair.reason`。`service-not-observed` 可在请求仍打开时复查。
  `service-multiple`、`service-unverified`、`service-source` 分别表示多实例、未核实运行签名或来源不符。
  `deployment-mismatch`、`client-mismatch` 分别提示部署文件或运行客户端不匹配。
  保留这些字段，停止操作测试。不要强退进程、重置授权或改动部署收据。

保留已验证的旧版副本与原 CC Switch 测试目录。完全退出程序和助手后运行快捷启动。

```bash
/bin/bash "$HOME/Downloads/piano-cua-trial.sh" --launch
```

两种兼容入口都会验证主程序、旧版来源、系统运行许可及下文两个 AX 符号的缺失情况。
`--launch` 在服务和客户端均为已核验的旧版时，会在启动前再次检查部署副本，仅为该进程设置
`CODEX_ELECTRON_SKIP_COMPUTER_USE_CANONICAL_REFRESH=1` 以保留原文件（`deployment=reuse`）。
这个内部开关只用于该固定版本，不要写入全局环境。若现有副本为原配版，主程序仍需重新部署旧助手
（`deployment=refresh`）。`--compat` 总是请求重新部署。`--current` 恢复原配策略（`deployment=bundled`）。
`launch=requested` 只表示系统收到了启动请求。在请求发出和观察到结果时分别用 `--status` 复查。

快捷入口不下载、不解压、不新建配置目录，也不等待回车。只有同内容、文件名为 `piano-cua.command`
的可执行副本在无参数时选择快捷启动。无部署副本时需先完成下文首次验证。
`still-running` 表示需正常退出已有实例。`deployment-changed` 表示复核失败。签名、系统接口或运行许可
有变化时请停止，勿绕过系统检查。

### 与授权循环有关的接口差异

真机检查确认普通辅助功能接口存在，HIServices 缺少 `kAXTrustedCheckOptionTargetBundleIdentifier`
和 `kAXTrustedCheckTargetAllApplications`。对新旧服务进行只读检查，结合各自的 Swift
`SystemPermissionStatus` 枚举元数据可确认以下差异。

| 条件 | 旧版服务 | 新版服务 |
| --- | --- | --- |
| 旧版 AX 检查成功，系统低于 27.3 | `authorized` | `authorized` |
| 系统报告 27.3，目标选项缺失，普通 AX 成功 | `authorized` | 全应用状态为 `limited` |
| 27.3 全应用目标检查通过 | 仅检查普通 AX | `authorized` |

新版 `AccessibilityPermission.status` 在 Swift 版本判断达到 27.3 后进入目标检查。
`AccessibilityTrust.allApplicationStatus` 先尝试按目标检查。如果新版选项缺失，这一步无法成功。
此时普通检查通过得到 `limited`，新服务中核过的三个调用点均要求 `authorized`。
两版枚举的编号也不同，旧版的 3 代表 `authorized`，新版的 3 代表 `limited`、4 才代表 `authorized`。
这能解释普通授权成功仍无法完成设置的现象。没有直接采集故障进程内部的状态，无法断定它是唯一原因。
上游助手可以同时检查系统版本和相关 API 是否存在。接口可用时，保留按目标检查的拒绝与受限结果，
不可把 `limited` 一律当作已授权。

[补充日志](https://github.com/mccding/Snapdragon8Elite-Hackintosh/issues/73#issuecomment-8280891958)
记录到同一次普通辅助功能检查仍获允许。[Codex #67463](https://github.com/openai/codex/issues/67463)
在相同系统构建的 Apple Silicon Mac 上也有类似报告。单次 XPC 断开、Statsig 失败或某段时间日志为空
无法单独确定故障原因。

### 首次验证及恢复

[启动脚本](../../tooling/native/piano-cua-trial.sh) 在兼容模式下仅为本次启动设置
`CODEX_ELECTRON_COMPUTER_USE_APP_PATH`，指定完整的原签名助手。新版主程序将其部署到独立的
`codex/computer-use/Codex Computer Use.app`。两版都声明 `CodexComputerUseIPC-5`。
`--current` 取消来源覆盖，在同一配置中恢复原配助手。兼容来源属于内部实现，只验证了上表的具体构建。
旧版助手可能缺少安全更新，建议短时使用。系统授权、钥匙串、应用组和云端账户仍可能共享。
第三方模型可能收到画面。先关闭敏感窗口，不要重置授权、重签或更换启动镜像。

1. 使用普通账户，完全退出 ChatGPT、Codex 和 Computer Use 助手。把脚本放入平板下载目录。

   ```bash
   /bin/bash "$HOME/Downloads/piano-cua-trial.sh" --prepare
   ```

   如使用 CC Switch，记下原设置后，将「设置 → 应用配置 → Codex」的配置目录指向
   `~/Library/Application Support/Piano CUA Test/current/codex`，保存并启用要测试的供应商。
   `profile.config=present` 仅说明 `config.toml` 非空。官方登录时可以没有该文件。
   不必复制日常密钥、登录文件或会话数据库。

2. 已用脚本安装完整旧版 `26.1204.51411` 时，保留该副本即可。否则将原版
   `ChatGPT-darwin-arm64-26.1204.51411.zip` 放入下载目录，不要改名或自行解压。
   归档 SHA-256 为 `9e41b762c79b4bb5463e5bc7b75cce30099394cb444f41be8c1b98a447802f0e`。
   `--compat` 只使用本地来源，核验后再解压，启动已安装的新版主程序。若出现 `stopped=`，保留提示并停止操作。

   ```bash
   /bin/bash "$HOME/Downloads/piano-cua-trial.sh" --compat
   ```

3. 在系统计算器手动输入一个随机数，要求 Computer Use 只读出画面上的数字。读对后再让它点击清除与
   `7 + 5 =`，亲眼确认点击和结果 `12`。保持应用运行，在启动终端按回车，核对 `pair=compat`。
   `--status` 也可以只读复查。不要提交密钥、完整配置、截图或私人日志。
4. 如需对照，完全退出后保持账号、插件、权限、模型、供应商和配置目录不变，运行以下命令，预期 `pair=current`。
   若两组都正常，应检查日常配置和实际部署路径。若两组都失败，继续检查插件及权限回传。
   `pair=inconclusive` 说明未核实配对。仅回答算式或只读成功无法证明点击有效。

   ```bash
   /bin/bash "$HOME/Downloads/piano-cua-trial.sh" --current
   ```

**恢复日常使用**时，退出测试程序，在 CC Switch 恢复原供应商、模式与配置目录，保存后从「应用程序」打开。
脚本没有改动已安装的应用。独立目录中会保留最近部署的助手和测试数据。如需清理，请先确认没有未保存的内容，
再用访达 `⇧⌘G` 只定位 `~/Library/Application Support/Piano CUA Test`。
完整旧版的 `--trial` 使用单独的 `trial/codex`。缺少本地来源时，只有该模式会下载约 665 MB 的旧版归档。
已经验证兼容组合后无须启动完整旧版。

### 在现有系统只读检查

将 [piano-cua-check.sh](../../tooling/native/piano-cua-check.sh) 复制到平板下载目录。
请用当前版本核对签名。早期探针传给 `codesign -R` 的内联条件缺少 `=` 前缀，
当时得到的 `unverified` 不能说明助手签名损坏。

在 ChatGPT 或 Codex 中复现问题，保持授权窗口打开，随即在平板的 **macOS 终端** 运行以下命令。
无需管理员权限或开发者工具。

```bash
/bin/bash "$HOME/Downloads/piano-cua-check.sh" --live --logs
```

默认只查系统接口和磁盘上的应用。可选的 `--live` 检查当前用户正在运行的两个助手，并报告刷新率、
Metal V2 开关及组件是否存在。这些指标仅用于识别构建环境，不能单独确定启动镜像。
可选的 `--logs` 汇总最近五分钟内两个助手的相关日志行数，最多等待日志查询 12 秒。
脚本不会调用 AX 授权函数、读写 TCC 数据库、截图、启动助手、上传数据或输出原始日志、进程号及用户路径。
若未找到应用或有多份安装，可加 `--app "/Applications/ChatGPT.app"` 或指定内嵌的 Computer Use 应用。

| 输出 | 如何处理 |
| --- | --- |
| `ax.environment=matches-beta1-gap` | 构建和版本匹配，旧接口对照成功，两个新版符号均缺失。 |
| `ax.environment=inconclusive` 或 `other` | 前者代表探针或版本读取不完整，后者代表与假设不符。先核对版本及两个符号的状态。 |
| `codesign.controls=ok` | 系统工具接受了预期的 Apple 签名条件，同时拒绝了必定不匹配的条件。若为 `inconclusive`，不能依靠签名汇总判断。 |
| `service.display`、`client.display` | `identifier` 和 `team` 仅比较磁盘签名元数据，`adhoc` 表示是否为临时签名。元数据本身不证明签名有效。 |
| `service.signature=match` 和 `client.signature=match` | 两份文件的基本校验 `basic`、严格校验 `strict`、Apple 签名链及指定身份校验 `requirement` 和元数据均匹配。 |
| `unverified` | 关注具体失败项及括号内退出状态。`arguments(2)` 表示参数问题，`requirement-mismatch(3)` 表示签名有效但条件未满足，`timeout(142)` 表示超时。其他错误分类来自工具的提示，仅供排查。不要自行重签。 |
| `service.live=ok source=same-file` | 动态签名校验成功，检查时运行路径指向同一份文件。`other-file` 提示另一份副本，`unknown` 表示无法比较。使用启动器的 `--status` 核对运行组合。 |
| `service.build_id` 与 `service.live` 后的 `build_id` | 分别对应应用包和实际进程。`target` 是 `26.1222.1002638`，`trial` 是 `26.1204.1002225`，`other` 为其他版本，`unknown` 代表无法核实。签名校验不通过时不认定版本。 |
| `live=not-observed`、`multiple` 或 `unavailable` | 未捕获到唯一实例或查询失败。短时运行的客户端可能已经退出。 |
| `service.ax_option_names=both` | 服务程序含两个新版符号名。即使签名检查未通过也会限量只读扫描。这一项不能证明签名可信或运行时进入了该分支。 |
| `logs.5m` | 只统计匹配的日志行。`pending` 和 `not_granted` 包含相应权限提示或错误码。零次仅代表当前时间窗未匹配。 |
| `kern.piano_cua_compat=unknown` | 当前内核没有开关或读不到。无需写入开关，可使用上方助手对照。 |

### 提交前如何复测

在 Linux 上，从待提交的代码运行以下检查。把同一份源码中的两个脚本复制到平板下载目录，
两端分别用 `sha256sum` 和 `shasum -a 256` 比较文件。为测试第 4 轮，另存一份内容相同的启动脚本，
命名为 `piano-cua.command`，用 `/bin/bash "$HOME/Downloads/piano-cua.command"` 启动。

```bash
CC=clang python3 -m unittest discover -s tools/tests -p 'test_piano_cua*.py' -v
python3 tools/repro-check.py --public
sha256sum tooling/native/piano-cua-{trial,check}.sh
```

每轮开始前完全退出主程序及助手，保持系统权限、独立目录、账号、供应商和模型不变。每轮在计算器
手动输入一个未使用过的四位正整数，不在请求中透露。先核实助手只读出了正确数字，再请它实际点击清除、加法和
等号，观察结果。不要让助手使用终端、执行脚本或操作其他应用。每次发出请求和得到结果时，
用 `--status` 核对运行服务及部署文件。若读数请求持续卡在授权至少 45 秒，记录为读数阶段卡授权、
点击未执行。不要把网络错误或没有回复记为授权卡住，也不要代填计算器显示的数字。

| 顺序 | 入口 | 应观察到的配对 | 应观察到的行为 |
| --- | --- | --- | --- |
| 1 | `--compat` | `compat` | 读数和点击均正常 |
| 2 | `--launch` | `compat` | 完全退出，确认 `deployment=reuse` 并重测读数、点击 |
| 3 | `--current` | `current` | 检查是否再次卡在授权。若已能读数，继续测点击并如实记录 |
| 4 | 无参数运行 `piano-cua.command` | `compat` | 切换回来后恢复读数和点击 |

已部署旧助手时可先单独测第 2 轮。单轮成功只验证快捷入口。完整对照需要重新确认四轮。
若无法复现原配助手的故障，不能直接归因于版本差异。进程未确认、请求未发出、网络异常和只返回
算式答案都不算通过。短时客户端未捕获时要单独标明，运行中的主程序和服务以及部署目录里的两个
签名文件仍需核实。只公开构建号、入口、配对和人工观察，不上传配置、密钥、原始日志或画面。

---

没有解决？先按上表收集日志，再到
[GitHub Issues](https://github.com/mccding/Snapdragon8Elite-Hackintosh/issues)
提交反馈（用模板，注明内存等级、系统版本与镜像 SHA-256）。
