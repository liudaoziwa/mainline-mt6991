# RMX6688 (realme GT7 / Dimensity 9400+ / MT6991) mainline bring-up

> 2026-12-15 更新，Linux 7.3.5。`linux-7.3` 和 `panvk-kbase` 已加入可选的 V4L2 硬解模块，实测范围见下文。
> **基带未READY回归已修复**（7.3 rebase 的 kthread nullfs 路径解析问题，6/6 冷启动 READY，见“基带未READY回归修复”）。保留 #126 MT6379 手电筒、#124 RTC、#122 双麦克风、#120 蓝牙验收基线。
> **s2idle基本功能已完成**：完全熄屏、音量下唤醒、桌面/触摸及Wi-Fi恢复。
> 长期稳定性、整机功耗、电源键唤醒与deep仍待完成；ADSP/功放错误见下方“s2idle修复与验证”。

## 功能现状

### 已实现 / 正常工作 ✅

| 子系统 | 说明 |
|---|---|
| CPU 频率 | `cpufreq-hw`(performance-domain):A720 339–2400 / X4 622–3300 / X925 798–3730 MHz |
| UFS 存储 | 挂载 Ubuntu rootfs 正常启动 |
| 视频硬解（可选） | [VCP / VDEC](drivers/misc/mediatek/vcp_probe/) 提供 stateful V4L2 M2M。`panvk-kbase` 真机验证 H.264 / HEVC 8 位至 1080p30，输出 NV12。 |
| DRM + 面板 | EXDMA3+BLENDER+OUTPROC 新架构;1280×2800;**60/90/120/144Hz**;DSC 1.2;DPMS off/on;`mediatekdrmfb` fbdev 控制台 |
| 显示颜色 | 强制 OVL 只 advertise 8-bit(历史原因:24.04 mutter 会选 10-bit XR30;当前 **26.10** 继续沿用 8-bit,颜色正常) |
| 屏幕亮度 | AE031 面板 DCS `0x51`(非 PWM),自带 `backlight` 设备;保守上限 `0x800`/默认 `0x600`(厂商正常上限 `0xe0e`/硬件 `0xffe`),GNOME 滑块可调 |
| GPU | panthor / Immortalis-G925:probe、渲染、devfreq/DVFS(338–1612MHz);修了空闲 runtime-PM 循环崩溃；2026-11-27 修复 MT6991 GPU/stack 双域 OPP 提交与反馈 |
| 音频 / 扬声器 | ✅ **扬声器已出声**:TFA9873×2(i2c6 0x34/0x35)+ AFE `I2SOUT4`。根因是 MT6991 i2c 的 `SLAVE_ADDR1=0x94`(mainline 误写 0x04,导致所有 i2c6 器件 NAK);已补 9873 支持、DPCM `DL1` FE→`I2SOUT4` BE、BE startup 自动打开 `AFE_CONN026/027` 的 `DL1` 连接;`pw-play` 440Hz 实机正常。**ADSP-INFRA关域-110和TFA校准数据未集齐日志尚待修复**，出声不等于校准/电源状态正确。**MT6681内置双麦克风已通**；耳机/听筒/外接麦克风仍未完成(见下) |
| 内置麦克风 / MT6681 | ✅ **双声道录音已通（2026-11-29 #122）**：MT6685 BBCK5先选软件模式再使能，修复录音全零；ALSA 16/44.1/48k和PipeWire声学验证通过。桌面profile安装见 [`tools/rmx6688-audio/`](tools/rmx6688-audio/)，重刷rootfs需重装。用户已于2026-11-29实测确认录音、播放正常；噪声/失真/增益量化及三麦仍待专项验收。 |
| 触摸屏 | Synaptics S3910 (TCM v1, SPI6):单点/多点、量程 12799×27999→1280×2800、边缘校准;固件不自动刷写。AVDD(MT6373 VTP 3.1V)已交给内核:`mt6991-pmic-early` 在 subsys_initcall 用 DT 序列(bare SWINF)拉起,早于 SPI6/syna-tcm 首次 probe,init 不再上电、不再 unbind/rebind |
| USB-C (host/OTG) | 端口 **host-only**(MTU3 host + mtk-xhci):OTG 转接器下 U 盘/键鼠枚举正常。**MT6379 TCPC 自动 CC 角色切换**(500ms 轮询,PD 窗口须单字节读):待机 DRP toggling;外设(CC=Rd)插入自动开 OTG 5V boost,拔掉自动关并 re-arm;充电器(CC=Rp)插入自动关 boost,5V 充电不受影响。U 盘/充电器交替插拔任意顺序实测可靠(b60,5 个循环零报错)。调试用串口/RNDIS gadget 已退休,eUSB2 repeater phy 链保留 |
| WiFi | MT6653 (connv3, PCIe HIF):扫描/认证/关联/WPA2 四次握手/联网全部正常;conninfra+connadp+connfem+gen4m+PCIe 全量内建。**日志降噪**:`.is_en_sw_emi_read=FALSE` 关掉那条永不回 MSI 的 CB-DMA debug 读(`halMbuRead` 1698→0、EMI MPU 告警 18→0),`kalIsNoMmioReadReason` 不再成立 ⇒ debug dump 自动回退 MMIO,信息不丢 |
| 蓝牙 (MT6653) | 主线 BlueZ/btmtkuart、serdev raw H4、UARTHUB bypass、UART APDMA；配对/A2DP接收播放已通。#120原机地址、XO、OEM FEM与功率/RSSI校准生效，用户复测确认功能正常，本轮收尾；#119较远位置接收播放正常。长时间量化、Wi-Fi吞吐并发及s2idle联合回归另行验收。 |
| Connectivity 电源栈 | connv3/conninfra、connfem(FEM)、NVRAM 加载、自动上电 |
| RTC / 硬件时钟 | ✅ **MT6685基础计时已通（2026-11-29 #124）**：SPMI SID9 / RTC @0x580，标准`/dev/rtc0`；UTC读写、走时、重启HCTOSYS及挂起后读数通过。RTC alarm/wakeup未做，关机后人工开机保时与长期漂移待测。检查工具：`tools/rtc-mt6685-check.py`。 |
| 电池电量计 | TI bq27541 @ i2c0 0x55;`/sys/class/power_supply/` 暴露容量/电压/电流/温度,GNOME 显示电量。只读。**i2c0 必须 100kHz**(400kHz 会超时读不到) |
| 充电 (5V 标准) | MT6379(SPMI USID 0x0e):内核驱动(SPMI 控制器 + `mt6379_charger`)把 `AICR`/`ICHG` 提到 3A 并每 500 ms 轮询重设(抗拔插)。实测 `Charging` ~2.6A;**厂商快充(VOOC)未做** |
| PMIC 栈 | mt6363/mt6373/mt6368/mt6369 四颗全部 `pmic_mng_register_device ok`;connv3 PMIC(mt6373)注册成功;MT6379 eUSB2 repeater probe+power on。主线无 MTK PMIC MFD ⇒ 触摸 VTP 已由内核 `mt6991-pmic-early`(DT 序列 + bare SWINF,subsys_initcall)接管;MT6363 三轨 `md-rails` 已由同一个 pmic-early 的 DT 子节点接管(b42 验证 `already in the target state`,init 副本已删);MT6373 PIO1/2/VAUD18 + GPIO 复位(codec-en GPIO9)由 pmic-early 早期序列接管,init 副本已删(2026-10-17) |
| 按键 (电源/音量) | 电源=MT6363 PWRKEY、音量上=MT6363 HOMEKEY(`mt6363-spmi-keys` 轮询 `TOPSTATUS`,因 MT6991 SPMI 无 IRQ domain);音量下=`gpio-keys` GPIO11。实机可用 |
| SCP (RV33 tinysys) | 以模块形式跑:`scp.ko` / `ccci_fsm_scp.ko`(AP 侧 CCISM)/ `connscp.ko` / `clk-mt6991-drv.ko` / `sensorhub_probe.ko`。`SCP READY` + `freq=190`(DVFS 工作)、ULPOSC cali 通过、AP↔SCP IPI/CCISM 双向通;`scp_ap_ready` sysfs + init `wait_scp_ready()` 保证 modem 在 SCP 完全就绪后再启动 |
| 基带 / Modem (M80) | ✅ **未READY回归已修复（2026-12-07）**：7.3 rebase 的 VFS 改动让内核线程以 nullfs 解析绝对路径（`chroot_fs_refs()` 跳过 `PF_KTHREAD`、PID1 不再 `CLONE_FS`），CCCI FS 服务所在的 CCIF rxq kworker 打开 `X:\DEV_INFO`/`Z:`/`S:`/`T:` 全部 -ENOENT，回退零数据导致 HRID 校验失败并断言 `SST_secure.c:409`。改用 `scoped_with_init_fs()` 解析（`port_char.c`、`port_rpc.c`，提交 `158dc389e`）后 6/6 次冷启动 `md_state 3→4`（~5.8–6.0s），AT tty、FS/RPC、ModemManager 控制面沿用历史结论；**数据面仍待**（见下）。 |
| 热管理 (LVTS) | 31 传感器(25 有效);LVTS 硬件热复位保护,不做软件降频 |
| 传感器 (SCP sensorhub) | 复用 stock SCP 固件,由它驱动 **bmi2xy 加速度+陀螺 / akm09919 磁力计 / tcs3720 距离+ALS**;AP 侧 `sensorhub_probe.ko` 做 IPI/ready 握手、6 个共享内存环(数据/super/列表/调试/cmd)与按 IIO buffer 开关 FW 传感器类型(accel 1 / gyro 4 / mag 2 / prox 8 / cct 95)。用户态 5 个 IIO 设备:`bmi2xy`(s16 mg,9806 µm/s²,mount matrix 修正 ⇒ GNOME 自动旋转)、`bmi2xy_gyro`(s32 µrad/s,10 ms)、`akm09919_mag`(s32 nT ⇒ µT)、`tcs3720_ps`(FW 已阈值化,nearlevel=1)、`tcs3720_light`(lux 取自 cct 多通道 **super 环** value[10],~1 Hz ⇒ 自动亮度);cct 值布局 v[0]=色温K、v[3..6]=RGBC、v[10]=lux |
| 系统 suspend/resume (s2idle) | **基本功能完成（#116）**：devices/platform异步分级通过，真实挂起完全熄屏、音量下IRQ25唤醒、桌面/触摸及Wi-Fi正常恢复，无本轮panic/服务watchdog重启；仅s2idle/freeze，完整低功耗与长期稳定性待验。 |
| 桌面系统 | Ubuntu 26.10 + GNOME/mutter 稳定运行 |
| 桌面软件 | Firefox 160.0 snap 可安装/运行;内核 `SQUASHFS_LZO/LZ4` + `FUSE_FS` + `BLK_DEV_LOOP_MIN_COUNT=32` |
| 手电筒 / MT6379 | #126：FLED1/FLED3（输出0、2）同时启用；`/sys/class/leds/white:torch`，16档、合计50–200mA。多档开关、持续点亮及用户手动s2idle后再次点亮通过，用户确认实际出光。故障轮询保护；带灯挂起/关机熄灯未专项验收，高电流相机闪光未实现。工具：`tools/mt6379-torch.py`。 |
| 日志通道 | pstore/ramoops 可保存 panic 前日志;CCCI 日志分三档,`echo 1 > /sys/kernel/ccci/mdsys/debug` 可临时放开 `[ccci_rx]` 等降噪项 |

