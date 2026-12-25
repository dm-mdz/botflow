import fs from 'node:fs';
import path from 'node:path';
import { readJsonFile } from './index.js';
import type { PluginHost, PluginManifest, PluginMode, PluginPortMode, PluginRuntimeSpec } from './plugin-host.js';

export const PLUGIN_CONFIG_FILE = 'plugin-config.json';
interface PluginConfigDisk { version: 1; enabled: Record<string, boolean>; }
export interface DiscoverPluginsOptions { readonly resourcesDir: string; readonly dataDir: string; readonly extraDirs?: readonly string[]; }
const trimStr = (v: unknown): string => (typeof v === 'string' ? v.trim() : '');
const strArr = (v: unknown): string[] | undefined => (Array.isArray(v) ? v.map(String) : undefined);

export function loadPluginEnabledConfig(dataDir: string): Record<string, boolean> {
  const parsed = readJsonFile<Partial<PluginConfigDisk>>(path.join(dataDir, PLUGIN_CONFIG_FILE));
  const out: Record<string, boolean> = {};
  for (const [k, v] of Object.entries(parsed?.enabled ?? {})) if (typeof v === 'boolean') out[k] = v;
  return out;
}
export function savePluginEnabledConfig(dataDir: string, enabled: Record<string, boolean>): void {
  const filePath = path.join(dataDir, PLUGIN_CONFIG_FILE), tmpPath = `${filePath}.${process.pid}.${Date.now()}.tmp`;
  fs.mkdirSync(path.dirname(filePath), { recursive: true });
  fs.writeFileSync(tmpPath, `${JSON.stringify({ version: 1, enabled } satisfies PluginConfigDisk, null, 2)}\n`, { encoding: 'utf8', mode: 0o600 });
  fs.renameSync(tmpPath, filePath);
}
function readManifestFile(pluginDir: string): Record<string, unknown> | null {
  for (const name of ['manifest.json', 'plugin.json']) {
    const obj = readJsonFile<unknown>(path.join(pluginDir, name));
    if (obj && typeof obj === 'object' && !Array.isArray(obj)) return obj as Record<string, unknown>;
  }
  return null;
}
function parseRuntime(raw: unknown): PluginRuntimeSpec | undefined {
  if (!raw || typeof raw !== 'object' || Array.isArray(raw)) return undefined;
  const r = raw as Record<string, unknown>, command = trimStr(r.command), cwd = trimStr(r.cwd), args = strArr(r.args);
  return command ? { command, ...(args ? { args } : {}), ...(cwd ? { cwd } : {}) } : undefined;
}
export function discoverAndLoadPlugins(host: PluginHost, opts: DiscoverPluginsOptions): number {
  const persisted = loadPluginEnabledConfig(opts.dataDir), seenDirs = new Set<string>(), seenIds = new Set<string>();
  const candidates = [
    ...[path.join(opts.resourcesDir, 'plugins'), path.resolve(opts.resourcesDir, '..', 'plugins'), path.resolve(opts.resourcesDir, '..', '..', 'plugins'), ...(opts.extraDirs ?? [])].map((d) => ({ dir: path.resolve(d), builtin: true })),
    { dir: path.resolve(opts.dataDir, 'plugins'), builtin: false },
  ];
  let loaded = 0;
  for (const { dir, builtin } of candidates) {
    if (seenDirs.has(dir) || !fs.existsSync(dir)) continue;
    seenDirs.add(dir);
    let entries: fs.Dirent[];
    try { entries = fs.readdirSync(dir, { withFileTypes: true }); } catch { continue; }
    for (const ent of entries) {
      if (!ent.isDirectory()) continue;
      const pluginDir = path.join(dir, ent.name), raw = readManifestFile(pluginDir), id = trimStr(raw?.id);
      if (!raw || !id || seenIds.has(id) || !(builtin ? raw.trusted !== false : raw.trusted === true)) continue;
      const mode: PluginMode | undefined = raw.mode === 'loopback' || raw.mode === 'static' ? raw.mode : undefined;
      const portMode: PluginPortMode | undefined = raw.portMode === 'dynamic' || raw.portMode === 'fixed' ? raw.portMode : undefined;
      const runtime = parseRuntime(raw.runtime), icon = trimStr(raw.icon), healthPath = trimStr(raw.healthPath);
      const perms = strArr(raw.permissions), origins = strArr(raw.allowedOrigins), lArgs = strArr(raw.loopbackArgs);
      const manifest: PluginManifest = {
        id, name: trimStr(raw.name) || id, version: trimStr(raw.version) || '1.0.0', rootDir: pluginDir, entry: trimStr(raw.entry) || 'index.html',
        trusted: true, enabled: id in persisted ? persisted[id] : raw.enabled !== false,
        ...(typeof raw.schemaVersion === 'number' ? { schemaVersion: raw.schemaVersion } : {}), ...(typeof raw.description === 'string' ? { description: raw.description } : {}),
        ...(icon ? { icon } : {}), ...(mode ? { mode } : {}), ...(portMode ? { portMode } : {}), ...(runtime ? { runtime } : {}), ...(healthPath ? { healthPath } : {}),
        ...(perms ? { permissions: perms } : {}), ...(origins ? { allowedOrigins: origins } : {}),
        ...(typeof raw.csp === 'string' ? { csp: raw.csp } : {}), ...(typeof raw.loopbackCommand === 'string' ? { loopbackCommand: raw.loopbackCommand } : {}),
        ...(lArgs ? { loopbackArgs: lArgs } : {}),
        ...(typeof raw.loopbackPort === 'number' && Number.isInteger(raw.loopbackPort) && raw.loopbackPort > 0 && raw.loopbackPort <= 65535 ? { loopbackPort: raw.loopbackPort } : {}),
      };
      try { host.registerManifest(manifest); seenIds.add(id); loaded += 1; } catch { /* reject unsafe manifest */ }
    }
  }
  return loaded;
}
