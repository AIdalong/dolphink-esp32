# Dolphinink 🐬 — The First of a New Kind: EInkBuddy

(English | [中文](README_zh.md))

<!-- TODO: place the 30-60s demo video and an e-ink refresh GIF here before launch -->

**A new category: the AI reading terminal.** E-ink devices used to be just readers; AI speakers used to be just speakers. Dolphinink is the first of a new kind — an AI voice assistant inside an e-ink reader. Ask out loud, shake to flip pages with a full refresh, and let it be the AI buddy by your side as you read.

This is not a dev-board demo but a device you can actually use: the mature voice pipeline from [xiaozhi-esp32](https://github.com/78/xiaozhi-esp32) (offline wake word / ASR / LLM / TTS / MCP device control), combined with a reading experience purpose-built for e-paper — offline library on SD card, online bookstore access, bookshelf grid, and progress sync, all tuned for how e-ink refreshes.

- 🗣️ **AI voice assistant** — offline wake word, streaming conversation, MCP tool control; inherits the full XiaoZhi ecosystem
- 📖 **E-ink reader** — EPUB rendering, paginated bookshelf, reading progress & stats sync
- 👋 **Interaction designed for e-ink** — shake for 3s to full-refresh, auto full-refresh every 50 page turns, no ghosting
- 🔋 **Low-power standby** — e-paper keeps the image with the panel powered off; standby draws nearly nothing
- 🛠️ **Self-hostable** — sync reading progress / todos to your own server; the firmware ships with no built-in sync-cloud dependency
- ⚡ **One-click flash** — full firmware images in Releases, flashable right from the browser

## Hardware & Build

Dolphinink runs on the [Waveshare ESP32-S3 e-Paper 3.97](https://www.waveshare.com/esp32-s3-epaper-3.97.htm) — an off-the-shelf board, no custom PCB required.

Source the ESP-IDF v6.0.2 environment first (`source /path/to/esp-idf/export.sh`), then:

```sh
# Discover exact board and variant names
python3 scripts/build.py --list-boards

# Build the Dolphinink variant
python3 scripts/build.py waveshare/esp32-s3-epaper-3.97

# Host-side build tests
python3 -m unittest discover -s scripts/tests -v
```

> Note: the build script changes the local `sdkconfig` and build directory; do not assume they still represent a previous target.

## Disclaimer on Online Book Services

The built-in bookstore clients use community-implemented interfaces for personal study and research only. All book content and covers belong to the original platforms and their rights holders; this project does not host, cache, or redistribute any copyrighted book content. Please support the official services. Rights holders may request removal at any time.

（内置在线书城客户端仅为个人学习研究目的接入社区实现的接口，所有内容版权归原作者与原平台所有；本项目不分发任何受版权保护的书目内容，请支持正版。如有异议请联系删除。）

## License & Acknowledgements

Released under the MIT License. Based on [xiaozhi-esp32](https://github.com/78/xiaozhi-esp32) by 78. The WeRead client core is ported from CrossMux (MIT); bundled vendor libraries carry their own licenses — see [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md) for full attribution.

---

## Upstream: xiaozhi-esp32

Dolphinink is built on the [XiaoZhi AI chatbot](https://github.com/78/xiaozhi-esp32) firmware. The sections below are upstream documentation covering the voice stack, transports, and provisioning shared with Dolphinink.

### Upstream Features (voice stack, shared with Dolphinink)

- Wi-Fi, wired Ethernet, USB RNDIS, and ML307/EC801E or NT26 Cat.1 4G networking; supported boards can switch between Wi-Fi and 4G
- Offline voice wake-up with [ESP-SR](https://github.com/espressif/esp-sr), including customizable wake words
- Two communication transports: [WebSocket](docs/websocket.md) and [MQTT + UDP](docs/mqtt-udp.md)
- Opus audio streaming with conventional streaming ASR + LLM + TTS pipelines and Realtime end-to-end voice models; AEC-capable hardware supports realtime full-duplex interaction
- Speaker recognition [3D Speaker](https://github.com/modelscope/3D-Speaker)
- OLED / LCD displays with emoji and rich expression support, plus camera vision input on supported boards
- Battery display and power management
- Device-side MCP for device control (Speaker, LED, Servo, GPIO, etc.) and cloud-side MCP to extend model capabilities (smart home control, PC desktop operation, knowledge search, email, etc.)
- Customizable wake words, fonts, emojis, and chat backgrounds with online web-based editing ([Custom Assets Generator](https://github.com/78/xiaozhi-assets-generator))

The firmware connects to the official [xiaozhi.me](https://xiaozhi.me) server for the voice pipeline; individual users can register an account and use the Qwen realtime model for free, and manage model configuration from the [xiaozhi.me console](https://xiaozhi.me).

### Developer Documentation

- [ESP-IDF 6.0 Migration Guide](docs/esp-idf-6-migration.md) - SDK compatibility, component changes, legacy hardware support, and board validation status
- [Custom Board Guide](docs/custom-board.md) - Learn how to create custom boards for XiaoZhi AI
- [MCP Protocol IoT Control Usage](docs/mcp-usage.md) - Learn how to control IoT devices via MCP protocol
- [MCP Protocol Interaction Flow](docs/mcp-protocol.md) - Device-side MCP protocol implementation
- [MQTT + UDP Hybrid Communication Protocol Document](docs/mqtt-udp.md)
- [A detailed WebSocket communication protocol document](docs/websocket.md)

### Related Open Source Projects (from upstream)

For server deployment on personal computers, refer to the following open-source projects:

- [xinnan-tech/xiaozhi-esp32-server](https://github.com/xinnan-tech/xiaozhi-esp32-server) Python server
- [joey-zhou/xiaozhi-esp32-server-java](https://github.com/joey-zhou/xiaozhi-esp32-server-java) Java server
- [AnimeAIChat/xiaozhi-server-go](https://github.com/AnimeAIChat/xiaozhi-server-go) Golang server
- [hackers365/xiaozhi-esp32-server-golang](https://github.com/hackers365/xiaozhi-esp32-server-golang) Golang server

Other client projects using the XiaoZhi communication protocol:

- [huangjunsen0406/py-xiaozhi](https://github.com/huangjunsen0406/py-xiaozhi) Python client
- [TOM88812/xiaozhi-android-client](https://github.com/TOM88812/xiaozhi-android-client) Android client
- [100askTeam/xiaozhi-linux](http://github.com/100askTeam/xiaozhi-linux) Linux client by 100ask
- [78/xiaozhi-sf32](https://github.com/78/xiaozhi-sf32) Bluetooth chip firmware by Sichuan
- [QuecPython/solution-xiaozhiAI](https://github.com/QuecPython/solution-xiaozhiAI) QuecPython firmware by Quectel

### About the Upstream Project

An open-source ESP32 project by 78, released under the MIT license. Ideas and suggestions are welcome via upstream Issues, [Discord](https://discord.gg/C759fGMBcZ), or QQ group: 1095994019.
