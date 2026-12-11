import { execFile, spawn } from "node:child_process";
import type { ChildProcess } from "node:child_process";
import { createHash } from "node:crypto";
import { access, copyFile, mkdir, mkdtemp, readFile, rename, rm } from "node:fs/promises";
import { hostname } from "node:os";
import { createServer } from "node:net";
import type { Server, Socket } from "node:net";
import { join } from "node:path";
import { createInterface } from "node:readline";
import { fileURLToPath } from "node:url";
import { promisify } from "node:util";
import type { DockSessionsSnapshots } from "./dock-sessions.ts";
import { threadIdPattern } from "./dock-sessions.ts";

const run = promisify(execFile);
const nativeSource = fileURLToPath(new URL("../bluetooth/", import.meta.url));
const helperExecutable = "SquireBluetooth";
const helperBundle = `${helperExecutable}.app`;
const buildRoot = fileURLToPath(new URL("../dist/dock-bluetooth/", import.meta.url));
const nativeStatuses = ["scanning", "connecting", "connected", "unauthorized", "poweredOff", "unavailable"] as const;
type NativeStatus = typeof nativeStatuses[number];

export type DockBluetoothState = {
  status: NativeStatus | "starting" | "disabled";
  hostname: string;
  deviceName: string;
  detail?: string;
};

async function buildConnector(signal: AbortSignal): Promise<string> {
  const plist = join(nativeSource, "Info.plist");
  const sources = [join(nativeSource, "DockConnector.swift"), join(nativeSource, "main.swift")];
  const hash = createHash("sha256").update(process.arch);
  for (const path of [plist, ...sources]) hash.update(await readFile(path));
  const version = hash.digest("hex");
  const directory = join(buildRoot, version);
  const bundle = join(directory, helperBundle);
  const executable = join(bundle, "Contents", "MacOS", helperExecutable);
  try {
    await access(executable);
    return bundle;
  } catch {
    await mkdir(buildRoot, { recursive: true });
  }

  const staging = await mkdtemp(join(buildRoot, "build-"));
  try {
    const app = join(staging, helperBundle);
    const contents = join(app, "Contents");
    const binDirectory = join(contents, "MacOS");
    await mkdir(binDirectory, { recursive: true });
    await copyFile(plist, join(contents, "Info.plist"));
    await run("xcrun", [
      "swiftc", ...sources, "-Xlinker", "-sectcreate", "-Xlinker", "__TEXT",
      "-Xlinker", "__info_plist", "-Xlinker", plist, "-o", join(binDirectory, helperExecutable),
    ], { signal });
    await run("codesign", ["--force", "--sign", "-", app], { signal });
    signal.throwIfAborted();
    try {
      await rename(staging, directory);
    } catch (error) {
      // 另一份 Server 可能已编译并安装了同版本连接器。
      if (!(error instanceof Error) || !("code" in error) ||
          (error.code !== "EEXIST" && error.code !== "ENOTEMPTY")) throw error;
      await access(executable);
    }
    return bundle;
  } finally {
    await rm(staging, { recursive: true, force: true });
  }
}

