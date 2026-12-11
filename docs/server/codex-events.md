# Codex 事件接入

Squire Server 在本机 上接收两种事件，并用 `threadId` 关联同一个会话。

| 内部事件 | 来源 | 数据 |
| --- | --- | --- |
| `turn-completed` | Codex CLI 的 `agent-turn-complete`，或 App Server 的直接通知及状态广播后的回合核对 | `threadId`、`turnId` |
| `thread-read` | App Server 的 `thread/readState/changed`，已知的 `firstUnread` 从非空变成 `null` | `threadId`、`revision` |

回合完成表示 Codex 结束了一轮处理。同一个会话可以继续，整项工作是否成功仍由实际结果判断。`revision` 是 Codex 返回的状态标识，只用于判断相等。

App Server 监听器通过本地 Unix 套接字上的 WebSocket 连接现有进程，初始化时开启 `experimentalApi`，并通过 `thread/list` 分页加载会话快照。服务在观察到未读变成已读时发出 `thread-read`。断线重连后会以该快照校准当前标记，离线期间的事件不会补发。客户端只有实际写入同一个 App Server 的已读状态，服务才会观察到已读变化。

Server 将语音转写关联到录音时的 Thread UUID，并回传给 Dock 预览。用户在 Dock 确认后，Server 消耗一次确认并通过同一连接调用 `thread/queue/add`。App Server 按队列调度已加载的空闲会话，运行中的会话在可用后继续。排队回执表示接收成功，回合开始和结束仍以 App Server 事件为准。超时或断线导致结果未知时，Server 记录状态，保留一次提交语义。

对于其他客户端的会话，服务收到状态广播后，用 `thread/turns/list` 查询回合元数据，并根据完成时间和 `completed` 状态确认新结果。查询使用 `itemsView: notLoaded`，省略对话内容。这个路径覆盖会广播已读状态的持久化会话。各 tmux pane 可以用 `codex --remote unix://` 连接同一个 App Server。

普通 Codex CLI 回合通知使用本地 `POST /codex/notify`，请求体为 `{"type":"agent-turn-complete","thread-id":"…","turn-id":"…"}`。成功接收和重复通知均返回 `204`，未知事件或无效数据返回 `400`，超过 64 KiB 返回 `413`。App Server 与 CLI 的完成事件按同一对会话、回合 ID 在进程内去重。状态和去重记录均存于内存。常规日志只记录收到的事件类型。

本地展示端可以通过 `GET /events` 订阅 SSE。帧的 `event` 字段是事件名，`data` 字段是该事件数据的 JSON。订阅只接收连接后的事件。

## 会话状态

`GET /threads` 返回会话快照，按 `updatedAt` 从新到旧排序。每条记录以 `threadId` 为键，包含 `threadName` 和以下独立字段：

| 字段 | 含义 |
| --- | --- |
| `hasUnread` | 当前有未读为 `true`，无未读为 `false`，尚未确认时为 `null`。 |
| `status` | Codex 的运行状态，包括 `active`、`idle`、`notLoaded`、`systemError`。未知时为 `null`。 |
| `updatedAt` | 会话元数据时间与已知事件时间中的最新值。 |
| `lastTurnCompletedAt` | 最近一轮完成时间。优先使用 Codex 报告的时间，否则记录服务收到通知的时间。 |
| `lastReadAt` | 最近一次观察到会话从未读变为已读的时间。 |
| `lastStatusChangedAt` | 最近一次观察到运行状态变化的时间。 |

时间字段使用 Unix 毫秒时间戳，未知为 `null`。已读状态和运行状态独立更新。例如，回合完成后会话可以是「空闲，有未读」，读过结果后可以再次进入「活动中，无未读」。启动时可从 Codex 恢复名称、更新时间、运行状态和当前未读标记。具体过渡时间从服务观察到相应事件时开始记录。

主页 `/` 订阅 `GET /threads/events`。连接和重连时先收到 `threads-snapshot`，后续收到携带完整单条记录的 `thread-updated`。展示端可以按 `threadId` 覆盖对应记录。

## 待关注列表

`GET /attention` 返回 `hasUnread: true` 的会话，例如 `[{"threadId":"…","threadName":"排查通知问题"}]`。

展示端可继续通过 `/events` 接收 `attention-updated` 和 `attention-removed`。两种事件都带 `threadId` 和 `threadName`。服务也通过 `thread/read` 回查会话元数据，Codex 没有提供名称时保留 `null`。

使用方式见 [server/README.md](../../server/README.md)。
