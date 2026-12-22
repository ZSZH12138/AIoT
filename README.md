# AIoT · 小智桌面语音助手

面向普中 ESP32-S3 N16R8 和 240 × 320 SPI 屏的课程项目。支持语音对话、刷卡切换模式、震动和哈气唤醒、温湿度查询、颜文字与电脑网易云音乐桥。

[下载项目 ZIP](https://github.com/ZSZH12138/AIoT/archive/refs/heads/main.zip) · [硬件接线与板级行为](firmware/main/boards/prechin-s3-tft-sensors/README.md) · [音乐桥](bridge/README.md) · [测试与排查](docs/testing.md)

## 当前功能

| 功能 | 如何使用 |
| --- | --- |
| 语音对话 | 说「Hi ESP」或按 BOOT 开始对话。小智说话时可以用唤醒词打断。 |
| 震动和哈气唤醒 | 轻敲震动模块，或朝 DHT11 哈气。哈气检测根据最近的湿度变化自动调整阈值，两种唤醒都会临时亮红灯。 |
| 刷卡与权限 | 刷卡进入绿灯贵宾模式，小智欢迎主人。移开后再刷一次，切回蓝灯普通模式，小智告别。 |
| 温湿度查询 | 贵宾可直接询问当前温度和湿度。普通模式仍会采样，以便检测哈气。 |
| 网易云音乐桥 | 贵宾可点歌、续播和切歌。电脑通过 USB 向开发板传输音乐、封面和歌词。退出贵宾模式会暂停播放。 |
| 屏幕与按键 | TFT 显示对话字幕和 21 种颜文字。短按音量减键降低 10 格，长按静音。 |

## 先找对入口

| 想做什么 | 从哪里开始 |
| --- | --- |
| 给开发板编译、烧录 | [firmware](firmware/) 和下方构建命令 |
| 改接线、传感器、灯光、RFID | [传感器板型](firmware/main/boards/prechin-s3-tft-sensors/) |
| 改播放时机、静音和颜文字 | [普中板共用代码](firmware/main/boards/prechin-common/) |
| 改语音状态与音频队列 | [application.cc](firmware/main/application.cc)、[audio](firmware/main/audio/) |
| 用电脑上的网易云点歌 | [bridge](bridge/)，需要 Windows 和 USB 数据线 |
| 验证代码，无需开发板 | [tests/Test-Board.ps1](tests/Test-Board.ps1) |

## 编译与首次运行

1. 下载后解压到较短的路径，例如 `D:\AIoT`。也可以运行 `git clone https://github.com/ZSZH12138/AIoT.git`。
2. 按[接线表](firmware/main/boards/prechin-s3-tft-sensors/README.md)核对板型和模块。本项目选用 `prechin-s3-tft-sensors`，保留了小智上游的多板型构建结构。易混淆的 `prechin-s3-tft` 是早期无传感器版本。
3. 在已激活的 **ESP-IDF 6.1.1** 终端进入仓库根目录。首次构建需联网获取组件。运行以下命令生成中文固件，唤醒词为 Hi ESP。

```powershell
cd firmware
python scripts/build.py prechin-s3-tft-sensors --name prechin-s3-tft-sensors --language zh-CN --wake-word hiesp
```

构建后会生成 `firmware/build/merged-binary.bin`。如需在 `firmware/releases/` 生成镜像压缩包，可在上面的构建命令末尾加 `--zip`。确认目标为 ESP32-S3、16 MB Flash、8 MB PSRAM。烧录前先备份原设备，关闭音乐桥及串口监视器。以下是完整烧录，包含引导、分区、应用和资源。将 COM7 改为设备实际串口。

```powershell
idf.py -p COM7 flash
cd ..
```

4. 按设备提示配网并绑定自己的小智账号。**首次安装默认静音**。板子启动完成后，在仓库根目录使用 PowerShell 7 解除静音，该设置会保留。若只想检查，将 Enable 改为 Status。

```powershell
pwsh -File bridge/Board-Audio.ps1 -Port COM7 -Action Enable
```

5. 可选安装[电脑音乐桥](bridge/README.md)。只使用板载语音和传感器时，无需在电脑上运行音乐桥。请自行配置网络和 MCP 接入点，勿提交令牌、设备备份或串口日志。

## 接线速查

| 硬件 | 当前信号线 |
| --- | --- |
| RC522 | SDA/CS → 17，SCK → 12，MOSI → 11，MISO → 13，RST → 18 |
| DHT11 / CN13 震动 | DATA → 20，DO → 9 |
| 板载 WS2812B | GPIO8 → J5 的 WS_DQ |
| BOOT / 音量减键 | GPIO0 / GPIO39 |
| 麦克风 / 扬声器 | WS、SCK、DIN → 4、5、6，DOUT、BCLK、LRCK → 7、15、16 |
| TFT | CLK、MOSI、MISO → 21、47、48，DC、CS、背光 → 41、42、14 |

DHT11 占用 GPIO20，调试和音乐桥使用 CH340 的 UART0。详细接线、供电和复用说明见[板型文档](firmware/main/boards/prechin-s3-tft-sensors/README.md)。

## 交互规则

- 待机时熄灯，模式保留。红灯不改变权限，第一轮回复后若继续对话，灯光恢复为当前模式的颜色。
- 兼容卡共用切换逻辑，未实现身份认证。持续贴卡只触发一次，移开后才能再次切换。
- 优先级从高到低为 RFID、震动和哈气（同级）、普通唤醒、小智说话、音乐桥播放。语音点歌后，回复播完并回到待机即可播放。若小智继续聆听，安静 1.5 秒后转入音乐，检测到用户继续讲话则等下一轮回复。

## 来源与许可

固件基于 [xiaozhi-esp32](https://github.com/78/xiaozhi-esp32) 2.6.0，基线提交 `4de00aed740595a8713b01f8332b9b2cf30685bc`。保留[上游 MIT 许可](firmware/LICENSE)、[DejaVu](firmware/main/boards/prechin-common/kaomoji-DejaVuSans-LICENSE.txt)、[Source Han Sans](firmware/main/boards/prechin-common/kaomoji-SourceHanSansSC-LICENSE.txt)和[歌词组件声明](bridge/host/THIRD-PARTY-NOTICES.txt)。四段场景提示为预先合成的单声道 PCM。仓库不包含歌曲、网易云账号或开发板的个人配置。
