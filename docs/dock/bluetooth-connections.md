# dock 蓝牙配对

ESP32-S3 使用 NimBLE，担任 BLE Peripheral 和 GATT Server。电脑通过 BLE Central 和 GATT Client 直接连接 dock，macOS 连接工具使用 Core Bluetooth。固件启动时初始化蓝牙服务。当前 Brookesia Phone 桌面在 `Squire Dock → Bluetooth connection` 提供配对按钮、连接数、绑定列表和配对码。退出应用后已建立的连接继续运行。

## 配对与重连

- 点页面顶部的 `Pair a device`，dock 开启新设备配对。电脑端发现 `Squire Dock` 并发起连接，首次连接时输入 dock 显示的六位数字。新增一个绑定后或满 60 秒时关闭配对窗口，添加下一台设备时再次点按钮。
- 打开 `Squire Dock` 后，dock 在有空闲连接名额时允许已配对的电脑自动重连。电脑需要开启蓝牙并运行 Squire Server 的连接器。退出 App 后停止自动重连，已建立的连接继续工作。
- 配对使用 LE Secure Connections 和口令验证。dock 将绑定密钥保存在 NVS，电脑由系统管理本机的绑定记录，重连时沿用原密钥。
- 当前固件按 ESP32-S3 的 NimBLE 配置预留九条并发连接和一条广播活动，最多保存十六条绑定。页面连接数只统计已认证加密的连接，绑定列表可滚动，显示 `Online` 或 `Offline`。

## 忘记设备

在线连接状态保存在运行内存。配对密钥由 NimBLE 持久化到 ESP32-S3 的 `nvs` 分区，命名空间为 `nimble_bond`。电脑提交的显示名保存在同一分区的 `dock_ble` 命名空间，以 BLE 绑定身份作为键。

在 `Paired devices` 列表点对应行的 `Forget` 并确认，可断开该设备并清除 dock 保存的密钥及显示名。重新配对时，如果电脑还保留旧绑定，先在电脑端移除该 Dock 的旧记录。

## GATT 接口

服务 UUID 为 `82B30452-1206-4E2B-9CE5-83CBF4A320F3`，包含在广播里。设备名称 `Squire Dock` 随扫描响应发送。

电脑显示名特征 UUID 为 `C41539DC-28EA-4C19-A87F-51DEBB82451E`。通过已认证的加密连接读写，写入时使用带响应的 GATT Write。值为 1–24 字节可打印 ASCII，例如 `Mac mini`，无结尾 NUL。每台 Mac 只能读写自己的名字，dock 按绑定身份保存。

运行在 Mac 上的 Squire Server 通过服务 UUID 自动发现 dock。连接器写入当前主机名，以符合显示名特征的长度和字符限制。Server 的网页和 SSE `dock-bluetooth` 事件显示正在扫描、连接中或已连接等状态。

### 会话快照

会话快照特征 UUID 为 `4B6C853C-DA0A-42C4-8209-92039F57D276`，要求已认证的加密连接及带响应的写入。首帧为 `01 01 <快照字节数 u16 LE>`，其中第二个字节是协议版本。后续每帧为 `02 <分片>`，按顺序发送，每帧等待回执。

快照头为总会话数和未读总数，各为小端 `u16`，随后是单字节行数，最多 32 行。每行依次为单字节运行状态、单字节已读状态、单字节标题长度、5 字节的 `HH:mm` 或 `--:--`、最多 96 字节 UTF-8 标题。运行状态 0/1/2 分别表示空闲、活动、错误。已读状态 0/1/2 分别表示未知、已读、未读。

连接后，每台 Server 发送自己的全量快照。Server 合并短时间内的变化，并按未读优先、更新时间倒序重新生成快照。Dock 按连接分别接收和验证分片，一份完整快照只替换该 Server 的数据。

会话页合并所有已收到快照的在线 Server，并汇总会话数和未读数。未读优先，同组内按各 Server 原有的行序交错展示。每台 Server 最多发送 32 行。部分 Server 断开时，从列表移除对应会话。全部断开后保留最后显示的列表并标记为离线。

### 从 dock 定位 tmux

新版连接器订阅定位特征 `5D4EECDB-FC13-4F7D-93AB-4360C3B30962` 后改用快照版本 2。每行以 16 字节 Thread UUID 替换原来的 5 字节时间，UUID 按文本顺序编码，全零表示不可定位。旧版固件继续接收版本 1。

点击会话时，Dock 按来源连接和 Thread UUID 找到发布该会话的电脑，再通过 GATT indication 发送 16 字节 UUID。Server 把定位结果写回同一特征，格式为原 UUID 加一个字节，取值 0、1、2 分别表示已选中、找不到唯一匹配和执行失败。页脚短暂显示结果。请求及回执都经过已认证的 BLE 连接。

Server 在本机 tmux 中查找正在运行 Codex 的 pane，优先匹配当前状态栏里的完整 Thread ID，也支持匹配唯一的当前会话标题。它选择对应的 window 和 pane，必要时切换 tmux 客户端的 session。同一会话匹配到多个 pane、标题重复或当前没有可用标识时，保留当前位置。可在 Codex 的 `/statusline` 中打开 Thread ID 来精确定位。

蓝牙连接期间，Server 每 500 毫秒检查一次获得焦点的 tmux 客户端。当焦点会话变化时，通过特征 `ED3AA5EA-F8DA-4D2D-8CC7-FEC64DF652D6` 写入 16 字节 Thread UUID，全零表示没有可确定的焦点会话。Dock 按连接保存焦点，各 Server 只更新自己的高亮行。最近一次焦点变化的目标在视野外时，列表会滚动到该项。