export function createDockBluetooth(onChange: (state: DockBluetoothState) => void,
                                    onLocate: (threadId: string) => Promise<number>) {
  const host = hostname();
  const deviceName = host.replace(/[^\x20-\x7e]/g, "-").slice(0, 24) || "host";
  const disabled = process.env.DOCK_BLUETOOTH === "0";
  let state: DockBluetoothState = {
    hostname: host,
    deviceName,
    status: disabled ? "disabled" : process.platform === "darwin" ? "starting" : "unavailable",
  };
  let child: ChildProcess | undefined;
  let controlServer: Server | undefined;
  let controlDirectory: string | undefined;
  let connection: Socket | undefined;
  let retry: ReturnType<typeof setTimeout> | undefined;
  let snapshot: DockSessionsSnapshots | undefined;
  let snapshotSent: DockSessionsSnapshots | undefined;
  let focus: string | undefined;
  let focusSent: string | undefined;
  const lifetime = new AbortController();

  function update(status: DockBluetoothState["status"], detail?: string): void {
    if (state.status === status && state.detail === detail) return;
    state = { hostname: host, deviceName, status, detail };
    onChange(state);
  }

  function sendSnapshot(): void {
    if (!connection || connection.destroyed || connection.writableNeedDrain || !snapshot ||
        snapshot === snapshotSent) return;
    snapshotSent = snapshot;
    connection.write(JSON.stringify({ snapshot: snapshot.snapshot.toString("base64"),
      locateSnapshot: snapshot.locateSnapshot.toString("base64"),
      datedSnapshot: snapshot.datedSnapshot.toString("base64") }) + "\n");
  }

  function sendUpdates(): void {
    sendSnapshot();
    if (!connection || connection.destroyed || connection.writableNeedDrain ||
        focus === undefined || focus === focusSent) return;
    focusSent = focus;
    connection.write(JSON.stringify({ focus }) + "\n");
  }

  function monitor(socket: Socket): void {
    socket.on("error", () => socket.destroy());
    if (connection || lifetime.signal.aborted) {
      socket.destroy();
      return;
    }
    connection = socket;
    snapshotSent = undefined;
    focusSent = undefined;
    socket.on("drain", sendUpdates);
    sendUpdates();
    socket.once("close", () => { connection = undefined; });
    const lines = createInterface({ input: socket });
    let locating = false;
    lines.on("line", (line: string) => {
      try {
        const { status, detail, locate } = JSON.parse(line);
        if (nativeStatuses.includes(status) && typeof detail === "string") update(status, detail);
        if (typeof locate !== "string" || !/^[0-9a-f]{32}$/.test(locate) || locating) return;
        const threadId = locate.replace(/^(........)(....)(....)(....)(............)$/, "$1-$2-$3-$4-$5");
        locating = true;
        void Promise.resolve().then(() => onLocate(threadId)).catch(() => 2).then((result) => {
          locating = false;
          if (!socket.destroyed) socket.write(JSON.stringify({ locate, result: String(result) }) + "\n");
        });
      } catch {
        // 忽略连接器发送的无效状态。
      }
    });
  }

  function launch(bundle: string, socketPath: string): void {
    if (lifetime.signal.aborted) return;
    // 经由 LaunchServices 启动，让 macOS 为连接器显示蓝牙授权提示。
    const connector = spawn("/usr/bin/open", ["-n", "-W", bundle, "--args", deviceName, socketPath], {
      stdio: "inherit",
    });
    child = connector;
    connector.on("error", (error) => update("unavailable", error.message));
    connector.once("close", (code, signal) => {
      child = undefined;
      if (lifetime.signal.aborted) return;
      update("unavailable", `Bluetooth helper stopped (${signal ?? code}). Retrying.`);
      retry = setTimeout(() => launch(bundle, socketPath), 5000);
    });
  }

  async function prepare(): Promise<void> {
    const bundle = await buildConnector(lifetime.signal);
    const directory = await mkdtemp("/tmp/squire-ble-");
    if (lifetime.signal.aborted) {
      await rm(directory, { recursive: true, force: true });
      return;
    }
    controlDirectory = directory;
    const socketPath = join(directory, "status");
    const server = createServer(monitor);
    controlServer = server;
    await new Promise<void>((resolve, reject) => {
      server.once("error", reject);
      server.listen(socketPath, resolve);
    });
    launch(bundle, socketPath);
  }

  function closeControl(): void {
    connection?.destroy();
    controlServer?.close();
    if (controlDirectory) void rm(controlDirectory, { recursive: true, force: true });
  }

  return {
    getState: () => state,
    setSessions(data: DockSessionsSnapshots) {
      if (snapshot?.snapshot.equals(data.snapshot) && snapshot.locateSnapshot.equals(data.locateSnapshot) &&
          snapshot.datedSnapshot.equals(data.datedSnapshot)) return;
      snapshot = data;
      sendSnapshot();
    },
    setFocus(threadId: string | null) {
      const id = threadId && threadIdPattern.test(threadId)
        ? Buffer.from(threadId.replaceAll("-", ""), "hex") : Buffer.alloc(16);
      focus = id.toString("base64");
      sendUpdates();
    },
    start() {
      if (state.status !== "starting") return;
      void prepare().catch((error: unknown) => {
        if (lifetime.signal.aborted) return;
        closeControl();
        const detail = error instanceof Error ? error.message : String(error);
        console.error("不能启动 dock 蓝牙连接器", detail);
        update("unavailable", "Could not build the Bluetooth helper. Check the server log.");
      });
    },
    stop() {
      lifetime.abort();
      clearTimeout(retry);
      closeControl();
      child?.kill();
    },
  };
}
