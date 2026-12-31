# HarmonyOS 串流真机探针

此工程为 API 26 ARM64 调试应用。它查询 HEVC 硬解能力与 2400×1080 下的 30/60fps 组合，使用 AVPlayer 将自生成的 HEVC 样本送到 XComponent，显示首帧、实际视频尺寸和同时触控点的 ID/位置。它尚未用 HarmonyOS SDK 编译或安装。低时延一栏是能力查询结果，AVPlayer 样本不测试原生低时延模式或端到端延迟。

1. 用含 API 26 SDK 的 DevEco Studio 26.0.0 Release 打开此目录并同步工程。工程用 Hvigor 插件 6.26.9。也可用相应的 Command Line Tools。
2. 连接并授权测试平板。在 Project Structure > Project > Signing Configs 为 default 产品启用自动签名，按设备与账号的提示完成。
3. 选中 MatePad，运行 entry 模块。应用无需联网权限。点播放按钮后应出现首帧或错误码。可在视频区域用两指同时触摸，检查峰值触点数。
4. 通过 `hdc shell hilog -T StreamProbe -z 30` 读取能力与首帧日志。系统服务解码实例可用 `hdc shell hidumper -s AVCodecService` 查看。

样本为 FFmpeg testsrc 生成的 HEVC Main、2400×1080、60 fps、8 位 4:2:0、无 B 帧，封装带静音 AAC 音轨，不含游戏或个人数据。