### 未完成 / 阻塞 ❌

| 子系统 | 状态 / 卡点 |
|---|---|

| WiFi 热点 (SoftAP) | 开放 AP + NAT 可用(`GT7-Open`);**WPA2 4-way 仍失败**;为避免影响正常启动已 `systemctl disable hotspot`。详见 `doc/CONNECTIVITY_PORT_NOTES.md` §13.7 |
| 数据面(上网) | READY 回归已修复（2026-12-07，见下节），以下为独立的 modem 侧问题：ModemManager 控制面(握手/注册/APN profile/`mobile_data`)已通,modem 也已注册在 5G NR(`+C5GREG: 0,1`;`AT+CGDCONT?` 裸 `OK` = AP 从未配过 APN);但 `DATA_ACT` 被 modem 本地拒(`D2CPM_INVAL_ARG/NOT_PERM/NW_UNKNOWN`),`AT+CGACT=1,0` 报同一个 cause ⇒ 门槛在 modem 侧状态、与 MIPC payload 无关。缺 RIL 等价物给 ccmni 配地址 |
| s2idle后续验收 | 基本关屏/音量下恢复已完成；#116长驻留/重复稳定性、正常READY基带条件、整机功耗、电源键唤醒仍待验；deep未做。 |
| 快充 VOOC/SuperVOOC | 需电荷泵 `mt6379_2p`(i2c3 0x53)+专有协议+OPPO 框架;当前仅 5V 标准充电 |
| GPS | **内核侧 100% 打通**(`gps_drv_dl_v062` + DTS `gps@40c00000` + connv2 上电 WDT 修复;chipid/MCU/GDL 链路全通);卡在厂商 userspace(`mnld` 依赖 Android binder)。详见 `doc/GPS_PORT_NOTES.md` |
| 冷启动无 LK 显示 | 依赖 bootloader 显示的中间级(PHY/mutex/blender)尚未由主线完整接管 |
| 10-bit / HDR scanout | **2026-10-18 实测可行、暂不采用**:XR30 编码 `0x20102` 能正确显示;残余朦胧来自下游 8bpp 量化,桌面收益≈0,默认保持 8-bit。详见 `doc/DISPLAY_COLOR_NOTES.md` |
| 卫星通信 | **本机不支持**(FDT 有 `oplus,701_satellite` 节点但硬件未实配) |
| MT6373/MT6363 PMIC 驱动 | 卡在主线 PMIF 的 EXT_REG_LONG(16-bit 长地址)超时 ⇒ 完整 regulator 驱动未启用;触摸 AVDD 由内核 `mt6991-pmic-early`(DT 序列,bare SWINF)接管,其它上电仍走 raw SPMI/寄存器 |
| 相机 / 闪光灯 / ToF | FDT 有 cam0/1/2/4/6、EEPROM、AF(`ak7377m`)/OIS、`tof8801`、`flashlight_core`;相机/ToF及高电流闪光未移植；MT6379手电筒常亮已通（见已实现表） |
| 屏下指纹 | **⏸ 暂停(TEE 依赖)**;`oplus,fp_spi`(SPI3:CLK106/CS107/MOSI108/MISO109,IRQ114,RESET115,DVDD=MT6373 VFP 3.0V);**2026-11-13 内核 transport 已上机通**:SPI3+pinctrl+`fingerprint@0`+VFP pmic-early+`reg_fp_dvdd`+UFF **REE SPI** 驱动(`drivers/misc/mediatek/fingerprint/`,`/dev/fingerprint_dev`,不走 TEE);`/dev/fingerprint_dev` 创建,power/reset/raw SPI/IRQ 全通,**userspace 未做**;stock HAL 实测走 TEE(`/dev/mobicore-user`),REE SPI 驱动无法直接配;最新 Image md5 `6f89706c…` |
| 振动马达 | `awinic,aw8697_haptic` @ i2c5 0x5a(chip id 0x9270 = AW86927);**2026-11-13 已上机**:`aw86927-haptics` 注册,FF 播放时 `GLBRD5 0x00→0x07→0x00`、`DONEI` 置位;仅 EINT 28 未计数(不影响播放) |
| NFC | `tms,nfc`(THN31)@ i2c13 0x28;未移植 |
| 红外发射 | **2026-11-28 #103 出光已验证**：PWM0 / GPIO174 + MT6373 VMCH 3.0V，主线 `pwm-mediatek` / `pwm-ir-tx`，原生 `/dev/lirc0`；支持载波、占空比与 raw pulse/space，用户摄像头确认周期性出光；家电遥控码、距离和外部时序精度待测 |
| 耳机 / 听筒 / 外接麦克风 | MT6681(`scp-i2c1` 0x6b)的这些功能仍未完成；内置双麦克风已打通，耳机检测/通话音频仍不可用 |
| 语音通话 / VoLTE | 依赖 modem 语音 + MT6681 通话音频 + IMS/RIL;未做 |
| 双卡 / DSDS(SIM2) | FDT 有 `oplus,sim_detect`;目前只在单卡上验证过,SIM2/双卡未验证 |
| USB-C DP Alt Mode / 外接显示 | FDT 有 `usb-dp-selector`/`dptx`/`edp-tx`;当前 USB-C 只做 host 数据,未移植 DP/eDP,外接屏未验证 |
| USB device / gadget 模式 | 当前 `USB_MTU3_HOST=y` + mtk-xhci,只能做 host;要 adb/MTP/RNDIS 需重新启用 gadget(早期 CDC-ACM 见 `doc/archive/usb-gadget-progress-summary.md`) |
| RTC 闹钟 / 定时唤醒 | #124基础计时已通；PMIC中断链、`wakealarm`、定时开机尚未实现。彻底关机后人工开机保时、长期漂移仍待验证。 |

