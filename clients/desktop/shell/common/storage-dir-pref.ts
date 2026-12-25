import fs from 'node:fs';
import path from 'node:path';
import { CTRL_CHAR_RE, readJsonFile, WIN_DRIVE_RE, type ThemeMode } from './index.js';

export const STORAGE_DIR_PREF_FILE = 'storage-dir.json', THEME_PREF_FILE = 'theme-pref.json';
export interface StorageDirInfo { readonly currentDir: string; readonly defaultDir: string; readonly isCustom: boolean; readonly configuredDataDir?: string | null; readonly pendingRestart?: boolean; }

const normalizeForCompare = (target: string, platform: NodeJS.Platform): string => {
  const resolved = path.resolve(target).replace(/[\\/]+$/, '');
  return platform === 'win32' ? resolved.toLowerCase() : resolved;
};
export function validateStorageDirCandidate(rawDir: string, userDataDir: string, platform: NodeJS.Platform = process.platform): string | null {
  const trimmed = rawDir.trim();
  if (!trimmed || trimmed.length > 1024 || CTRL_CHAR_RE.test(trimmed) || trimmed.startsWith('\\\\') || trimmed.startsWith('//')) return null;
  if (/(^|[\\/])\.\.([\\/]|$)/.test(trimmed) || /%2e%2e/i.test(trimmed)) return null;
  if (!(platform === 'win32' ? WIN_DRIVE_RE.test(trimmed) : trimmed.startsWith('/'))) return null;
  const resolved = path.resolve(trimmed);
  return normalizeForCompare(resolved, platform) === normalizeForCompare(userDataDir, platform) ? null : resolved;
}
export function readStorageDirPref(userDataDir: string, platform: NodeJS.Platform = process.platform): string | null {
  const parsed = readJsonFile<{ dataDir?: unknown }>(path.join(path.resolve(userDataDir), STORAGE_DIR_PREF_FILE));
  return typeof parsed?.dataDir === 'string' ? validateStorageDirCandidate(parsed.dataDir, userDataDir, platform) : null;
}
export function writeStorageDirPref(userDataDir: string, rawDir: string | null, defaultDataDir?: string, platform: NodeJS.Platform = process.platform): string | null {
  const baseUserDir = path.resolve(userDataDir), prefFile = path.join(baseUserDir, STORAGE_DIR_PREF_FILE);
  const isReset = rawDir === null || !rawDir.trim() || (defaultDataDir != null && normalizeForCompare(rawDir.trim(), platform) === normalizeForCompare(defaultDataDir, platform));
  if (isReset) { try { if (fs.existsSync(prefFile)) fs.unlinkSync(prefFile); } catch { /* ignore */ } return null; }
  const valid = validateStorageDirCandidate(rawDir, baseUserDir, platform);
  if (!valid) throw new Error('无效的数据存储目录路径（需为本机绝对路径且不可与壳配置目录重叠）');
  fs.mkdirSync(valid, { recursive: true });
  fs.mkdirSync(baseUserDir, { recursive: true });
  fs.writeFileSync(prefFile, JSON.stringify({ dataDir: valid }, null, 2) + '\n', 'utf8');
  return valid;
}
export function buildStorageDirInfo(opts: { activeDataDir: string; userDataDir: string; defaultDataDir: string; isolated: boolean }, platform: NodeJS.Platform = process.platform): StorageDirInfo {
  const currentDir = path.resolve(opts.activeDataDir), defaultDir = path.resolve(opts.defaultDataDir);
  const configuredDataDir = opts.isolated ? null : readStorageDirPref(opts.userDataDir, platform);
  const nextDataDir = configuredDataDir ?? defaultDir;
  return { currentDir, defaultDir, configuredDataDir, isCustom: normalizeForCompare(currentDir, platform) !== normalizeForCompare(defaultDir, platform), pendingRestart: !opts.isolated && normalizeForCompare(nextDataDir, platform) !== normalizeForCompare(currentDir, platform) };
}
export function readThemePref(userDataDir: string): ThemeMode | null {
  const t = readJsonFile<{ theme?: unknown }>(path.join(path.resolve(userDataDir), THEME_PREF_FILE))?.theme;
  return t === 'light' || t === 'dark' ? t : null;
}
export function writeThemePref(userDataDir: string, theme: ThemeMode): void {
  try { const dir = path.resolve(userDataDir); fs.mkdirSync(dir, { recursive: true }); fs.writeFileSync(path.join(dir, THEME_PREF_FILE), `${JSON.stringify({ theme })}\n`, 'utf8'); } catch { /* ignore */ }
}
