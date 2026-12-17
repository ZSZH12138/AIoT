# 普中 ESP32-S3 N16R8 + 11 针 TFT

板型及固件名称为 `prechin-s3-tft`，用于已实测的 240×320 ST7789 兼容屏幕。不能仅凭屏幕上的 HSD9159JB1 字样确定控制器型号；本配置以实际点亮结果为依据。

| 屏幕接口 | ESP32-S3 |
| --- | --- |
| GND / 3V3 | GND / 3.3 V |
| CLK / MOSI / MISO | GPIO21 / GPIO47 / GPIO48 |
| DC / CS1 / BLK | GPIO41 / GPIO42 / GPIO14，高电平背光 |
| RST | EN，驱动使用软件复位 |
| CS2 / PEN | GPIO46 / GPIO2，触摸片选保持高，触摸未启用 |

麦克风保持 SCK5、WS4、DIN6，16000 Hz；功放保持 BCLK15、LRCK16、DIN7，24000 Hz。保留现有 `NoAudioCodecSimplex` 路径及源码中的 gain1 修改。BOOT0 控制对话，GPIO40/39 保留音量按钮；原通用板型的 GPIO47 触摸按钮和 GPIO48 LED 因与 SPI 冲突而不启用。

按 RST（EN）或重新上电时，启动后直接进入 Wi-Fi 配网模式，不先等待旧网络连接超时；屏幕显示热点和配网页地址。ESP32-S3 将这两种启动归为 `ESP_RST_POWERON`，本板型按用户要求统一处理。已有 Wi-Fi 列表、音量及 MCP 配置不清除；在网页退出配网后仍使用已有/新保存的网络连接。软件重启（包括 OTA）和异常复位保留原自动联网行为，其他板型不受影响。

音乐后台任务空闲时必须至少阻塞一个 FreeRTOS tick：当前 100 Hz 下 `pdMS_TO_TICKS(5)` 为 0，会使优先级 3 的任务占用 CPU，饿死尚未完成初始化的主任务及 idle 任务，出现复位后黑屏和看门狗超时。已有音频帧的 I2S 输出路径不增加此等待。

显示类继承现有 `SpiLcdDisplay`，保留状态栏、字幕与动态中文字形支持。21 种情绪共用 `prechin-common/kaomoji.h` 中的 UTF-8 颜文字和内置专用字形。新回复没有情绪消息时显示 neutral `o(=•ェ•=)m`。状态转换自动发出的 neutral 不覆盖刚回复的表情；真实情绪消息随后仍能更新显示。字幕采用底部滚动单行，以保证颜文字始终有显示空间。

屏幕工具在应用主任务执行，显示更新成功后返回当前状态：

- `self.screen.set_emotion`：必填 `emotion`，支持 `kaomoji.h` 中的 21 种名称。
- `self.screen.show_text`：必填 `text`，最大 512 UTF-8 字节；可选 `emotion`，空值保持表情。拒绝无效 UTF-8 和控制字符。中文字形需要本地字体或服务端已下发的字形。
- `self.screen.get_state`：返回 emotion、face、text、source、width、height。

这些操作改变当前显示，后续正常对话继续自动更新。连接独立 MCP endpoint 的实现位于 `screen_mcp_endpoint.*`；地址和凭据由本机配置提供，不在本目录源码中保存。

USB UART0 支持 `SCREEN_MCP_SET <地址>`（仅接受官方 WSS 地址，保存至 NVS，不回显）、`SCREEN_MCP_STATUS` 和 `SCREEN_RPC <JSON-RPC>`。独立端点仅公开三个屏幕工具，使用 TLS 证书校验、有限队列和后台重连。

三个屏幕处理器通过 `AddUserOnlyTool` 注册，默认设备侧模型工具列表不会再次列出它们；模型只从独立 endpoint 发现这三个工具，避免云端合并列表时重名。工具执行仍复用现有 MCP 主任务调度。只有本地 USB RPC 额外允许 `self.audio_speaker.set_volume` 和 `self.get_device_status`，用于调节并读回音量；独立远程端点不允许这两个操作。

按本次使用环境要求，首次安装默认静音：板级 `PrechinAudioCodec` 将待播放 PCM 置零，不改保存的音量或麦克风增益。只有本地 USB 命令 `SCREEN_AUDIO_RESUME` 恢复声音，`SCREEN_AUDIO_QUIET` 再次静音；此开关在重启后保留，不通过云端工具暴露。状态命令会报告 `SCREEN_AUDIO quiet=1/0`。

构建使用 `scripts/build.py prechin-s3-tft --name prechin-s3-tft` 并按用户选择语言和唤醒词。保留 16 MB flash 及默认 v2 分区。修改后需要编译和实机验证；屏幕、音频、语音情绪链路和 MCP 连通性是分别验证的项目。

2026-11-30 启动联网策略：RST、重新上电和软件重启均沿用 `WifiBoard` 的已存网络优先策略。不保存网络时进入配网；保存过网络但 60 秒内连接失败时回退配网。复位不清除 NVS 中的 Wi-Fi 凭据和音量，启动阶段仍可通过 BOOT 手动配网。