## VCP / VDEC 硬件视频解码（2026-12-15）

`VCP_PROBE=1 ./build.sh` 额外生成手动加载的模块，默认关闭。使用与运行内核匹配的同一批模块，特别是带 DMA-BUF 同步修复的 `videobuf2-vmalloc.ko`。RMX6688 使用 LK 预载的 VCP 固件。以下为已验证环境下首次加载的顺序，在模块目录执行。

```bash
(
    set -e
    sudo insmod ./mt6991_vcp_probe.ko stage=3 hw_mb=64
    echo 4 | sudo tee /sys/module/mt6991_vcp_probe/parameters/advance
    for mod in mc videodev v4l2-dv-timings videobuf2-common videobuf2-memops videobuf2-vmalloc videobuf2-v4l2 v4l2-mem2mem; do
        test -d "/sys/module/${mod//-/_}" || sudo insmod "./$mod.ko"
    done
    sudo insmod ./mt6991_vdec_test.ko
)
```

`mt6991_vcp_probe` 注册 MM SMMU 页表后保留到重启。1080p 使用 64 MiB 池。`mt6991_vdec_test` 注册 `/dev/video32`（以内核日志为准），单实例接收 Annex B 码流，每个访问单元最多 130,944 字节。硬件输出 MM21，CPU 解平铺为 NV12，行距对齐到 4 字节。解码期间拒绝挂起，停流后的完整硬件挂起恢复待测。

