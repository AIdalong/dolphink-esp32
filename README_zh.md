# Dolphinink 🐬 — 全球首个 EInkBuddy

（中文 | [English](README.md)）

<!-- TODO: 上线前在此处放置 30-60 秒演示视频和墨水屏刷新 GIF -->

**AI 伴读终端：一个全新的品类。** 过去的墨水屏只是阅读器，过去的 AI 音箱只是音箱。Dolphinink 首次把 AI 语音助手装进墨水屏阅读器——开口即可对话问答，抬手摇晃即全刷翻页，安静下来它就是你手边的 AI 伴读。

它不是开发板 Demo，而是可以直接用的设备：基于 [xiaozhi-esp32](https://github.com/78/xiaozhi-esp32) 成熟的语音链路（离线唤醒 / ASR / LLM / TTS / MCP 设备控制），叠加为墨水屏深度定制的阅读体验——SD 卡离线书库、在线书城接入、书架宫格、阅读进度同步，全部针对电子纸刷新特性做了页面调度优化。

- 🗣️ **AI 语音助手**：离线唤醒、流式对话、MCP 工具控制，继承小智生态全部能力
- 📖 **墨水屏阅读器**：EPUB 渲染、书架分页、阅读进度与统计同步
- 👋 **为墨水屏设计的交互**：摇晃 3 秒全刷、翻页 50 次自动全刷，告别残影
- 🔋 **低功耗待机**：电子纸断电保持画面，待机近乎零耗电
- 🛠️ **可自托管**：阅读进度 / 待办数据同步到你自己的服务器，固件默认不依赖任何同步云
- ⚡ **一键刷机**：Release 提供完整固件镜像，网页浏览器即可烧录

## 硬件与构建

Dolphinink 运行在 [微雪 ESP32-S3 e-Paper 3.97](https://www.waveshare.net/shop/ESP32-S3-ePaper-3.97.htm) 现货开发板上，无需自制 PCB。

先激活 ESP-IDF v6.0.2 环境（`source /path/to/esp-idf/export.sh`），然后：

```sh
# 查看精确的板卡与变体名称
python3 scripts/build.py --list-boards

# 构建 Dolphinink 变体
python3 scripts/build.py waveshare/esp32-s3-epaper-3.97

# 宿主机侧构建测试
python3 -m unittest discover -s scripts/tests -v
```

> 注意：构建脚本会修改本地 `sdkconfig` 和 build 目录，不要假定它们仍代表上一个目标。

## 在线书城服务声明

内置在线书城客户端仅为个人学习研究目的接入社区实现的接口，所有内容版权归原作者与原平台所有；本项目不分发任何受版权保护的书目内容，请支持正版。如有异议请联系删除。

The built-in bookstore clients use community-implemented interfaces for personal study and research only. All book content and covers belong to the original platforms and their rights holders; this project does not host, cache, or redistribute any copyrighted book content. Please support the official services. Rights holders may request removal at any time.

## 许可与致谢

本项目以 MIT 许可证发布。基于虾哥的 [xiaozhi-esp32](https://github.com/78/xiaozhi-esp32)；微信读书客户端核心移植自 CrossMux（MIT）；随仓库分发的第三方库各自携带其原始许可证——完整署名见 [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md)。

---

## 上游项目：xiaozhi-esp32

Dolphinink 构建在 [小智 AI 聊天机器人](https://github.com/78/xiaozhi-esp32) 固件之上。以下为上游文档，覆盖与 Dolphinink 共享的语音链路、通信协议与配网能力。

### 上游已实现功能（语音链路，与 Dolphinink 共享）

- 支持 Wi-Fi、有线以太网、USB RNDIS，以及 ML307/EC801E 或 NT26 Cat.1 4G 网络；部分硬件支持 Wi-Fi 与 4G 切换
- 基于 [ESP-SR](https://github.com/espressif/esp-sr) 的离线语音唤醒，支持自定义唤醒词
- 支持两种通信传输方式：[WebSocket](docs/websocket_zh.md) 和 [MQTT + UDP](docs/mqtt-udp_zh.md)
- 采用 Opus 音频流，既支持传统的流式 ASR + LLM + TTS 方案，也支持 Realtime 端到端语音模型；具备 AEC 的硬件可实现实时全双工交互
- 声纹识别 [3D Speaker](https://github.com/modelscope/3D-Speaker)
- OLED / LCD 显示屏，支持表情和丰富的情绪呈现；部分硬件支持摄像头视觉输入
- 电量显示与电源管理
- 通过设备端 MCP 实现设备控制（音量、灯光、电机、GPIO 等），通过云端 MCP 扩展大模型能力（智能家居控制、PC桌面操作、知识搜索、邮件收发等）
- 自定义唤醒词、字体、表情与聊天背景，支持网页端在线修改 ([自定义Assets生成器](https://github.com/78/xiaozhi-assets-generator))

语音链路固件默认接入 [xiaozhi.me](https://xiaozhi.me) 官方服务器，个人用户注册账号可免费使用 Qwen 实时模型，并可登录 [xiaozhi.me 控制台](https://xiaozhi.me) 配置大模型。

### 开发者文档

- [ESP-IDF 6.0 迁移文档](docs/esp-idf-6-migration.md) - SDK 兼容性、组件变更、旧版硬件支持和板卡验证状态
- [自定义开发板指南](docs/custom-board_zh.md) - 学习如何为小智 AI 创建自定义开发板
- [MCP 协议物联网控制用法说明](docs/mcp-usage_zh.md) - 了解如何通过 MCP 协议控制物联网设备
- [MCP 协议交互流程](docs/mcp-protocol_zh.md) - 设备端 MCP 协议的实现方式
- [MQTT + UDP 混合通信协议文档](docs/mqtt-udp_zh.md)
- [一份详细的 WebSocket 通信协议文档](docs/websocket_zh.md)

### 上游相关开源项目

在个人电脑上部署服务器，可以参考以下第三方开源的项目：

- [xinnan-tech/xiaozhi-esp32-server](https://github.com/xinnan-tech/xiaozhi-esp32-server) Python 服务器
- [joey-zhou/xiaozhi-esp32-server-java](https://github.com/joey-zhou/xiaozhi-esp32-server-java) Java 服务器
- [AnimeAIChat/xiaozhi-server-go](https://github.com/AnimeAIChat/xiaozhi-server-go) Golang 服务器
- [hackers365/xiaozhi-esp32-server-golang](https://github.com/hackers365/xiaozhi-esp32-server-golang) Golang 服务器

使用小智通信协议的第三方客户端项目：

- [huangjunsen0406/py-xiaozhi](https://github.com/huangjunsen0406/py-xiaozhi) Python 客户端
- [TOM88812/xiaozhi-android-client](https://github.com/TOM88812/xiaozhi-android-client) Android 客户端
- [100askTeam/xiaozhi-linux](http://github.com/100askTeam/xiaozhi-linux) 百问科技提供的 Linux 客户端
- [78/xiaozhi-sf32](https://github.com/78/xiaozhi-sf32) 思澈科技的蓝牙芯片固件
- [QuecPython/solution-xiaozhiAI](https://github.com/QuecPython/solution-xiaozhiAI) 移远提供的 QuecPython 固件

### 关于上游项目

这是由虾哥开源的 ESP32 项目，以 MIT 许可证发布。想法与建议欢迎通过上游 Issues、[Discord](https://discord.gg/C759fGMBcZ) 或 QQ 群：1095994019 反馈。
