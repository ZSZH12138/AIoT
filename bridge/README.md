# Windows 网易云音乐桥

电脑网易云负责播放，桥只采集该客户端及子进程的声音。它通过 USB 把 24 kHz 单声道 PCM、封面和歌词送到板子。电脑原来的输出设备保持不变，耳机也可能出声。使用时请保持电脑联网、客户端已登录、USB 已连接，关闭占用同一串口的其他程序。

## 1. 构建一次

要求 Windows 11 x64 或支持进程回环采集的 Windows 版本（内部版本 20348 及以上）、PowerShell 7、VS 2022 的 C++ 桌面开发工作负载、Windows SDK 和 .NET Framework 4.x。打开 **x64 Native Tools Command Prompt for VS 2022**，在仓库根目录运行以下命令。三个程序在各自源码目录生成，构建过程中会运行自测。

```powershell
pwsh -File bridge/Build.ps1
```

| 模块 | 用途 |
| --- | --- |
| [host](host/MusicBridge.cs) | MCP 工具、USB 通信、贵宾权限、歌词和断线处理 |
| [audio](audio/README.md) | Windows 进程音频采集 |
| [media](media/README.md) | 网易云状态、歌曲搜索、版本匹配和播放控制 |

## 2. 配置自己的接入点

在小智控制台为对应智能体获取 MCP 接入点。在 Windows 的 PowerShell 7 运行以下命令，按提示粘贴完整地址。输入时不显示字符，不要把真实地址写到代码、命令行参数或聊天中。

```powershell
./bridge/Configure.ps1
```

接入点使用当前 Windows 用户的 DPAPI 保护，仅存放在已忽略的 `bridge/local/endpoint.dpapi`。换电脑或换账号后重新配置。桥接期间由电脑向云端注册屏幕和音乐工具，板端无需额外写入这个地址。

## 3. 启动和使用

先打开网易云音乐桌面客户端，登录并选好一首歌曲，保持暂停。桥从运行中的进程获取安装路径。若希望自动启动未打开的客户端，可在当前 PowerShell 会话中将 `$env:AIOT_CLOUDMUSIC_EXE` 设为本机已安装的 `cloudmusic.exe` 绝对路径。

```powershell
./bridge/Start.ps1 -Port COM7
./bridge/Command.ps1 -Method status
```

待 `boardConnected`、`mcpConnected` 和 `captureReady` 都为 true 后刷卡进入贵宾模式。待机熄灯，唤醒后可查看当前颜色。蓝灯不能通过桥点歌、续播或切歌。

- 想听指定歌曲，可说“用电脑网易云播放逃跑计划的《夜空中最亮的星》”。工具名为 `self.music.play`。
- 想接着听当前曲目，可说“继续播放电脑网易云音乐”。工具名为 `self.music.resume`。
- 小智回答后安静片刻。播放时刷卡会退出贵宾，暂停电脑网易云。断线时桥会请求暂停并尝试重连，若客户端无响应请检查电脑端状态。

退出桥或烧录前执行以下命令。关闭桥也会请求暂停电脑客户端并释放串口。

```powershell
./bridge/Command.ps1 -Method shutdown
```

仅做 USB 测试时可用 `./bridge/Start.ps1 -Port COM7 -Offline`，此时不会向云端注册语音点歌工具。更换端口或模式前先退出已有实例。命令返回的状态可能包含曲名、歌词和最近的点歌内容，分享日志前请删去个人信息。
