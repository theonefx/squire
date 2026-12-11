# Squire

Squire 是你的 AI Agent 工作助手。它把运行 Agent 的终端会话、工作状态和外部交互接起来，帮助你在多个任务之间跟踪进度、及时看到结果，并回到对应的工作现场。

项目的核心是**双向通信**。Agent 的状态和提醒可以送到外部设备，外部设备上的操作也可以回到本机工作环境。

## 当前支持

- **Codex 和 tmux**。Squire Server 接入 Codex App Server，跟踪会话状态、回合完成和未读变化，并与 tmux 的窗口和 pane 联动。
- **Squire Dock（ESP32-S3）**。Dock 通过蓝牙接收会话列表和未读提醒。点击会话可让 Server 切到对应的 tmux pane，在 tmux 中切换焦点也会同步到 Dock。
- **本地网页**。用浏览器实时查看会话列表和蓝牙连接状态。

## 后续方向

- 接入更多 AI Agent，让它们的会话状态和事件能够通过同一个 Server 展示。
- 接入即时通讯工具（IM），把完成提醒送到工作中常用的消息渠道，并支持从消息界面查询状态、回传操作。

## 快速开始

需要 Node.js 24 或更高版本，以及运行在本机的 Codex App Server。使用 Dock 定位 tmux pane 或同步焦点前，请在运行 tmux 的机器上[开启 `focus-events`](server/README.md#tmux-前置配置)。

从仓库根目录执行以下命令，再打开 `http://127.0.0.1:3000/` 查看会话。

```sh
cd server
npm ci
CODEX_APP_SERVER=1 npm run dev
```

服务默认监听所有网卡。请在可信网络中使用，以免会话数据被其他客户端读取。

## 仓库结构

- `server/` 负责 Agent 事件接入、会话状态、tmux 联动及蓝牙连接。 [Squire Server 开发与运行](server/README.md)
- `dock/` 包含 ESP32-S3 桌面终端的固件和界面。 [Dock 构建、烧录与配对](dock/README.md)
- `docs/` 存放各组件的需求、设计和通信协议。 [设计文档](docs/)
