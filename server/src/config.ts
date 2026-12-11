import { link, mkdir, mkdtemp, readFile, rm, writeFile } from "node:fs/promises";
import { homedir } from "node:os";
import { join } from "node:path";

export type SpeechRecognitionEngine = "auto" | "macos" | "off";
export type ActiveSpeechRecognitionEngine = Exclude<SpeechRecognitionEngine, "auto">;
type ServerConfig = { speechRecognition: { engine: SpeechRecognitionEngine } };

const defaults: ServerConfig = { speechRecognition: { engine: "auto" } };

function hasCode(error: unknown, code: string): boolean {
  return error instanceof Error && "code" in error && error.code === code;
}

function asObject(value: unknown): Record<string, unknown> | undefined {
  if (value !== null && typeof value === "object" && !Array.isArray(value)) {
    return value as Record<string, unknown>;
  }
}

export function resolveSpeechRecognitionEngine(engine: SpeechRecognitionEngine,
                                                platform = process.platform): ActiveSpeechRecognitionEngine {
  return engine === "auto" ? (platform === "darwin" ? "macos" : "off") : engine;
}

export async function loadServerConfig(home = homedir()): Promise<ServerConfig> {
  const directory = join(home, ".square");
  const path = join(directory, "config.json");
  let raw: string;
  try {
    raw = await readFile(path, "utf8");
  } catch (error) {
    if (!hasCode(error, "ENOENT")) throw error;
    await mkdir(directory, { recursive: true, mode: 0o700 });
    // 先写完整文件再发布。并发启动时保留先创建的配置。
    const staging = await mkdtemp(join(directory, ".config-"));
    try {
      const draft = join(staging, "config.json");
      await writeFile(draft, JSON.stringify(defaults, null, 2) + "\n", { mode: 0o600 });
      await link(draft, path).catch((error: unknown) => {
        if (!hasCode(error, "EEXIST")) throw error;
      });
    } finally {
      await rm(staging, { recursive: true, force: true });
    }
    raw = await readFile(path, "utf8");
  }

  let root: Record<string, unknown> | undefined;
  try {
    root = asObject(JSON.parse(raw));
  } catch {
    throw new Error(`配置文件 ${path} 不是有效的 JSON。`);
  }
  if (!root) throw new Error(`配置文件 ${path} 需要一个 JSON 对象。`);
  if (root.speechRecognition === undefined) return defaults;
  const speech = asObject(root.speechRecognition);
  if (!speech) throw new Error(`配置文件 ${path} 中的 speechRecognition 需要一个对象。`);
  const engine = speech.engine === undefined ? defaults.speechRecognition.engine : speech.engine;
  if (engine !== "auto" && engine !== "macos" && engine !== "off") {
    throw new Error(`配置文件 ${path} 中的 speechRecognition.engine 只能是 auto、macos 或 off。`);
  }
  return { speechRecognition: { engine } };
}