在 `panvk-kbase` 的 `7.3.5 #17` 上手动加载模块后，FFmpeg 和 GStreamer 的可见像素哈希与软解一致，`v4l2-compliance` 通过 55/55。Chromium 156 用原生 V4L2 播放 H.264，1080p 样本 36 帧零丢帧并收到 LAST。Firefox 需私有 FFmpeg 适配。`linux-7.3` 已同步解码器、DMA-BUF 同步、NV12 行距和排空轮询四项改动，仅核对源码，未单独编译或上机验证。

## 基带未READY回归修复（2026-12-07，7.3 rebase 的 VFS 改动）

**症状**：7.3.3 起 MD 在 `md_state 2→3` 后 0.3–3.4s 内 `early exception detected`，
`3→5` 后进入 STOP/START 循环，最终断言 `mcu/service/sst/src/SST_secure.c:409`，
mini_dump 里是 `nvram_file_overwrite_check fail @165`。对照：7.2.15（`d20116c51`）
6/7 次 READY；7.3.3（`bb2218719`）= `d20116c51` + “rebase onto 7.3.3”
（单一大 squash，无上游历史可 bisect），两次启动均确定性失败。

**取证**：在 7.3.3 上打开 `CCCI_LOG_ALL_UART`，并在 `port_char.c` 的
`X:\DEV_INFO` 读路径打印实际字节。结果是 16B 读取“成功”（`n=16`）但内容全 0，
而设备 `/mnt/vendor/protect_f|s/md/DEV_INFO` 实为
`b2 f0 b0 40 36 08 6c 4e e2 2c 14 b9 ad de 12 b5`。再打印 `fs_vfs_open()`
的候选路径：`/mnt/vendor/protect_f|s/md/DEV_INFO` 与 `/newroot/...` 全部
`-ENOENT`，随后走 `fs_zero_data` 回退。

**根因**：7.3 的 VFS 重构中 PID 1 不再以 `CLONE_FS` 创建，`chroot_fs_refs()`
显式跳过 `PF_KTHREAD`，内核线程的绝对路径解析落在 nullfs（空根）上；只有显式
使用 `scoped_with_init_fs()` 才回到 PID 1 的 root。CCCI 的 FS 服务跑在 CCIF
rxq kworker（日志里的 `kworker/u33`）中，于是 `X:`/`Z:`/`S:`/`T:` 的 live 文件
全部打不开，FS 层回退零数据，MD 非首次启动的 HRID/DEV_INFO 校验失败。
7.2.15 之所以正常，是当时 `user_mode_thread(kernel_init, NULL, CLONE_FS)`，
kthread 与 PID 1 共享 fs_struct。

**修复**：两处 `filp_open()` 使用内核为此提供的 `scoped_with_init_fs()`
（临时切到 `userspace_init_fs`，即 PID 1 当前 root：switch_root 前是 initramfs，
之后是真实 rootfs）：

| 文件 | 位置 |
|---|---|
| `drivers/misc/mediatek/eccci/port/port_char.c` | `fs_vfs_open()` 的 `filp_open(vpath, ...)` |
| `drivers/misc/mediatek/eccci/port/port_rpc.c` | `ccci_nvram_load()` 的 `/dev/disk/by-partlabel/nvram`（AMMS 缓存，同样在 kworker） |

提交：`158dc389e eccci: resolve live FS paths via PID 1's fs in kernel threads`。

**验证**：7.3.5 正式树 6/6 次冷启动 `md_state change from 3 to 4`
（5.83–6.01s），`early exception` / `SST_secure` / `overwrite_check fail` /
`3→5` 计数均为 0；每次重启后 Wi-Fi（MT6653）自动关联 `armbian`、DHCP 拿回
`10.42.0.13`、SSH 与传输正常。取证日志：`/a/modem-work/kernel (9).log`
（-ENOENT 现场）、`kernel (10).log`（修复后 READY）；镜像：
`boot-bb2218719-fix1.img`（7.3.3 调试版）、`bt/new-boot.img.fix1`
（7.3.5 正式版，boot sha256 `346423dc…`，Image `3a9a0068…`）。

**遗留**：数据面（`DATA_ACT`/APN/ccmni 配址）与本次回归无关，按原验收推进；
s2idle 与基带联合验收须在 READY 正常、无 SIGSTOP 隔离条件下重做。

## MT6379手电筒（2026-11-30，#126）

驱动复用MT6379充电父设备的regmap，按`led-sources=<0 2>`原子启用两路；
原厂正常点亮`FLED_EN=0x35`，单独启用会触发短路故障。默认关闭，
亮度1–16对应两路合计50–200mA（每档10mA）；开启时每250ms轮询故障，
故障/读取失败关闭，关闭失败保留重试。挂起、关机和驱动释放路径实现熄灯。

```sh
sudo python3 tools/mt6379-torch.py pulse --level 6 --seconds 10
python3 tools/mt6379-torch.py status
sudo python3 tools/mt6379-torch.py off
```

