# Chat Coding · ESP-Mosaico × ESP-Claw

[English](./README.md) · 简体中文

> “帮我做一个骰子 App。摇一摇 Mosaico，屏幕上就掷出一个点数。”

拿起来摇两下，再想想下一版怎么玩。两个人比大小？掷到六点就放烟花？回到刚才的对话，把新规则告诉小虾。

**Chat Coding** 让你用文字或语音给 **ESP-Mosaico** 做应用。它基于开源智能体框架 [ESP-Claw](https://github.com/espressif/esp-claw) 构建，板端智能体借助联网模型编写 Lua 应用，应用保存在设备上，从触摸屏即可直接打开，改玩法无需重新编译或烧录固件。

## 与 ESP-Claw 的区别与联系

本分支是构建在 **ESP-Claw** 主线之上的 **ESP-Mosaico Chat Coding** 版本。

### 与 ESP-Claw 的联系

- **核心框架与运行时完全复用**：直接复用 ESP-Claw 的 Rust Agent Core（`agent-framework/`）、隔离的 Lua 5.5 工作流运行时，以及 Event Router、Scheduler、IM Gateway、Web 控制台、App Registry、MCP Server/Client、Skills Lab 等全部 ESP-IDF 原生服务。
- **桌面与扩展生态一致**：保留 ESP-Claw 的多开发板架构、`system_ui` 运行时场景主题（`classic`、`clock`、`reef` 及自定义 `themes/` 主题包）、`image_gen` 生图能力，兼容标准 ESP-Claw Lua App 与 Skill 包规范。
- **统一 `SYSTEM` 分区方案**：所有开发板（含 ESP-Mosaico）的只读 `/system` 分区均统一为 FATFS，确保工具链、Skill 与内置应用可复用。

### 与 ESP-Claw 的区别（ESP-Mosaico 专属扩展）

| 维度 | ESP-Claw 主线 | ESP-Mosaico Chat Coding（本分支） |
| --- | --- | --- |
| **语音与本地唤醒** | 提供通用音频与 Lua 运行时 | 集成**小智语音**（`lua_module_xiaozhi`）：全屏对话页、物理 **AI** 键、本地“你好小智”唤醒与“我在”提示音、与 Web IM 共享持久会话，支持 `agent` 与 `apps` 语音 MCP 工具 |
| **内置应用与子板驱动** | 通用示例应用（`app_store`、`flappybird` 等） | 预装**像素工坊·灯板（`pixel_studio`）**（支持 8×8 WS2812 彩灯板）与**子板实验室（`edu_hub` + 10 个 `edu_*` 教育子板 App）**，支持槽位自动识别与固件校验的前景接力启动 |
| **配网与开发工作流** | Web 控制台与标准 MCP 服务端 | 预装**微信 Lua App**（设备端扫码绑定），支持 ESP-Mosaico **Trial LLM** 设备认证预设，并提供面向 Mosaico 的 MCP 实时硬件探测与增量 App 部署工作流（`docs/mcp/`、`tools/mcp_device/`） |
| **存储与恢复集成** | Flash FATFS 或 SD 卡 `DATA` | `SYSTEM` 保持只读 FATFS，可写 `DATA` 置于板载外部 **SPI NAND（LittleFS）**，集成 **Vibe Mode / ESP-Iris** 安装与恢复流程 |

## 第一次上手

准备一块 **ESP-Mosaico**、能上网的 Wi-Fi 和一部手机或电脑。骰子只用板载屏幕和运动传感器，无需扩展模块。文字聊天无需绑定小智。

1. **运行 Chat Coding**。如果拿到了六位安装码，关机后长按电源键进入 Vibe Mode，连上 Wi-Fi，点「下载」并输入安装码。详见 [Mosaico 安装指南](https://mosaico.ai/zh-hans/guide/install)。
2. **点首页的小龙虾**。如果屏幕显示「热点」，用手机扫码加入设备热点，打开屏幕上的网址，在「基本设置」中配置 Wi-Fi 并保存。已联网可跳过这一步。
3. **打开聊天页**。让手机或电脑和设备连到同一局域网。此时再扫小龙虾页面的二维码，就能进入网页聊天。也可以在浏览器输入 `http://<设备IP>/`。
4. **确认模型可用**。首次配置默认选择 Trial。已开通设备认证的主板可以直接用 `device-chat`。如果认证失败，在「LLM 设置」中选择支持工具调用的模型，填入自己的 API Key 并保存。

## 做一个「摇一摇骰子」

把下面这段话发到网页聊天里。

> 创建一个叫「摇一摇骰子」的应用，放到应用列表里。屏幕中央画一颗白底黑点的骰子。每摇一次就随机掷出 1 到 6 点，连续晃动只算一次。点屏幕也能掷骰子。

等小虾报告创建成功，从首页向左滑，点开「摇一摇骰子」。先点一下屏幕，再拿起设备轻轻摇一下，看看两种操作能否掷出点数。

从屏幕底边向上滑退出应用，在**同一段对话**里接着说。

> 把刚才的骰子改成双人游戏。红方和蓝方轮流掷，屏幕上保留双方点数。两人都掷完后显示谁赢了，平局就再来一轮。

更新完成后重新打开应用。骰子是你通过对话创建的示例，实际界面和效果取决于模型。如果一次摇动掷了好几次，直接告诉小虾「等设备静止后才允许下一次投掷」。

## 用小智语音对话

1. 在首页点 **小智**（小屏显示 **AI**），或短按 **AI** 键。首次使用时，用手机扫描绑定二维码，登录后点 **添加设备**，输入屏幕上的激活码。
2. 看到 **已绑定** 后点 **开始对话**。等屏幕显示 **正在听**，试着说「让小虾帮我做一个倒计时应用，时间到了让屏幕闪三下」。
3. 创建应用可能需要一点时间。想知道进度，可以问「刚才的任务做完了吗？」遇到权限请求时，请在设备端查看并确认。

点 **结束对话** 或短按 **AI** 键结束语音。手动对话一次后，如果已开启语音唤醒，待机时说「你好小智」即可再次唤醒。

## 试试内置应用

- **像素工坊·灯板（`pixel_studio`）**：从首页向左滑，点圣诞树图标打开。直接在屏幕上画一颗像素爱心，或打开「重力沙漏」倾斜主板看沙粒滑落。接上可选的 **8×8 WS2812 彩灯板** 可实时同步显示图案，绑定小智后还可说「把灯板切到彩虹灯效，亮度调到百分之二十」。
- **子板实验室（`edu_hub`）**：从启动器打开 **子板实验室** 或对小智说「打开子板实验室」，在左右扩展槽插入支持的教育子板，即可自动识别并启动对应的交互实验应用。

## 数据与隐私

应用在板上运行，生成代码需要访问你配置的模型服务。唤醒词在本地识别，语音对话使用小智服务。网页控制台可以访问设备文件和配置，请只在可信网络内使用，避免将端口暴露到公网。

## 了解更多

[网页配置与语音](./docs/src/content/docs/zh-cn/guides/web-console.mdx) · [应用指南](./docs/src/content/docs/zh-cn/guides/create-apps.mdx) · [MCP 开发流程](./docs/mcp/workflow.md) · [主板与扩展模块](./application/edge_agent/boards/espressif/esp_mosaico/README.md) · [像素工坊源码](./application/edge_agent/boards/espressif/esp_mosaico/fatfs_image/apps/pixel_studio/) · [子板实验室源码](./application/edge_agent/boards/espressif/esp_mosaico/fatfs_image/apps/edu_hub/)

[使用文档](https://esp-claw.com/zh-cn/get-started/) · [从源码构建](https://esp-claw.com/zh-cn/develop/build-from-source/) · [贡献指南](./CONTRIBUTING.md) · [安全政策](./SECURITY.md) · [Apache-2.0 许可证](./LICENSE)
