import { createServer } from "node:http";
import type { ServerResponse } from "node:http";
import { readFile } from "node:fs/promises";
import { startCodexAppServerListener } from "./codex-app-server.ts";
import type { CodexAppServerConnection } from "./codex-app-server.ts";
import { CodexEvents } from "./codex-events.ts";
import { loadServerConfig, resolveSpeechRecognitionEngine } from "./config.ts";
import { createDockBluetooth } from "./dock-bluetooth.ts";
import { encodeDockSessions } from "./dock-sessions.ts";
import { focusedTmuxThread, locateTmuxThread } from "./dock-tmux.ts";

const host = "0.0.0.0";
const port = Number(process.env.PORT ?? "3000");
const codexEvents = new CodexEvents();
const subscribers = new Map<ServerResponse, boolean>();
const dashboard = await readFile(new URL("../public/index.html", import.meta.url));
const config = await loadServerConfig();
const speechRecognition = resolveSpeechRecognitionEngine(config.speechRecognition.engine);
let codexConnection: CodexAppServerConnection | undefined;

function publish(type: string, payload: object): void {
  const frame = `event: ${type}\ndata: ${JSON.stringify(payload)}\n\n`;
  for (const [subscriber, threadsOnly] of subscribers) {
    if (threadsOnly && type !== "thread-updated" && type !== "dock-bluetooth") continue;
    if (!subscriber.write(frame)) subscriber.destroy();
  }
}

const dockBluetooth = createDockBluetooth((state) => publish("dock-bluetooth", state),
  (threadId, action) => locateTmuxThread(threadId, codexEvents.listThreads(), action),
  ({ pcm, sampleRate, token, timing }) => console.log("收到 Dock 录音", {
    token, audioMs: pcm.length * 1000 / (sampleRate * 2), ...timing,
  }), speechRecognition, async ({ threadId, token, text }) => {
    try {
      if (!codexConnection) throw new Error("请用 CODEX_APP_SERVER=1 启动 Server");
      const id = await codexConnection.queuePrompt(threadId, text);
      console.log(`Dock 语音已排队 [${token}] ${id}`);
    } catch (error) {
      console.warn(`Dock 语音未确认排队 [${token}]`, error instanceof Error ? error.message : error);
      throw error;
    }
  });
let dockSnapshotTimer: ReturnType<typeof setTimeout> | undefined;

codexEvents.on("turn-completed", (event) => {
  console.log("收到 Codex 回合完成事件");
  publish("turn-completed", event);
});
codexEvents.on("thread-read", (event) => {
  console.log("收到 Codex 会话已读事件");
  publish("thread-read", event);
});
codexEvents.on("attention-updated", (event) => publish("attention-updated", event));
codexEvents.on("attention-removed", (event) => publish("attention-removed", event));
codexEvents.on("thread-updated", (event) => {
  publish("thread-updated", event);
  dockSnapshotTimer ??= setTimeout(() => {
    dockSnapshotTimer = undefined;
    dockBluetooth.setSessions(encodeDockSessions(codexEvents.snapshotThreads()));
  }, 75);
});

const server = createServer(async (request, response) => {
  if (request.method === "GET" && request.url === "/") {
    response.writeHead(200, { "Content-Type": "text/html; charset=utf-8", "Cache-Control": "no-store" });
    response.end(dashboard);
    return;
  }

  if (request.method === "GET" && (request.url === "/events" || request.url === "/threads/events")) {
    const threadsOnly = request.url === "/threads/events";
    response.writeHead(200, {
      "Content-Type": "text/event-stream; charset=utf-8",
      "Cache-Control": "no-cache",
    });
    response.write(": connected\n\n");
    if (threadsOnly) {
      response.write(`event: threads-snapshot\ndata: ${JSON.stringify(codexEvents.listThreads())}\n\n`);
    }
    response.write(`event: dock-bluetooth\ndata: ${JSON.stringify(dockBluetooth.getState())}\n\n`);
    subscribers.set(response, threadsOnly);
    const heartbeat = setInterval(() => {
      if (!response.write(": heartbeat\n\n")) response.destroy();
    }, 20000);
    response.once("close", () => {
      clearInterval(heartbeat);
      subscribers.delete(response);
    });
    return;
  }

  response.setHeader("Content-Type", "application/json; charset=utf-8");

  if (request.method === "GET" && request.url === "/health") {
    response.end(JSON.stringify({ status: "ok" }));
    return;
  }

  if (request.method === "GET" && request.url === "/dock/bluetooth") {
    response.setHeader("Cache-Control", "no-store");
    response.end(JSON.stringify(dockBluetooth.getState()));
    return;
  }

  if (request.method === "GET" && request.url === "/attention") {
    response.setHeader("Cache-Control", "no-store");
    response.end(JSON.stringify(codexEvents.listAttention()));
    return;
  }

  if (request.method === "GET" && request.url === "/threads") {
    response.setHeader("Cache-Control", "no-store");
    response.end(JSON.stringify(codexEvents.listThreads()));
    return;
  }

  if (request.method === "POST" && request.url === "/codex/notify") {
    const chunks: Buffer[] = [];
    let size = 0;
    try {
      for await (const chunk of request.iterator({ destroyOnReturn: false })) {
        const bytes = Buffer.isBuffer(chunk) ? chunk : Buffer.from(chunk);
        size += bytes.length;
        if (size > 64 * 1024) {
          request.resume();
          response.statusCode = 413;
          response.end(JSON.stringify({ error: "payload_too_large" }));
          return;
        }
        chunks.push(bytes);
      }
      const notification: unknown = JSON.parse(Buffer.concat(chunks).toString("utf8"));
      if (codexEvents.acceptCliNotification(notification)) {
        response.statusCode = 204;
        response.end();
        return;
      }
    } catch {
      if (response.destroyed) return;
    }
    response.statusCode = 400;
    response.end(JSON.stringify({ error: "invalid_codex_notification" }));
    return;
  }

  response.statusCode = 404;
  response.end(JSON.stringify({ error: "not_found" }));
});

server.listen(port, host, () => {
  const address = server.address();
  if (address && typeof address === "object") {
    console.log(`Squire Server listening on http://${host}:${address.port}`);
  }

  dockBluetooth.setSessions(encodeDockSessions(codexEvents.snapshotThreads()));
  console.log("语音识别引擎", speechRecognition);
  dockBluetooth.start();
  let readingFocus = false;
  const focusTimer = setInterval(() => {
    if (readingFocus || dockBluetooth.getState().status !== "connected") return;
    readingFocus = true;
    void focusedTmuxThread(codexEvents.listThreads()).then((threadId) => dockBluetooth.setFocus(threadId))
      .finally(() => { readingFocus = false; });
  }, 500);
  codexConnection = process.env.CODEX_APP_SERVER === "1"
    ? startCodexAppServerListener(codexEvents, process.env.CODEX_APP_SERVER_SOCKET)
    : undefined;
  for (const signal of ["SIGINT", "SIGTERM"] as const) {
    process.once(signal, () => {
      codexConnection?.stop();
      clearTimeout(dockSnapshotTimer);
      clearInterval(focusTimer);
      dockBluetooth.stop();
      for (const subscriber of subscribers.keys()) subscriber.end();
      server.close();
    });
  }
});