x99完整build.sh构建#126通过，boot_a刷写并全分区回读一致。1/6/16档各5秒、
最低档10秒及多轮关闭通过；用户手动s2idle后6档10秒通过，用户确认两次实际出光，
内核无手电筒故障日志，测试结束已关闭。此次s2idle日志进入/退出约0.98秒，
不代表长驻留验收；带灯挂起自动熄灯、关机熄灯、长期与温升尚待专项验证。
相机高电流闪光、V4L2同步与桌面快捷开关未实现。

## 蓝牙原机校准（2026-11-29，#120验收收尾）

MT6653 的初始化依据本机 Android HCI 读写采集及 OEM 设备树核对：固件下载前
发送 CONNXO，type3 补丁段完成后发送 connfem SKU，功能开启后设置原机地址并
发送功率、信道补偿与 RSSI 参数。命令逐项检查应答；不重放 Android 的整套用户态脚本。
RMX6688 hw-0 按 OEM SKU 修正天线/SPDT 配置，而非沿用 MTK 示例值。

设备专有记录独立放在 `initramfs/firmware/mediatek/mt6653/`：`BT_Addr`、
`CONNXO`、`BT_TX_POWER_LIMIT`，随独立 initramfs 仓库提交，构建以0600嵌入。
其中 BT_Addr 包含本机蓝牙地址；其他设备应以自身提取的数据替换。
记录缺失时驱动告警并保留对应固件默认值；已提供但格式不符或命令失败时初始化报错。
不会读写或改写手机 NVRAM 分区。可从自己设备的只读提取副本生成：

```sh
python3 tools/bt-mt6653-prepare.py /path/to/APCFG/APRDEB initramfs/firmware \
  --bt-fw-config initramfs/firmware/BT_FW.cfg
```

验证：#119已完成初始化及一次power off/on，用户确认重新配对后较远位置可接收播放。
#120从已提交的内核`4792cc82b`、嵌套initramfs `9c524a3`同步到x99，完整build.sh
构建，最终cpio核验通过，boot_a全分区回读一致。Wi-Fi/SSH、两次蓝牙初始化正常，
用户重新测试确认功能正常，**本轮蓝牙移植及原机校准收尾**。
长时间量化、Wi-Fi吞吐并发、多profile及本版s2idle联合回归尚未专项验收；
启动PCIe AER/SDES残余另行处理，不据本次功能验收宣称这些问题已解决。

#118曾因同步未结束便启动构建，打包init缺少已有的固件保留逻辑，switch_root后
BT/TFA/Wi-Fi请求固件返回-2。#119严格先完成同步再构建，并核验最终cpio中init
包含固件保留逻辑及三个设备记录，Wi-Fi恢复；不能将#118故障归为RF参数错误。

验收镜像 `/a/boot-bt-git-120.img` SHA256：
`7fbc5371a673fd650debfb5e4596a980a9df3d5acb3736334fd43cf11141d943`。
原机校准实现提交：`683c38f37`、`c96203126`；固件记录提交：嵌套仓库`9c524a3`。
本地取证目录 `/a/mainline/log/bt-nvram-android-20261129/` 不随源码发布。

## s2idle修复与验证（2026-11-29）

本轮补齐设备挂起/恢复、传感器通知、系统计时及显示关屏流程，保留既有
MT6991显示接管路径和已验证的音量下唤醒源。

| 路径 | 修复及原因 |
|---|---|
| Wi-Fi wiphy / PCIe HIF | 对已注册wiphy使用device link和device_move建立父子关系及其子树的DPM顺序；失败/销毁时解除。避免直接改parent后异步PM等待顺序错误，并修正创建失败返回值。PCIe配置诊断改为限速日志，避免重复dump_stack淹没有效记录。 |
| GPU电源域 | MT8196/MT6991共享MFG配置暂设GENPD_FLAG_ALWAYS_ON；power-control依赖mailbox IRQ，noirq阶段无法可靠完成应答。此为保持供电的保护措施，不代表GPU低功耗已完成。 |
| SCP所有的I²C通道 | 挂起保留prepared clocks，resume_noirq只恢复adapter标记，不重置/访问SCP控制的寄存器，避免异步恢复SError；其他I²C通道保持原流程。 |
| SCP sensorhub | 初始化workqueue可冻结；控制命令按sequence/type/command和CRC核对ACK。挂起前停用已启用的LUX_AOD(type78)/PROXIMITY(type8)，再MASK通知；恢复UNMASK、TIMESYNC、ENABLE。失败尝试回滚并拒绝挂起，避免无确认地带着通知源进入睡眠。 |
| MT6991 cpuidle | 启用CPU_IDLE并注册仅执行WFI的enter_s2idle状态，让框架执行tick_freeze/timekeeping_suspend及恢复。此前无cpuidle回调时用户态已冻结而MONOTONIC仍前进，唤醒后多个systemd服务watchdog立即超时。本轮没有禁用服务watchdog。 |
| DRM显示 | 恢复drm_master的drm_mode_config_helper_suspend/resume，保存状态、暂停fbdev、关闭输出并恢复；移除早期no-op，解决系统已挂起而屏幕仍亮、留日志。不是仅隐藏日志或把亮度设零。 |
| 诊断/配置 | DPM恢复watchdog覆盖等待上级设备的阶段，默认不启用，诊断时手动启用；保留pstore末尾日志。配置保留SVE、关闭本机不支持的SME。 |

### 实机验证边界

