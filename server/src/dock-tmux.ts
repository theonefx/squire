import { execFile } from "node:child_process";
import { promisify } from "node:util";
import type { ThreadState } from "./codex-events.ts";
import { threadIdPattern } from "./dock-sessions.ts";

const run = promisify(execFile);
async function tmux(...args: string[]): Promise<string> {
  return (await run("tmux", args, { timeout: 2000, maxBuffer: 256 * 1024 })).stdout;
}

async function visibleThreadIds(pane: string): Promise<string[]> {
  const screen = await tmux("capture-pane", "-p", "-t", pane, "-S", "-8").catch(() => "");
  // 只查当前屏幕底部的状态栏字段。
  return screen.trimEnd().split("\n").slice(-5).flatMap((line) =>
    line.trim().split(/\s+[·|]\s+/u)
      .map((field) => field.replace(/^(?:Thread|Session)(?: ID)?:\s*/i, "").trim())
      .filter((field) => threadIdPattern.test(field)).map((field) => field.toLowerCase()));
}

function hasName(title: string, name: string): boolean {
  const currentTitle = title.replace(/^\[\s*!\s*\] Action Required \| /, "");
  return currentTitle === name || currentTitle.replace(/ \| [^|]*$/, "") === name;
}

function isOpen(thread: ThreadState): boolean {
  return thread.status !== null && thread.status !== "notLoaded";
}

async function listClients() {
  const output = await tmux("list-clients", "-F",
    "#{client_name}\t#{session_id}\t#{client_activity}\t#{client_flags}\t#{pane_id}\t#{pane_current_command}\t#{pane_title}");
  return output.trimEnd().split("\n").filter(Boolean).map((line) => {
    const [name, session, activity, flags, pane, command, ...title] = line.split("\t");
    return { name, session, activity: Number(activity), focused: flags?.split(",").includes("focused"),
      pane, command, title: title.join("\t") };
  }).sort((a, b) => Number(b.focused) - Number(a.focused) || b.activity - a.activity);
}

export async function focusedTmuxThread(threads: ThreadState[]): Promise<string | null> {
  try {
    const [client] = await listClients();
    if (!client?.focused || client.command !== "codex" || !/^%\d+$/.test(client.pane)) return null;
    const visible = await visibleThreadIds(client.pane);
    const matches = threads.filter((thread) => visible.length
      ? visible.includes(thread.threadId.toLowerCase())
      : thread.threadName && hasName(client.title, thread.threadName));
    return matches.length === 1 && isOpen(matches[0]) ? matches[0].threadId : null;
  } catch {
    return null;
  }
}

export type TmuxPaneAction = 0 | 1 | 2;
let detailPane: { threadId: string; pane: string } | undefined;

export async function locateTmuxThread(threadId: string, threads: ThreadState[],
                                      action: TmuxPaneAction = 0): Promise<number> {
  if (action === 2) {
    if (detailPane?.threadId !== threadId) return 0;
    const { pane } = detailPane;
    try {
      await tmux("if-shell", "-F", "-t", pane, "#{&&:#{pane_active},#{window_zoomed_flag}}",
        `resize-pane -Z -t ${pane}`);
      detailPane = undefined;
      return 0;
    } catch {
      return 2;
    }
  }
  const thread = threads.find((item) => item.threadId.toLowerCase() === threadId);
  if (!thread || !isOpen(thread)) return 1;
  try {
    const output = await tmux("list-panes", "-a", "-F",
      "#{pane_id}\t#{session_id}\t#{window_id}\t#{pane_current_command}\t#{pane_title}");
    const panes = output.trimEnd().split("\n").map((line) => {
      const [pane, session, window, command, ...title] = line.split("\t");
      return { pane, session, window, command, title: title.join("\t") };
    }).filter(({ pane, session, window, command }) =>
      /^%\d+$/.test(pane) && /^\$\d+$/.test(session) && /^@\d+$/.test(window) && command === "codex");

    const visible = await Promise.all(panes.map(({ pane }) => visibleThreadIds(pane)));
    const byId = panes.filter((_, i) => visible[i].includes(threadId));
    const name = thread.threadName;
    const uniqueName = name && threads.filter((item) => item.threadName === name).length === 1;
    const candidates = byId.length ? byId : uniqueName ? panes.filter(({ title }, i) =>
      visible[i].length === 0 && hasName(title, name)) : [];
    if (new Set(candidates.map(({ pane }) => pane)).size !== 1) return 1;

    const clients = await listClients();
    const client = clients.find((entry) => entry.focused) ??
      clients.find((entry) => candidates.some(({ session }) => session === entry.session)) ?? clients[0];
    const target = candidates.find(({ session }) => session === client?.session) ?? candidates[0];
    const switchSession = client && client.session !== target.session
      ? ["switch-client", "-c", client.name, "-t", target.session, ";"] : [];
    const select = ["select-pane", "-t", target.pane];
    if (action === 1) {
      select.push("-Z", ";", "if-shell", "-F", "-t", target.pane, "#{==:#{window_zoomed_flag},0}",
        `resize-pane -Z -t ${target.pane}`);
    }
    await tmux(...switchSession, "select-window", "-t", `${target.session}:${target.window}`, ";", ...select);
    if (action === 1) detailPane = { threadId, pane: target.pane };
    console.log(action === 1 ? "Dock 已最大化 tmux pane" : "Dock 已定位 tmux pane", target.pane);
    return 0;
  } catch {
    return 2;
  }
}
