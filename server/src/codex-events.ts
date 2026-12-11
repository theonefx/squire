import { EventEmitter } from "node:events";

type TurnCompleted = { threadId: string; turnId: string };
type ThreadRead = { threadId: string; revision: string };
type Receipt = { unread: boolean; revision: string };
type Attention = { threadId: string; threadName: string | null };
type ThreadStatus = "notLoaded" | "idle" | "active" | "systemError";
export type ThreadState = Attention & {
  hasUnread: boolean | null;
  status: ThreadStatus | null;
  updatedAt: number | null;
  lastTurnCompletedAt: number | null;
  lastReadAt: number | null;
  lastStatusChangedAt: number | null;
};
type ThreadFields = Partial<Omit<ThreadState, "threadId">>;

export function record(value: unknown): Record<string, unknown> | undefined {
  if (value !== null && typeof value === "object" && !Array.isArray(value)) {
    return value as Record<string, unknown>;
  }
}

function parseReceipt(value: unknown): Receipt | undefined {
  const state = record(value);
  if (!state || typeof state.revision !== "string" || !state.revision) return;

  const position = record(state.firstUnread);
  if (state.firstUnread === null) return { unread: false, revision: state.revision };
  if (position?.type === "threadStart" ||
      (position?.type === "turn" && typeof position.turnId === "string")) {
    return { unread: true, revision: state.revision };
  }
}

function epochSeconds(value: unknown): number | null {
  return typeof value === "number" && Number.isFinite(value) && value >= 0 ? value * 1000 : null;
}

function parseStatus(value: unknown): ThreadStatus | undefined {
  const type = record(value)?.type;
  if (type === "notLoaded" || type === "idle" || type === "active" || type === "systemError") return type;
}

function latest(...values: (number | null)[]): number | null {
  const times = values.filter((value): value is number => value !== null);
  return times.length ? Math.max(...times) : null;
}