- x99完整build.sh构建#116；64MiB镜像写入boot_a并全分区回读hash一致，boot_b未改。
- #116 devices/platform async=1均完整5秒通过；正常systemctl/logind真实挂起timekeeping冻结合计约56.855秒，由音量下IRQ25唤醒。用户确认完全熄屏，恢复桌面/触摸正常；DRM恢复1280×2800@120，Wi-Fi/SSH正常，无本轮Oops/SError/panic。
- journald/resolved/udevd/timesyncd/snapd五项服务保持active、NRestarts=0。#115曾验证timekeeping冻结1589.950秒，证明长驻留不再使服务watchdog误超时；该结果不能替代#116长驻留/重复稳定性测试。
- #116受控测试暂时SIGSTOP ccci_mdinit隔离异常基带唤醒，结束已SIGCONT恢复。普通基带运行条件下曾有成功挂起，也曾IRQ288提前醒；正常READY和通信条件尚未联合验收。
- 当前仅s2idle/freeze；电源键为PMIC轮询，尚不能唤醒。deep、整机待机电流/耗电、完整GPU/ADSP掉电及长期稳定性未完成。

验证镜像：`/a/boot-suspend-display.img`（#116），SHA256
`3aaaaa05b8d77785b2e85d9c17c70cd8635b2d66ceee7c6faff3b1ca65dd618f`。
回退镜像：`/a/boot-suspend-cpuidle.img`（#115），SHA256
`0c3db9d0335ba5515c79e92bb4dd53ba27cdd256dc585f4ca313dfaedf6f296a`。
这些是本次实机产物的指纹；重新构建后应重新计算，不能照用。

### 基带、ADSP和功放待办及回归要求

**基带**：未READY/STOP-START回归已于2026-12-07定位并修复（7.3 rebase 后内核线程
以 nullfs 解析绝对路径，CCCI FS 的 kworker 打不开 `X:`/`Z:`/`S:`/`T:` live 文件；
详见上节，提交 `158dc389e`）。7.3.5 正式树冷启动 READY 已 6/6 复现通过（~5.8–6.0s）。
**数据面（DATA_ACT/APN、ccmni 配址）仍未解**，与本次回归无关，按原验收推进。
s2idle 与基带联合验收须在 `ccci_mdinit` 正常运行、无 SIGSTOP 隔离条件下重做
（devices/platform 异步、>5 分钟驻留、重复挂起、实际唤醒源）；通信策略允许的唤醒
须与异常周期唤醒区分，不能永久屏蔽共享 SCP IRQ 或 kill 进程来冒充修复。

**ADSP-INFRA**：已见`set_bus_protection val=0xfab80023`（也有`0xfab81823`）、
`mask=0x400000, (val & mask)=0x0`，随后`Failed to power off domain adsp-infra(-110 0)`。
待查bus protection确认、运行时访问、时钟及关域顺序；日志不能证明域已掉电。
实现入口是`drivers/soc/mediatek/mtk-scpsys-mt6991-spm.c`和同目录`mtk-scpsys.c`。

**TFA9873功放**：已见`tfa98xx_adsp_send_calib_values(): load calibration data from device failed.`。
`sound/soc/codecs/tfa98xx/src/tfa98xx.c`的TFA_NON_DSP_SOLUTION路径按MTPEX/RE25计数，
未集齐设备数据时打印；待逐功放核对读取、计数和时序。部分host DSP发送代码被注释，
不能据此直接认定ADSP传输失败。两类错误在#115挂起前和恢复后均出现，首次引入
版本及两者因果未定；用户报告功能可用不等于校准精度或功耗达标。

后续修复至少复测devices/platform异步、桌面关屏/音量下恢复、超过5分钟驻留和重复
挂起；核对显示/触摸/Wi-Fi/传感器与声音、MONOTONIC暂停和服务NRestarts无新增。
音频PM改动还需冷启动播放、停止后的runtime idle和恢复后双声道/音量测试。
保留本轮SCP-I²C保护、sensorhub握手、cpuidle timekeeping及DRM状态恢复约束。

工作区取证目录（不随内核仓库发布）：
`/a/mainline/log/suspend-20261129-display-pm/runtime/116-{devices,platform,real}.tar.gz`，
`/a/mainline/log/suspend-20261129-cpuidle-watchdog/runtime/115-clocks*`。
项目专题文档为工作区资料，不在此内核仓库：挂起文档§8.30、音频文档§22、
CCCI FS交接文档顶部回归记录，以及SCP/显示/项目总览均已同步关联问题。

## 布局

| 路径 | 内容 |
|---|---|
| `arch/arm64/boot/dts/mediatek/mt6991*.dts*` | 板级/SoC DTS + 保留内存(提交进内核树) |
| `arch/arm64/kernel/embedded-dtb.S` 等 | CONFIG_ARM64_EMBEDDED_DTB:把 DTB 用 .incbin 链进 Image |
| `initramfs/` | **独立嵌套 git 仓库**:initramfs 源码(init.c 调试 init / init-rootfs.c rootfs 切换 init)以及 `firmware/`(触摸 + mali CSF + MT6653 WiFi/BT 固件/NVRAM + conninfra/connfem cfg + tfa98xx.cnt + md1drdi.bin)——固件与 init 源码必须在嵌套仓库里,否则本仓库构建的镜像会缺固件/缺 init。`init` 与 `cpio_list` 是生成物,已被 .gitignore |
| `out/` | kbuild O=out 全部产物(.config/Image/System.map/dtb,已 gitignore) |
| `build.sh` | 一次构建(6 步,见下;`O=out`,构建 loadable modules + 静态 init 后链进 Image) |
| `../bt/`(工作区根) | `magiskboot` + 原厂 `boot.img`;成品 `boot-new.img` 生成在工作区根(`/root/mainline/boot-new.img`),用两条 magiskboot 命令打包 |
| `rmx6688.fragment` | defconfig 之上合并的 Kconfig 增量 |
| `gen_resmem.py` / `verify_dtb.py` / `fdt` | resmem dtsi 的生成/核对工具 + 原厂 FDT |
| 仓库根 `*.ko` | 模块构建的缓存位置(build.sh 从树内 find 后 cp 过来再嵌进 initramfs);`.ko` 不入库 |

## 一次构建

