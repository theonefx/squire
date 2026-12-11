# Squire Server

这是个人助理的本地服务，使用 TypeScript 和 Node.js。入口是 `src/index.ts`，`GET /health` 返回 `{"status":"ok"}`。

需要 Node.js 24 或更高版本。从仓库根目录执行：

```sh
cd server
npm ci
npm run dev
```

服务默认监听 `0.0.0.0:3000`。本机可用 `curl http://127.0.0.1:3000/health` 验证。其他设备使用这台 Mac 的 IP 地址访问端口 `3000`。需要换端口时运行 `PORT=3001 npm run dev`。

在 `server/` 下，`npm run typecheck` 检查类型，`npm run build` 编译到 `dist/`，`npm start` 运行编译后的入口。

## tmux 前置配置

使用 Dock 定位 tmux pane 或同步焦点时，Squire 根据 tmux 客户端的 `focused` 标记判断当前焦点。在运行 tmux 的机器上，将下面一行加入 `~/.tmux.conf`。通过 SSH 使用 tmux 时，在 SSH 远端配置。

```tmux
set-option -s focus-events on
```

如果 tmux 已在运行，执行下面的命令应用设置。然后 detach 并重新 attach，让已有终端重新协商焦点事件。使用默认快捷键时，按 `Ctrl+b` 再按 `d` detach，随后运行 `tmux attach`。

```sh
tmux set-option -s focus-events on
```

确认设置和客户端状态。切换终端窗口或标签页时，支持焦点事件的终端应让对应客户端的 `focused` 标记随之变化。

```sh
tmux show-options -s focus-events
tmux list-clients -F '#{client_tty} #{client_flags}'
```

## 自动连接 Squire Dock

Server 在 macOS 上启动时会自动运行本机蓝牙连接器。首次启动或连接器源码更新时，需要 Xcode Command Line Tools 编译 Swift 组件。首次运行请在运行 Server 的 Mac 上允许 `Squire Server Bluetooth` 访问蓝牙。

在 dock 的 `Squire Dock → Bluetooth connection` 点 `Pair a device`。连接器持续扫描，发现服务广播即尝试连接。首次配对时，在 Mac 的系统提示中输入 dock 显示的六位数字。连接后将 Server 的主机名写到 dock 的设备列表。断开后会继续扫描。网页和 `GET /dock/bluetooth` 显示连接状态，设置 `DOCK_BLUETOOTH=0` 可停用连接器。协议见 [dock 蓝牙配对](../docs/dock/bluetooth-connections.md)。

连接后，Server 将当前开启的 Codex 会话推送到 dock 的 `Session status`，有变化时自动更新。用下文的 `CODEX_APP_SERVER=1` 启动，可接入共享 App Server 的实时会话。旧版 dock 固件需要升级才能接收会话快照。

## 配置语音识别

Server 启动时读取 `~/.square/config.json`。首次启动时会创建默认配置。

```json
{
  "speechRecognition": {
    "engine": "auto"
  }
}
```

- `auto` 在 macOS 上选择系统语音识别，其他平台关闭语音转写。
- `macos` 显式选择 macOS 26 的 SpeechTranscriber。需要 Xcode 26 Command Line Tools，首次转写会按需下载简体中文模型。
- `off` 关闭转写，Server 仍接收并确认 Dock 录音。

修改配置后重启 Server。启用 macOS 引擎时，在会话详情页按住 K3 录音并松手，Server 会在本地转写，并在终端打印 `Dock 语音转写 [录音标识] …`。支持预览的 Dock 显示转写文本，按 K3 确认，按 K2 取消。以 `CODEX_APP_SERVER=1` 启动时，确认的文本会作为用户消息排入录音时选中的 Codex 会话。共享 App Server 调度已加载的会话，CLI 可在同一会话中看到提示词和回复。

## 接收 Codex 事件

连接本机已运行的 Codex App Server，在 `server/` 下执行：

```sh
CODEX_APP_SERVER=1 npm run dev
```

如果 Codex 使用自定义套接字，可另外设置 `CODEX_APP_SERVER_SOCKET`。服务收到回合完成或会话已读事件时会在终端输出对应提示。未连接到同一个 App Server 的独立 CLI 会话，可以通过 `scripts/codex-notify.mjs` 转发回合完成通知。脚本默认向端口 `3000` 发送，可用 `SQUIRE_PORT` 覆盖。

在 tmux 新 pane 中使用 `codex --remote unix://`，可以让 Codex CLI 使用本机的共享 App Server。要在共享 App Server 上恢复已有会话，使用 `codex resume --remote unix:// <会话 ID>`。正在运行的会话继续使用它们启动时的连接方式。会话已读以 Codex 客户端实际写入的状态为准。

在浏览器打开 `http://127.0.0.1:3000/`，可实时查看 App Server 当前已加载的会话，包括空闲和活动中的会话。有未读的会话优先显示，同组按最后更新时间从新到旧排列。页面断线后会自动重连并同步当前列表。包含历史会话的完整快照可通过 `GET /threads` 查询。

展示程序可以订阅本地 SSE，或用下面的命令查看实时事件：

```sh
curl -N http://127.0.0.1:3000/events
```

当前待关注列表可用 `curl http://127.0.0.1:3000/attention` 查看。每个会话只有一项，包含 `threadId` 和 `threadName`。展示端可监听 `attention-updated`、`attention-removed` 增量更新列表。

无需修改 Codex 配置即可模拟一条完成事件。在 `server/` 下另开终端执行：

```sh
node scripts/codex-notify.mjs '{"type":"agent-turn-complete","thread-id":"demo-thread","turn-id":"demo-turn"}'
```

事件格式、已读判断和断线行为见 [Codex 事件接入](../docs/server/codex-events.md)。
