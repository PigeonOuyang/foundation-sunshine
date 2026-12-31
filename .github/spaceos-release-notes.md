## Foundation Sunshine SpaceOS 首版

基于上游 Foundation Sunshine 主线构建的 SpaceOS 串流适配首版。版本号跟随上游日期版本并追加 `-spaceos` 后缀。

### 本版本新增

- **Windows 单窗口串流**：支持按窗口句柄识别与捕获，提供窗口列表、图标、最后一帧截图预览，以及窗口返回桌面、最小化/恢复、尺寸调整和关闭联动接口。
- **SpaceOS Stage 独立虚拟屏集成**：拖出窗口时按需创建并激活 Stage 独立虚拟屏，最后一个窗口结束时自动释放；自动切换扩展模式，不修改其他显示器的分辨率/刷新率/位置，显示缩放跟随主屏。
- **单窗口编码与输入修复**：主屏分辨率变化后不再出现黑边或指针偏移；窗口流按窗口实际尺寸编码并动态通知分辨率变化。
- **稳定性修复**：同窗口多会话租约计数修正，结束串流后 Stage 可正确清理。

### 配套关系

| 客户端版本 | 配套 PC 端 | 配套虚拟屏驱动 |
| --- | --- | --- |
| 原版（`spaceos` 分支） | 可直接使用上游 Foundation Sunshine，无需本 fork | 可直接使用上游 Zako HDR 驱动 |
| 单窗口串流版（`feature/spaceos-window-streaming` 分支） | 需要本发布包（Foundation Sunshine SpaceOS） | 需要安装带独立虚拟显示器控制接口的 ZakoVDD 驱动（当前为 `v0.18.5-spaceos`） |

> ZakoVDD 的独立虚拟显示器控制接口是通用能力，不绑定 SpaceOS，后续会提 PR 到上游；在该接口合入上游并发布前，目前想使用单窗口串流只能安装带该接口的 ZakoVDD 驱动，并配合 Moonlight SpaceOS 单窗口串流版客户端使用。

### 配套版本下载

| 组件 | 下载入口 |
| --- | --- |
| 客户端（Moonlight V+ SpaceOS） | [PigeonOuyang/moonlight-vplus-for-SpaceOS Releases](https://github.com/PigeonOuyang/moonlight-vplus-for-SpaceOS/releases) |
| 主机端（Foundation Sunshine SpaceOS） | [PigeonOuyang/foundation-sunshine Releases](https://github.com/PigeonOuyang/foundation-sunshine/releases) |
| 驱动（ZakoVDD） | [PigeonOuyang/zako-vdd Releases](https://github.com/PigeonOuyang/zako-vdd/releases) |

发布通道跟随对应的上游 Release：上游为预发布（Pre-release）时，本版本同样标记为预发布。

### 安装说明

- 下载 `Sunshine.*.WindowsInstaller.exe` 安装版或 `Sunshine.*.Portable-x64.zip` 便携版。
- 使用单窗口串流前，请在客户端与主机端配对后确认 Stage 驱动已正确安装。
- 本 fork 发布包未经过上游官方代码签名，首次运行时如遇系统提示请手动确认。
- 升级前建议备份原有主机端配置。
