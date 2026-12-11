import { randomUUID } from "node:crypto";
import { connect as connectSocket } from "node:net";
import { homedir } from "node:os";
import { join } from "node:path";
import WebSocket from "ws";
import { CodexEvents, record } from "./codex-events.ts";

export type CodexAppServerConnection = {
  queuePrompt(threadId: string, text: string): Promise<string>;
  stop(): void;
};

export function startCodexAppServerListener(events: CodexEvents, socketPath?: string): CodexAppServerConnection {
  const path = socketPath ?? join(process.env.CODEX_HOME ?? join(homedir(), ".codex"),
    "app-server-control", "app-server-control.sock");
  const startedAt = Math.floor(Date.now() / 1000);
  let stopped = false;
  let retry: NodeJS.Timeout | undefined;
  let connection: WebSocket;
  let queuePrompt: CodexAppServerConnection["queuePrompt"];

  function connect(): WebSocket {
    events.resetReadStates();
    const ws = new WebSocket("ws://localhost/", {
      createConnection: () => connectSocket(path),
      handshakeTimeout: 5000,
    });
    const cursors = new Set<string>();
    type TurnLookup = { threadId: string; readRevision?: string; readAt?: number; cursors: Set<string> };
    const turnRequests = new Map<number, TurnLookup>();
    const nameRequests = new Map<number, string>();
    const queueRequests = new Map<number, {
      timer: ReturnType<typeof setTimeout>;
      resolve: (id: string) => void;
      reject: (error: Error) => void;
    }>();
    let nextId = 3;
    let ready = false;

    const send = (message: object) => ws.send(JSON.stringify(message));
    queuePrompt = (threadId, text) => {
      if (!ready || ws.readyState !== WebSocket.OPEN) {
        return Promise.reject(new Error("Codex App Server 未连接"));
      }
      const id = nextId++;
      return new Promise((resolve, reject) => {
        const timer = setTimeout(() => {
          queueRequests.delete(id);
          reject(new Error("排队结果未知，等待 App Server 回执超时"));
        }, 8000);
        queueRequests.set(id, { timer, resolve, reject });
        try {
          send({
            id, method: "thread/queue/add",
            params: { threadId, clientUserMessageId: randomUUID(), input: [{ type: "text", text }] },
          });
        } catch {
          clearTimeout(timer);
          queueRequests.delete(id);
          reject(new Error("无法发送排队请求"));
        }
      });
    };

    // 只读加载会话元数据及已读状态基线。
    const list = (cursor?: string) => send({
      id: 2,
      method: "thread/list",
      params: {
        cursor,
        limit: 50,
        useStateDbOnly: true,
        modelProviders: [],
        sourceKinds: ["cli", "vscode", "appServer", "exec"],
      },
    });

    function listTurns(lookup: TurnLookup, cursor?: string) {
      const id = nextId++;
      turnRequests.set(id, lookup);
      send({
        id,
        method: "thread/turns/list",
        params: { threadId: lookup.threadId, cursor, limit: 25, sortDirection: "desc", itemsView: "notLoaded" },
      });
    }

    function readName(threadId: string) {
      if (ws.readyState !== WebSocket.OPEN) return;
      for (const pendingThread of nameRequests.values()) {
        if (pendingThread === threadId) return;
      }
      const id = nextId++;
      nameRequests.set(id, threadId);
      send({ id, method: "thread/read", params: { threadId, includeTurns: false } });
    }

    const onTurnCompleted = ({ threadId }: { threadId: string }) => readName(threadId);

    // 连接错误由 close 统一处理，避免重复重连。
    ws.on("error", () => {});
    ws.once("close", () => {
      ready = false;
      for (const request of queueRequests.values()) {
        clearTimeout(request.timer);
        request.reject(new Error("排队结果未知，App Server 连接断开"));
      }
      queueRequests.clear();
      events.off("turn-completed", onTurnCompleted);
      if (!stopped) {
        console.warn("Codex App Server 未连接，5 秒后重试");
        retry = setTimeout(() => { connection = connect(); }, 5000);
      }
    });

    ws.on("message", (data) => {
      let message: Record<string, unknown> | undefined;
      try {
        message = record(JSON.parse(data.toString()));
      } catch {
        return;
      }
      if (!message) return;

      if (message.id === 1) {
        if (!record(message.result)) {
          console.warn("Codex App Server 初始化失败");
          ws.close();
          return;
        }
        ready = true;
        send({ method: "initialized" });
        events.on("turn-completed", onTurnCompleted);
        for (const { threadId } of events.listAttention()) readName(threadId);
        list();
        console.log("已连接 Codex App Server");
      } else if (message.id === 2) {
        const result = record(message.result);
        if (!result || !("readStates" in result) || result.readStates === null) {
          console.warn("Codex 未提供已读状态基线，将根据后续收到的状态变化判断");
        }
        events.seedThreads(result?.data, result?.readStates);
        const cursor = result?.nextCursor;
        if (typeof cursor === "string" && !cursors.has(cursor)) {
          cursors.add(cursor);
          list(cursor);
        }
      } else if (typeof message.id === "number") {
        const queued = queueRequests.get(message.id);
        if (queued) {
          queueRequests.delete(message.id);
          clearTimeout(queued.timer);
          const id = record(record(message.result)?.queuedSubmission)?.id;
          const code = record(message.error)?.code;
          if (typeof id === "string" && id) queued.resolve(id);
          else if (typeof code === "number") queued.reject(new Error(`App Server 拒绝排队（${code}）`));
          else queued.reject(new Error("App Server 未返回排队回执"));
          return;
        }
        const nameThread = nameRequests.get(message.id);
        if (nameThread !== undefined) {
          nameRequests.delete(message.id);
          const thread = record(record(message.result)?.thread);
          if (thread?.id === nameThread) events.mergeMetadata(thread);
          return;
        }
        const request = turnRequests.get(message.id);
        if (!request) return;
        turnRequests.delete(message.id);
        const result = record(message.result);
        let reachedHistory = false;
        for (const value of Array.isArray(result?.data) ? result.data : []) {
          const turn = record(value);
          if (typeof turn?.completedAt !== "number") continue;
          if (turn.completedAt < startedAt) {
            reachedHistory = true;
          } else {
            events.acceptCompletedTurn(request.threadId, turn);
          }
        }
        const cursor = result?.nextCursor;
        if (!reachedHistory && typeof cursor === "string" && !request.cursors.has(cursor)) {
          request.cursors.add(cursor);
          listTurns(request, cursor);
        } else if (request.readRevision !== undefined && request.readAt !== undefined) {
          // 同一批回合完成事件先于已读事件发布，避免展示端重新显示已读提醒。
          events.publishThreadRead(request.threadId, request.readRevision, request.readAt);
        }
      } else if (ready && message.id === undefined) {
        const at = typeof message.emittedAtMs === "number" && Number.isFinite(message.emittedAtMs)
          ? message.emittedAtMs : Date.now();
        if (message.method === "thread/started") {
          events.mergeMetadata(record(message.params)?.thread);
        }
        if (message.method === "thread/name/updated") {
          const params = record(message.params);
          if (typeof params?.threadId === "string") {
            for (const [id, threadId] of nameRequests) {
              if (threadId === params.threadId) nameRequests.delete(id);
            }
            events.setThreadName(params.threadId, typeof params.threadName === "string" ? params.threadName : null, at);
          }
        }
        // 状态广播也覆盖其他客户端的会话。用历史确认新结果，避免把标记未读当成回合完成。
        const change = events.acceptAppServerNotification(message.method, message.params, at);
        if (change) {
          listTurns({ ...change, cursors: new Set() });
          readName(change.threadId);
        }
      }
    });

    ws.once("open", () => send({
      id: 1,
      method: "initialize",
      params: {
        clientInfo: { name: "squire-server", title: "Squire Server", version: "0.1.0" },
        capabilities: { experimentalApi: true, requestAttestation: false },
      },
    }));
    return ws;
  }

  connection = connect();
  return {
    queuePrompt: (threadId, text) => queuePrompt(threadId, text),
    stop() {
      stopped = true;
      clearTimeout(retry);
      connection.terminate();
    },
  };
}
