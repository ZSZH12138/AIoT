# 网易云专属音频采集

`MusicCapture.exe --pid <网易云根进程PID> [--seconds N]`

- stdout 只输出原始 PCM：24000 Hz、单声道、16 bit 有符号小端，每 20 ms 一帧，每帧 960 字节。父进程必须从 `StandardOutput.BaseStream` 读取，不可按文本读取。
- stderr 输出 `CAPTURE_READY`、每秒统计、停止或错误原因，不含音频内容、令牌或文件路径。
- 调用微软进程专属 Application Loopback API，只包含目标进程及其子进程；不支持整机回环回退。
- Windows 音频引擎使用 `AUTOCONVERTPCM | SRC_DEFAULT_QUALITY` 转换为所需格式，程序不使用直接丢样本降采样。
- 无数据时按时补零；最多缓存 200 ms，缓冲超限丢弃最旧数据；消费者长时间阻塞后清除旧音频，避免积累过长播放尾音。
- 初始化失败返回 2，目标退出返回 3，正常到时、Ctrl+C/Break 或父进程关闭管道正常退出。父进程也可结束子进程以取消阻塞读写。
- 需要 Windows 10 build 20348 或更新版本。不安装驱动、虚拟声卡或其他全局组件，不更改设备或音量。

在 VS 2022 x64 开发者命令行中，从仓库根目录运行 `pwsh -File bridge/Build.ps1`。需要 Windows SDK。

统一构建脚本会执行 `MusicCapture.exe --self-test`，覆盖 10 项帧缓冲和参数边界测试。此自测不连接网易云或测试真实音频。

目前已验证 API 可初始化、返回约 50 帧/秒、格式与字节数一致、无声目标的峰值不超过 1。音乐播放、静音主音量下非零音乐信号、实际听感及与板子整合需要主流程实测；本模块不会为了通过测试主动更改网易云播放状态或电脑音量。

微软参考：

- https://learn.microsoft.com/en-us/samples/microsoft/windows-classic-samples/applicationloopbackaudio-sample/
- https://github.com/microsoft/Windows-classic-samples/tree/main/Samples/ApplicationLoopback/cpp

实现独立编写，参考上述 API 调用顺序，没有引入样例的 WIL 或 Media Foundation 工作队列依赖。
