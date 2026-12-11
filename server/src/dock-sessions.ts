import type { ThreadState } from "./codex-events.ts";

const maxRows = 32;
const maxTitleBytes = 96;
const timeFormat = new Intl.DateTimeFormat("en-GB", { hour: "2-digit", minute: "2-digit", hourCycle: "h23" });
export const threadIdPattern = /^[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}$/i;
export type DockSessionsSnapshots = { snapshot: Buffer; locateSnapshot: Buffer };

function titleBytes(thread: ThreadState): Buffer {
  const title = (thread.threadName?.trim() || thread.threadId).replace(/[\u0000-\u001f\u007f]/g, " ");
  let size = 0;
  let result = "";
  for (const character of title) {
    size += Buffer.byteLength(character);
    if (size > maxTitleBytes) break;
    result += character;
  }
  return Buffer.from(result);
}

export function encodeDockSessions(threads: ThreadState[]): DockSessionsSnapshots {
  const open = threads.filter((thread) => thread.status !== null && thread.status !== "notLoaded")
    .sort((a, b) => Number(b.hasUnread === true) - Number(a.hasUnread === true) ||
      (b.updatedAt ?? -1) - (a.updatedAt ?? -1));
  const rows = open.slice(0, maxRows);
  const header = Buffer.alloc(5);
  header.writeUInt16LE(Math.min(open.length, 0xffff));
  header.writeUInt16LE(Math.min(open.filter((thread) => thread.hasUnread === true).length, 0xffff), 2);
  header[4] = rows.length;
  const snapshot: Buffer[] = [header];
  const locateSnapshot: Buffer[] = [header];
  for (const thread of rows) {
    const status = thread.status === "active" ? 1 : thread.status === "systemError" ? 2 : 0;
    const unread = thread.hasUnread === null ? 0 : thread.hasUnread ? 2 : 1;
    const time = thread.updatedAt === null || !Number.isFinite(thread.updatedAt) || Math.abs(thread.updatedAt) > 8.64e15
      ? "--:--" : timeFormat.format(thread.updatedAt);
    const title = titleBytes(thread);
    const row = Buffer.from([status, unread, title.length]);
    const uuid = threadIdPattern.test(thread.threadId)
      ? Buffer.from(thread.threadId.replaceAll("-", ""), "hex") : Buffer.alloc(16);
    snapshot.push(row, Buffer.from(time, "ascii"), title);
    locateSnapshot.push(row, uuid, title);
  }
  return { snapshot: Buffer.concat(snapshot), locateSnapshot: Buffer.concat(locateSnapshot) };
}