export class CodexEvents extends EventEmitter<{
  "turn-completed": [TurnCompleted];
  "thread-read": [ThreadRead];
  "thread-updated": [ThreadState];
  "attention-updated": [Attention];
  "attention-removed": [Attention];
}> {
  private completed = new Set<string>();
  private receipts = new Map<string, Receipt>();
  private threads = new Map<string, ThreadState>();
  private liveReadState = new Set<string>();
  private liveNames = new Set<string>();
  private liveStatuses = new Set<string>();

  listThreads(): ThreadState[] {
    return this.snapshotThreads().sort((a, b) => (b.updatedAt ?? -1) - (a.updatedAt ?? -1));
  }

  snapshotThreads(): ThreadState[] {
    return [...this.threads.values()];
  }

  listAttention(): Attention[] {
    return this.listThreads().filter((thread) => thread.hasUnread === true)
      .map(({ threadId, threadName }) => ({ threadId, threadName }));
  }

  setThreadName(threadId: string, threadName: string | null, at: number): void {
    this.liveNames.add(threadId);
    if (this.threads.get(threadId)?.threadName === threadName) return;
    this.updateThread(threadId, { threadName, updatedAt: at });
  }

  mergeMetadata(value: unknown): void {
    const thread = record(value);
    if (typeof thread?.id !== "string" || !thread.id) return;
    const fields = this.metadata(thread);
    if (fields.threadName !== undefined) this.liveNames.add(thread.id);
    if (this.liveStatuses.has(thread.id)) delete fields.status;
    this.updateThread(thread.id, fields);
  }

  seedThreads(data: unknown, readStates: unknown): void {
    const metadata = new Map<string, Record<string, unknown>>();
    for (const value of Array.isArray(data) ? data : []) {
      const thread = record(value);
      if (typeof thread?.id === "string" && thread.id) metadata.set(thread.id, thread);
    }
    const states = record(readStates) ?? {};
    for (const threadId of new Set([...metadata.keys(), ...Object.keys(states)])) {
      const fields = this.metadata(metadata.get(threadId));
      if (this.liveNames.has(threadId)) delete fields.threadName;
      if (this.liveStatuses.has(threadId)) delete fields.status;
      const receipt = parseReceipt(states[threadId]);
      // 快照可能比已收到的实时状态旧。只为尚无实时状态的会话补基线。
      if (receipt && !this.liveReadState.has(threadId) && !this.receipts.has(threadId)) {
        this.receipts.set(threadId, receipt);
        fields.hasUnread = receipt.unread;
      }
      this.updateThread(threadId, fields);
    }
  }

  private metadata(thread: Record<string, unknown> | undefined): ThreadFields {
    const fields: ThreadFields = { updatedAt: epochSeconds(thread?.updatedAt) };
    if (typeof thread?.name === "string" || thread?.name === null) fields.threadName = thread.name;
    const status = parseStatus(thread?.status);
    if (status !== undefined) fields.status = status;
    return fields;
  }

  private updateThread(threadId: string, fields: ThreadFields): void {
    const previous = this.threads.get(threadId);
    const thread: ThreadState = {
      threadId, threadName: null, hasUnread: null, status: null,
      lastTurnCompletedAt: null, lastReadAt: null, lastStatusChangedAt: null,
      ...previous, ...fields,
      updatedAt: latest(previous?.updatedAt ?? null, fields.updatedAt ?? null),
    };
    if (previous && (Object.keys(thread) as (keyof ThreadState)[])
      .every((field) => thread[field] === previous[field])) return;

    this.threads.set(threadId, thread);
    this.emit("thread-updated", thread);
    const attention = { threadId, threadName: thread.threadName };
    if (thread.hasUnread === true &&
        (previous?.hasUnread !== true || previous.threadName !== thread.threadName)) {
      this.emit("attention-updated", attention);
    } else if (previous?.hasUnread === true && thread.hasUnread === false) {
      this.emit("attention-removed", attention);
    }
  }

  acceptCliNotification(value: unknown): boolean {
    const notification = record(value);
    if (notification?.type !== "agent-turn-complete") return false;
    return this.completeTurn(notification["thread-id"], notification["turn-id"], Date.now());
  }

  acceptAppServerNotification(method: unknown, value: unknown, at: number):
    { threadId: string; readRevision?: string; readAt?: number } | undefined {
    const params = record(value);
    if (!params) return;

    if (method === "turn/completed") {
      this.acceptCompletedTurn(params.threadId, params.turn, at);
    }

    if ((method === "thread/status/changed" || method === "thread/closed") && typeof params.threadId === "string") {
      const status = method === "thread/closed" ? "notLoaded" : parseStatus(params.status);
      if (status) {
        this.liveStatuses.add(params.threadId);
        if (this.threads.get(params.threadId)?.status !== status) {
          this.updateThread(params.threadId, { status, updatedAt: at, lastStatusChangedAt: at });
        }
      }
    }

    if (method === "thread/readState/changed" && typeof params.threadId === "string") {
      const receipt = parseReceipt(params.readState);
      if (!receipt) return;

      const previous = this.receipts.get(params.threadId);
      if (previous?.revision === receipt.revision) return;
      this.receipts.set(params.threadId, receipt);
      this.liveReadState.add(params.threadId);
      const wasUnread = previous?.unread || this.threads.get(params.threadId)?.hasUnread === true;
      if (!receipt.unread && wasUnread) {
        return { threadId: params.threadId, readRevision: receipt.revision, readAt: at };
      }
      this.updateThread(params.threadId, { hasUnread: receipt.unread, updatedAt: at });
      return { threadId: params.threadId };
    }
  }

  acceptCompletedTurn(threadId: unknown, value: unknown, at = Date.now()): void {
    const turn = record(value);
    if (turn?.status !== "completed") return;
    const completedAt = epochSeconds(turn.completedAt);
    this.completeTurn(threadId, turn.id, completedAt ?? at, completedAt !== null);
  }

  publishThreadRead(threadId: string, revision: string, at: number): void {
    const current = this.receipts.get(threadId);
    if (current?.revision === revision && !current.unread) {
      this.updateThread(threadId, { hasUnread: false, updatedAt: at, lastReadAt: at });
      this.emit("thread-read", { threadId, revision });
    }
  }

  resetReadStates(): void {
    this.receipts.clear();
    this.liveReadState.clear();
    this.liveNames.clear();
    this.liveStatuses.clear();
  }

  private completeTurn(threadId: unknown, turnId: unknown, at: number, wholeSeconds = false): boolean {
    if (typeof threadId !== "string" || !threadId || typeof turnId !== "string" || !turnId) {
      return false;
    }
    const key = JSON.stringify([threadId, turnId]);
    if (this.completed.has(key)) return true;

    if (this.completed.size >= 2048) {
      const oldest = this.completed.values().next();
      if (!oldest.done) this.completed.delete(oldest.value);
    }
    this.completed.add(key);
    this.liveReadState.add(threadId);
    const previous = this.threads.get(threadId);
    const fields: ThreadFields = {
      lastTurnCompletedAt: latest(previous?.lastTurnCompletedAt ?? null, at),
      updatedAt: at,
    };
    // 历史回查可能晚到。已确认读过的更早回合只补时间，不重新标为未读。
    if (previous?.hasUnread !== false || previous.lastReadAt === null ||
        at + (wholeSeconds ? 999 : 0) >= previous.lastReadAt) {
      fields.hasUnread = true;
    }
    this.updateThread(threadId, fields);
    this.emit("turn-completed", { threadId, turnId });
    return true;
  }
}