```sh
# 默认 INIT_SRC=init-rootfs.c（切 Ubuntu rootfs）；INIT_SRC=init.c 为 bring-up 测试 init
./build.sh
# 内核工具链默认 clang/LLVM/lld(kbuild LLVM=1);TOOLCHAIN=gcc ./build.sh
# 整体切回 gcc/binutils,LLVM=-<N> 可钉某个 clang 版本(如 LLVM=-18)。
#    glibc:用仓内 minic(initramfs/minic/,手写最小 libc)。与 build.sh [1/6] 等价:
clang -static -O2 -Wall -Wextra -ffreestanding -fno-builtin -fno-stack-protector \
  -fno-pie -nostdinc -nostdlib -Wl,-no-pie -Wl,--build-id=none \
  -I initramfs/minic/include -o initramfs/init \
  initramfs/minic/crt0.S initramfs/minic/syscalls.c initramfs/minic/string.c \
  initramfs/minic/stdio.c initramfs/minic/alloc.c initramfs/minic/dirent.c \
  initramfs/minic/misc.c initramfs/init-rootfs.c
strip initramfs/init
#    (TOOLCHAIN=gcc 时命令行照改用 gcc;调试 init 换成 init.c,它仍链接 glibc)
```

整套构建(`./build.sh`)同样可在 x86_64 主机上直接运行:默认 clang/LLVM
工具链(clang≥17 + lld)即可交叉编译,无需交叉 binutils。注意复制源码时
必须带上 `initramfs/`(嵌套仓库,含固件与 init 源码),`out/` 是产物不要带。

## 注意事项

| 项目 | 说明 |
|---|---|
| 获取KVM | 擦除gz分区以获得KVM，刷回安卓也要一并刷回gz分区，获取KVM有一定风险，在mtk新v6设备上对于gz hyp，bl2_ext有gz hyp为空时的跳过路径，所以只需要擦除gz分区就可以让内核跑在el2上。但在安卓上并非擦除gz分区就可以正常启动到系统，依赖gz hyp服务的厂商内核模块会导致kernel panic反复重启，由于mtk设备历来的ctrl_boot没有修复，这可能会导致无限重启变砖。至于在安卓上如何开启kvm看动态coolapk@六道纸花，可以在主线内核与安卓上都能用kvm。|
| initramfs | 内嵌于内核镜像，这样可以只刷boot镜像不需要单独刷initrd到别的分区，内嵌使用了zstd压缩尽可能减少内核体积 |
| 嵌入dtb | 具体实现看倒数1-2条commit，可以在不移植uefi，u-boot等引导程序的情况下让lk直接引导主线内核且内嵌dtb自动忽略lk传递的安卓dtb，不需要动vendor_boot，dtbo存在的dtb，只需要刷入boot分区，内核使用内嵌的dtb启动 |

## NVRAM 缓存填充与 by-partlabel（2026-12-07）

`port_rpc.c` 的 `ccci_nvram_fill_cache()` 只在 modem 第一个 AMMS 请求时执行
（`md_state` 启动后 ~150 ms，实测 4.736–4.890 s），而 26.10 rootfs 的 udev
到 6.08 s 才启动、6.4 s 才建 `/dev/disk/by-partlabel/*`。结果每次都
`nvram: open /dev/disk/by-partlabel/nvram fail -2`（7.3.5 一次启动 78 次、
0 次成功、之后不再重试），`SMEM_USER_MD_NVRAM_CACHE` 整个启动周期为 0。

initramfs 的 `init-rootfs.c` 现在在 `mdinit_launcher()` 之前用
`part_by_name("nvram")`（读 `/sys/class/block/*/uevent`，不依赖 udev）在
devtmpfs 上建 `/dev/disk/by-partlabel/nvram -> /dev/sdX`；`switch_root` 的
`MS_MOVE /dev` 会把它带进 distro 根，所以 CCIF kworker 的
`scoped_with_init_fs()` 打开路径时链接已存在。minic 为此加了 `symlinkat`。

判据：`/proc/ccci_dump` 出现 `nvram: /dev/disk/by-partlabel/nvram read=0x…`
/ `nvram: filled cache len=0x… region=0x…`，`fail -2` 归零。回退：刷回
`bt/new-boot.img.fix1`（仅 READY 修复）。

对应分析：`mainline/doc/MM_DATA_PLANE_ANALYSIS_20261207.md` §10。

## CCCI FS 多记录读修复与写穿透（2026-12-07，commit `dba2aae7d`）

`port_char.c` 的 `0x1026 CMPT_READ` 有三个问题，合起来让 modem 把所有
**多记录 NV LID** 判定为坏记录并 `NV_ASSERT 0x228D` 重启（15s 循环）：

1. 描述符只有 40 字节，`+40` 取到的 handle 经常是 0，responder 于是回
   全 0 → `R fail sec_factor/chksum error[rec_idx:1][sec_count:0]`；
2. 大记录用 `steps=0x8`（无 seek、off=0）分块续读，位置必须由 AP 续接，
   分块大小 = `FS_READ_MAX_DATA`(3408)；
3. 文件不存在时回 0 字节同样被当成坏记录，stock 回 `-9`（record absent）。

修法：句柄不可用/不属于该 path 就按 path 重新打开；读位置按 path 记
（`fs_rpos[]`）+ 句柄记；缺文件回 `-ENOENT`。实测一次启动
`chksum error 0`、`NV_ASSERT 0`，`md_state` 稳定在 4。

另加 `CMPT_WRITE` 写穿透（`fs_write=1`，`/sys/module/ccci_port/parameters/fs_write`）：
按 stock descriptor 语义 open/seek/write/fsync/close，只读句柄先重开 `O_RDWR`，
**永不向 modem 回负错误**（`-9` → "Create file fail @5661" → `NV_ASSERT
0xECBB/0x4029` 重启），分片写（`wlen` > 本帧负载）不落盘以免留下半条记录。
`fs_write=0` 退回原来的只记账行为。

