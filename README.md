# 星轨云端 · HarmonyStreamProbe

在 HarmonyOS 上运行玩家自行提供的《云·崩坏：星穹铁道》Android 客户端。项目为个人开发的非官方适配层。原版客户端负责登录、验证、排队、云游戏连接与计时。

![启动页背景原画](entry/src/main/resources/base/media/night_train.png)

## 使用

1. 准备完整的官方云游戏 **4.8.0** 单文件 APK。当前运行时只适配这个版本。完整本地游戏、其他版本、重签包和拆分包均无法通过校验。
2. 首次打开「星轨云端」，点「选择 APK 文件」。系统文件选择器只授予所选文件的读取权限。导入时在应用私有目录创建临时副本，核对长度和 SHA-256，校验成功后再替换。
3. 点「进入游戏」打开客户端，自行登录、验证和启动。再次打开时会检查已导入的副本，进入前再复核一次。覆盖升级自 v107 也需手动选择一次。取消或选错文件时会保留已经通过校验的副本。
4. 视频直显默认开启。若遇到黑屏，返回启动器，关闭「视频直显」后重新进入。放大模式仅供阅览，点击「恢复操作」继续操作游戏。
5. 请先从游戏内结束云游戏，再返回启动器。关闭本地适配层不保证云端会话立即停止计费。

APK 导入与校验均在本机进行。原文件可改名。应用只接受与客体清单及原生兼容模块匹配的特定发行包。升级客户端时必须同步复核桥接层、包清单、签名证书、资源与校验值。

## 源码和构建

- `main` 和 `v107` 保留原探针的源码基线。产品入口在 `feature/product-launcher` 分支。
- 宿主使用 ArkTS 和 C++17。真机基线为 MatePad 11.5、ARM64。已有运行环境使用 DevEco Studio 26。编译与运行版本见 build-profile.example.json5。
- 仓库提供宿主、JNI 桥、输入、媒体与显示实现。构建仍依赖本机兼容工程生成的 ART、Android 11 启动类库、Framework 资源和 DEX。公开源码不包含这些二进制依赖、原版 APK、客户端原生库、验证页资源或签名材料。**仅克隆此仓库无法直接构建可玩版本。**
- 使用已准备好依赖的本地环境，将 ARM64 运行库放在 `entry/libs/arm64-v8a`，客体运行时和配套清单放在 `entry/src/main/resources/rawfile/a2oh`，验证页依赖放在 `rawfile`。完整运行时文件列表见 [Index.ets](entry/src/main/ets/pages/Index.ets) 的 `launchGame`。签名构建仍会包含适配所需的本地原生桥接库和网页资源。请勿将本地签名包上传到公开仓库。
- 复制 `build-profile.example.json5` 为 `build-profile.json5`，在 DevEco Studio 中配置个人签名。保持原工程的包名、签名可覆盖升级并保留应用数据。
- 在 PowerShell 中运行 `./build-probe.ps1 -DevEcoRoot <DevEco安装路径>`，产物位于 `entry/build/default/outputs/default/`。真机安装前确认游戏已退出，再运行 `./deploy-probe.ps1 -DevEcoRoot <DevEco安装路径>`。

## 导入回归

使用 Node.js 和 TypeScript，传入本机原始文件路径。TypeScript 可通过 `NODE_PATH` 指向本机 Hvigor 的 `node_modules`。测试在临时目录运行实际导入代码，以本机文件 API 模拟系统选择器和沙箱。

```sh
node tests/import-apk.cjs /path/to/your.apk
```

覆盖首次安装、旧版残留、取消选择、错误大小、正确原包、等长篡改、复制中断、失败后保留旧包、启动复核和文件丢失。真机复测需另行验证系统文件选择器、应用重开与原版客户端启动。
