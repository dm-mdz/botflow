import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { readJsonFile } from './index.js';

export const delayUnref = (ms: number, onWake?: (fn: () => void) => void): Promise<void> =>
  new Promise<void>((r) => { onWake?.(r); const t = setTimeout(r, ms); t.unref?.(); });

const statSafe = (p: string): fs.Stats | null => { try { return fs.statSync(p); } catch { return null; } };
const isFile = (p: string): boolean => Boolean(statSafe(p)?.isFile());
const isExecFile = (p: string, isWin = process.platform === 'win32'): boolean => {
  if (isWin) return isFile(p);
  try { fs.accessSync(p, fs.constants.X_OK); return isFile(p); } catch { return false; }
};
export const isDir = (p: string): boolean => Boolean(statSafe(p)?.isDirectory());
const isValidDaoRoot = (p: string): boolean => isFile(path.join(p, 'ti', 'config.toml')) || (isFile(path.join(p, 'config.toml')) && isDir(path.join(p, 'src')));
const unquoteToml = (d?: string, s?: string): string => (d !== undefined ? d.replace(/\\\\/g, '\\').replace(/\\"/g, '"') : (s ?? ''));
const matchTomlVal = (line: string, key: string): string | undefined => {
  const m = new RegExp(`^${key}\\s*=\\s*(?:"((?:[^"\\\\]|\\\\.)*)"|'([^']*)')`).exec(line);
  return m ? unquoteToml(m[1], m[2]) : undefined;
};
const daoLocalDirs = (homeDir: string, env: NodeJS.ProcessEnv, includeWinAppData: boolean): string[] =>
  [env.DAO_LOCAL_DIR?.trim(), includeWinAppData && env.LOCALAPPDATA?.trim() ? path.join(env.LOCALAPPDATA.trim(), 'dao') : '', path.join(homeDir, '.dao-local')].filter((d): d is string => Boolean(d));

function extractDaoRootFromArgs(args: unknown): string | null {
  if (!Array.isArray(args)) return null;
  for (let i = 0; i < args.length; i += 1) {
    const cur = args[i];
    if (typeof cur !== 'string') continue;
    if (cur === '--root' && typeof args[i + 1] === 'string' && args[i + 1].trim()) return args[i + 1].trim();
    if (cur.startsWith('--root=') && cur.slice(7).trim()) return cur.slice(7).trim();
  }
  return null;
}
function parseCodexDaoToml(raw: string): { command?: string; root?: string } {
  const parseArr = (buf: string) => Array.from(buf.matchAll(/"((?:[^"\\]|\\.)*)"|'([^']*)'/g), (m) => unquoteToml(m[1], m[2]));
  let section = '', command: string | undefined, root: string | undefined, inArgs = false, argsBuf = '';
  for (const rawLine of raw.split(/\r?\n/)) {
    const line = rawLine.trim();
    if (!line || line.startsWith('#')) continue;
    if (!inArgs && line.startsWith('[') && line.endsWith(']')) { section = line.slice(1, -1).trim(); continue; }
    if (section === 'mcp_servers.dao') {
      if (inArgs) { argsBuf += ' ' + line; if (line.includes(']')) { inArgs = false; root ??= extractDaoRootFromArgs(parseArr(argsBuf)) ?? undefined; } continue; }
      command ??= matchTomlVal(line, 'command');
      const argsStart = /^args\s*=\s*(\[.*)$/.exec(line);
      if (argsStart) { argsBuf = argsStart[1]!; if (argsBuf.includes(']')) root ??= extractDaoRootFromArgs(parseArr(argsBuf)) ?? undefined; else inArgs = true; }
    } else if (section === 'mcp_servers.dao.env') {
      root ??= matchTomlVal(line, 'DAO_ROOT');
    }
  }
  return { command, root };
}
function discoverDaoHintsFromConfigs(homeDir: string, baseEnv: NodeJS.ProcessEnv, plat: NodeJS.Platform): { commands: string[]; roots: string[] } {
  const commands: string[] = [], roots: string[] = [];
  const pushRoot = (v?: string | null): void => { const t = v?.trim(); if (t && !roots.includes(t)) roots.push(t); };
  const pushCmd = (v?: string | null): void => { const t = v?.trim(); if (t && path.basename(t, '.exe').toLowerCase() === 'dao' && !commands.includes(t)) commands.push(t); };
  for (const dir of daoLocalDirs(homeDir, baseEnv, plat === 'win32')) {
    try { pushRoot(fs.readFileSync(path.join(dir, 'root'), 'utf8').split(/\r?\n/).find((l) => l.trim().length > 0)); } catch { /* optional */ }
  }
  for (const rel of [['.gemini', 'config', 'mcp_config.json'], ['.gemini', 'antigravity', 'mcp_config.json'], ['.gemini', 'settings.json'], ['.claude.json'], ['.cursor', 'mcp.json']]) {
    const parsed = readJsonFile<Record<string, unknown>>(path.join(homeDir, ...rel));
    const daoCfg = parsed?.mcpServers && typeof parsed.mcpServers === 'object' ? (parsed.mcpServers as Record<string, unknown>).dao : null;
    if (!daoCfg || typeof daoCfg !== 'object') continue;
    const rec = daoCfg as Record<string, unknown>, envObj = rec.env && typeof rec.env === 'object' ? (rec.env as Record<string, unknown>) : null;
    if (typeof envObj?.DAO_ROOT === 'string') pushRoot(envObj.DAO_ROOT);
    pushRoot(extractDaoRootFromArgs(rec.args));
    if (typeof rec.command === 'string') pushCmd(rec.command);
  }
  try {
    const parsedToml = parseCodexDaoToml(fs.readFileSync(path.join(homeDir, '.codex', 'config.toml'), 'utf8'));
    pushRoot(parsedToml.root); pushCmd(parsedToml.command);
  } catch { /* optional codex config */ }
  return { commands, roots };
}
export function resolveDaoRuntime(cmd: string, baseEnv: NodeJS.ProcessEnv = process.env, opts?: { homeDir?: string; platform?: NodeJS.Platform; volumesDir?: string }): { command: string; envPatch: Record<string, string> } {
  const plat = opts?.platform ?? process.platform, homeDir = opts?.homeDir ?? os.homedir(), volumesDir = opts?.volumesDir ?? '/Volumes', envPatch: Record<string, string> = {};
  if (path.basename(cmd, '.exe') !== 'dao') return { command: cmd, envPatch };
  let resolved = cmd;
  const macVols = plat === 'darwin' ? (() => { try { return fs.readdirSync(volumesDir); } catch { return []; } })() : [];
  const hints = discoverDaoHintsFromConfigs(homeDir, baseEnv, plat);
  if (!path.isAbsolute(cmd)) {
    const binName = plat === 'win32' ? 'dao.exe' : 'dao', pathDirs = (baseEnv.PATH ?? '').split(path.delimiter).filter(Boolean);
    const hit = [
      ...(baseEnv.DAO_BIN?.trim() ? [baseEnv.DAO_BIN.trim()] : []),
      ...pathDirs.map((d) => path.join(d, binName)),
      path.join(homeDir, '.local', 'bin', binName), path.join(homeDir, 'bin', binName),
      ...(plat === 'win32' && baseEnv.LOCALAPPDATA?.trim() ? [path.join(baseEnv.LOCALAPPDATA.trim(), 'dao', binName)] : []),
      ...hints.commands, '/opt/homebrew/bin/dao', '/usr/local/bin/dao',
      ...macVols.map((v) => path.join(volumesDir, v, 'Developer', 'bin', 'dao')),
    ].find((p) => isExecFile(p, plat === 'win32'));
    if (hit) { resolved = hit; const hitDir = path.dirname(hit); if (!pathDirs.includes(hitDir)) envPatch.PATH = [hitDir, ...pathDirs].join(path.delimiter); }
  }
  if (!baseEnv.DAO_ROOT?.trim()) {
    const conventionalRoots = [path.join(homeDir, 'Developer', 'Projects', 'dao'), ...macVols.map((v) => path.join(volumesDir, v, 'Developer', 'Projects', 'dao'))];
    const rootHit = [...hints.roots, ...conventionalRoots, path.join(homeDir, 'dao'), path.join(homeDir, 'Projects', 'dao')].find(isValidDaoRoot) ?? conventionalRoots.find(isDir);
    if (rootHit) envPatch.DAO_ROOT = rootHit;
  }
  return { command: resolved, envPatch };
}
export async function readDaoServeToken(port: number, homeDir?: string, timeoutMs = 3000, env: NodeJS.ProcessEnv = process.env): Promise<string | null> {
  if (!Number.isInteger(port) || port <= 0) return null;
  const file = `serve-${port}.json`, deadline = Date.now() + Math.max(0, timeoutMs);
  const dirs = homeDir
    ? [path.join(homeDir, '.dao-local')]
    : [...daoLocalDirs(os.homedir(), env, true), ...(env.USERPROFILE?.trim() ? [path.join(env.USERPROFILE.trim(), '.dao-local')] : []), path.join(os.tmpdir(), 'dao-local')];
  while (true) {
    for (const dir of dirs) {
      const obj = readJsonFile<Record<string, unknown>>(path.join(dir, file));
      if (!obj) continue;
      const roles = (obj.roles && typeof obj.roles === 'object' ? obj.roles : null) as Record<string, unknown> | null;
      const tok = [obj['用户'], roles?.['用户'], obj.token].find((v): v is string => typeof v === 'string' && Boolean(v.trim()));
      if (tok) return tok.trim();
    }
    const rem = deadline - Date.now();
    if (rem <= 0) return null;
    await delayUnref(Math.min(100, rem));
  }
}