证据与 DATA_ACT 矩阵：`mainline/doc/MM_DATA_PLANE_ANALYSIS_20261207.md`
§10.9–§10.12。

## CCCI FS 盘符表补齐 + nvcfg 挂载 + 大记录写穿定案（2026-12-10/11）

**盘符表**（反汇编 stock `ccci_mdinit` 得到，二进制里就是 `.data 0x38200` 那 12 条）：
`Z`=nvdata/md、`X`=protect_f/md、`Y`=protect_s/md、`W`=/vendor/firmware、
`V`=nvdata/md_cmn、`U`=/data/vendor/mdlpm、`T`=/vendor/etc/mdota、
**`S`=`/mnt/vendor/nvcfg`**、`R`=/vendor/etc/md、`Q`=/data/vendor_de/md、
`O`=/mnt/vendor/md_sec、`M`=/data/vendor/olog。本树原来只有 X/Y/Z/T。

**`nvcfg` 不是 OTA 载荷，是模组自己的 NV 条目仓**：`nvcfg/mdota/nv/<十进制LID>_<idx>`
每次开机都被模组重写（2026-12-10 22:56 抓到 `149_0` 22408 B、`159_0` 6408 B）。
我们既不挂它、也没有 `S:` 映射，所以模组每次都在这个路径上吃 `-9`
（op 普查里 `S:\mdota\nv\{149,156}_0` 每启动 102 次）。

**顺带修的两个"假成功"**：`0x1010 GetAttributes` 改为诚实存在性判断
（存在→0，不存在→`-ENOENT`，与 stock 的 `GetAttributes: [error]file path not find` 一致；
普查里每启动 390 次全回 0）；`0x1007 CreateDir` 真 `mkdir`（stock 就是真建）。两者各带
模块参数可现场 A/B：`/sys/module/ccci_port/parameters/{attr_check,create_dir}`。

**`fs_path_ok()` 只认 X/Y/Z 的后果**：真实的 `T:`/`S:` `CMPT_WRITE` 会被
`port_fs_dispatch()` 当成"分片续包"**静默丢弃且不回应答**，模组的 FS 往返只能超时。
已改为接受全部已映射盘符。

**写穿默认恢复为 1**（`fs_write=1`）：只记账不落盘时，模组的"整条重写修复"会被回成功
但不生效。

**因果定案（三轮对照，见 `kbase-work/MODEM-NOT-READY-20261209.md` §20–§21）**：
把一条 38976 B 的 NV 记录截成 3340 B（复现 `#157` 的签名）后——

| 内核 | 状态 | 结果 |
|---|---|---|
| 本树 `#17` | 毒化 1 条 | 模组读短→整条重写→读回通过，**READY** |
| 旧 `#2/178` | 健康 | READY（健康态不需要新语义） |
| 旧 `#2/178` | 同一条毒化 | **永久 EXCEPTION**：重写只落 ~3340 B 却回成功 → `NV_ASSERT 0x228D` 每 16 s 一轮 |

⇒ 历史"怎么恢复都只能好一阵"的真机制就是**大记录重写没落全**；老树（`#157/#178/#2`）
都缺跨包重组+落盘，本树有。

**CMA 320M**：`cma=512M` 无基址预留失败（ZONE_DMA 只有 ~333 MiB，`CmaTotal: 0` →
`mediatek-drm: fbdev: Failed to setup emulation`）；`cma=512M@0x200000000` 显示正常但
**打死基带**（CCCI/DPMAIF DMA 32 位）；`cma=320M` 两者都要（`CmaTotal: 327680 kB`）。

**实测（内核 `#17`，镜像 `boot-kbase-20261210-drives-cma320.img`，sha256 `50d7ca9b…`）**：
`md state=2`、`early exception=0`、`slave_raw=0`、`mmcli registered/home/中国移动`
（5GS，MM 需在启动后 `systemctl restart ModemManager` 才刷新注册面）；
`CmaFree` 启动后 ~170 MB；vkmark 800×600 三轮 `25099/24177/24969`（中位 24969，
`#178` 是 23935）；桌面/wayland 正常。

**恢复用**：`kbase-partrestore.sh`（nvdata/nvram/protect1/protect2/nvcfg/md_sec 整盘），
证据抓取 `kbase-grab-md-trace.sh`（模组自己的 `Z:\nv_boot_trace` 在 `nvdata/md/` 里）。

## 基带数据面暂停 + md* 只读探针已作废（2026-12-08）

数据上网（`DATA_ACT`/ccmni）方向按用户要求暂停，分析结论与恢复步骤见
`mainline/doc/MM_DATA_PLANE_ANALYSIS_20261207.md` 顶部「⏸ 当前状态」、
§10.27–§10.28 以及 `mainline/doc/MM_DATA_ACT_ROUNDS.md` Round 20。
本树的内核代码没有改动，`HEAD` 仍是 `52d7b855d`（含 `dba2aae7d` 的 CCCI FS
多记录读修复 + 写穿透、`158dc389e` 的 7.3 VFS READY 修复）。

**5 个一次性实验模块（`mdpeek`/`mdram`/`mdram2`/`mdram3`/`mdram4`）
已经移出本树**，源码归档在 `/a/modem-work/archive/md-ram-probe-20261208/`
（2026-12-08 清理，树内不再有 `drivers/misc/md*` 目录，`git status` 干净）。
它们是"从 AP 侧只读 peek modem 私有 RAM"的探针：

- 从未接入 `drivers/misc/Makefile`；
- 结论是**此路不通**：MT6991 用 EMI-MPU 保护 modem 私有 RAM，7 种映射
  （`ccci_map_phy_addr`/`memremap WB|WC`/`__va`/`ioremap`/`ioremap_cache`/
  `ioremap_wt`）全部 EFAULT，且强行访问会让内核致命错误并自动重启（实测 2 次）；
- 树内只保留说明 `drivers/misc/MD-RAM-PROBE-READONLY.md`。**不要 enable、不要再上机加载。**
