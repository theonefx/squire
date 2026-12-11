const notification = JSON.parse(process.argv[2] ?? "null");
if (notification?.type !== "agent-turn-complete") process.exit(0);

const port = process.env.SQUIRE_PORT ?? process.env.ASSISTANT_PORT ?? "3000";
const response = await fetch(`http://127.0.0.1:${port}/codex/notify`, {
  method: "POST",
  headers: { "Content-Type": "application/json" },
  body: JSON.stringify({
    type: notification.type,
    "thread-id": notification["thread-id"],
    "turn-id": notification["turn-id"],
  }),
  signal: AbortSignal.timeout(3000),
});

if (!response.ok) throw new Error(`Squire Server 返回 HTTP ${response.status}`);
