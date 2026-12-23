# realme GT7（RMX6688 / 天玑 9400+ / MT6991）主线 Linux

## 功能现状

测试环境：Linux 7.3.5、Ubuntu 26.10、GNOME。5G 移动数据和视频硬解均在 `panvk-kbase` 分支实机验证。

### 已实现 / 正常工作 ✅

| 功能 | 实测情况 |
|---|---|
| 系统与存储 | 从 UFS 启动 Ubuntu，进入 GNOME 桌面，可运行 Firefox 等应用。 |
| CPU 与温控 | CPU 动态调频、温度监测和硬件过热保护可用。 |
| 显示与触控 | 1280 × 2800，支持 60 / 90 / 120 / 144 Hz、亮度调节和多点触控。 |
| GPU | Immortalis-G925 支持硬件渲染和动态调频。`linux-7.3` 使用 Panthor，`panvk-kbase` 使用 KBase，配合我们的 [Mesa PanVK / Panfrost](https://github.com/liudaoziwa/mesa_panvk_kbase_on_mainline) 提供 Vulkan 和 OpenGL 加速。 |
| 视频硬解（可选） | H.264 和 HEVC 8 位视频已验证至 1080p30。 |
| 音频 | 双扬声器播放、内置双麦克风立体声录音。 |
| 5G 移动数据 | SIM1 中国联通 5G，关闭 Wi-Fi 后可通过 IPv4 和 IPv6 上网，支持桌面开关。 |
| Wi-Fi 与蓝牙 | Wi-Fi 可连接 WPA2 网络；蓝牙可配对并接收、播放 A2DP 音频。 |
| USB-C | 支持 OTG，可连接 U 盘、键盘和鼠标，插入充电器后自动切换到充电。 |
| 电池与充电 | 显示电量、电压、电流和温度，支持 5 V 标准充电。 |
| 传感器 | 加速度计、陀螺仪、磁力计、距离和环境光传感器可用，支持自动旋转和自动亮度。 |
| 按键与外设 | 电源键、音量键、振动马达和多档手电筒可用；已验证红外发射。 |
| 挂起与恢复 | `s2idle` 可熄屏挂起，按音量下键唤醒后桌面、触控和 Wi-Fi 正常恢复。 |
| 硬件时钟 | 支持时间读写和重启保时。 |

### 未完成 / 阻塞 ❌

| 功能 | 当前限制 |
|---|---|
| 蜂窝网络 | 语音通话和 VoLTE 尚未实现；双卡、SIM 热插拔和多轮冷启动、热重启仍待验证。 |
| Wi-Fi 热点 | 开放热点可用，WPA2 热点认证失败。 |
| 相机与生物识别 | 相机、拍照闪光灯、ToF 和屏下指纹识别不可用。 |
| 定位与近场通信 | GPS 尚不能定位，NFC 未移植。 |
| 音频 | 耳机、听筒和外接麦克风不可用。 |
| 充电与待机 | 暂不支持 VOOC / SuperVOOC、深度睡眠和 RTC 定时唤醒；电源键唤醒与长时间待机稳定性待验证。 |
| 显示 | 启动时仍依赖引导程序初始化屏幕；桌面默认使用 8 位色，未启用 HDR。 |
| USB-C | 仅支持主机模式，暂不支持 USB 设备模式和外接显示器。 |
| 红外遥控 | 家电控制和有效距离待验证。 |

## 注意事项

- **启动镜像**：构建前需将独立的 [initramfs 与固件仓库](https://github.com/liudaoziwa/rmx6688-initramfs-and-firmware) 放到内核根目录的 `initramfs/`。内核镜像已内嵌 initramfs 和设备树，无需修改 `vendor_boot` 或 `dtbo`。
- **移动数据**：需配合 [ModemManager 的 mtk-soc 插件](https://github.com/liudaoziwa/modemmanager-mtk-soc/blob/main/docs/MTK-SOC.md) 和 NetworkManager 使用。
- **视频硬解**：默认关闭，需手动加载与当前内核匹配的模块。
- **KVM**：如为启用 KVM 清空过 `gz` 分区，切回 Android 前须恢复原分区内容，否则可能反复重启。
- **Credit**：感谢上游 [Alhkxsj/mesa](https://github.com/Alhkxsj/mesa) 为 PanVK 和 Panfrost 提供 KBase 后端。

## 布局

| 路径 | 内容 |
|---|---|
| [build.sh](build.sh) / [rmx6688.fragment](rmx6688.fragment) | 构建脚本与机型内核配置。 |
| [arch/arm64/boot/dts/mediatek/](arch/arm64/boot/dts/mediatek/) | MT6991 和 RMX6688 设备树。 |
| [drivers/misc/mediatek/](drivers/misc/mediatek/) | 基带、无线连接、传感器和视频解码等驱动。 |
| [tools/rmx6688-audio/](tools/rmx6688-audio/) | 桌面音频配置与安装说明。 |
| [gen_resmem.py](gen_resmem.py) / [verify_dtb.py](verify_dtb.py) | 保留内存配置生成与设备树校验工具。 |
| `initramfs/` | 启动程序与固件，独立仓库。 |
| `out/` | 内核镜像、设备树和其他构建产物。 |
