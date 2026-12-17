# 测试与排查

## 无板回归

从 VS 2022 的 x64 开发者终端进入仓库根目录。下列测试不会连接串口或播放歌曲。

```powershell
pwsh -File tests/Test-Board.ps1
pwsh -File bridge/Build.ps1
```

首条命令编译传感器、音量、RFID、音乐、屏幕、唤醒、哈气与电机测试，产物写入 `tests/build/`。第二条命令检查音频采集的帧边界、桥协议与歌词时钟。上游构建脚本另有测试，在已激活的 ESP-IDF Python 环境中执行。

```powershell
cd firmware
python -m unittest discover -s scripts/tests -v
```

## 实板验收

| 操作 | 预期 |
| --- | --- |
| 蓝灯下查询温湿度、点歌或请求续播 | 提示刷卡，网易云不启动播放 |
| 刷卡后移开 | 亮绿灯并欢迎主人，待机后熄灯 |
| 绿灯下请求续播，等小智说完 | 桥先排队，语音结束后板端音频帧持续增加 |
| 听歌时刷卡并移开 | 音乐暂停，亮蓝灯并告别，随后普通唤醒不能续播 |
| 震动或哈气唤醒时刷卡 | RFID 抢占临时红灯，按新模式欢迎或告别 |

**只有耳机有声。** 运行 `./bridge/Command.ps1 -Method status`。先检查 `boardConnected`、`captureReady` 和 `board.playback_allowed`。如果 `board.active` 为真且 `board.frames` 持续增长，再退出桥，使用 `./bridge/Board-Audio.ps1 -Port COM7 -Action Status` 检查静音开关。板载音量与静音开关彼此独立。

**小智答应放歌但没有播放。** 检查 `mcpConnected` 和 `lastMusicTool`。若没有近期音乐调用，确认智能体绑定了正确的接入点且桥未运行在离线模式。若 `board.pending` 为真，表示仍在等待语音结束。持续交谈可能让请求在 60 秒后超时。

**USB 连不上。** 退出串口监视器和旧桥，核对实际端口。刚断开旧桥时可等约 20 秒，让板端串口恢复到 115200。启动后桥会自动协商到 921600。

**设备反复重启。** 先停播，检查电源、数据线和负载，记录复位原因。历史调试中出现过欠压复位，不能仅凭耳机仍有声音判断板端正常。保留欠压保护。
