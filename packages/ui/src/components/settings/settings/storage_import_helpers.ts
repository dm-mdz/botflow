import { isEn, t } from '../../../lib/i18n/index.svelte';
import { hostBridge, type StorageDirInfo } from '../../../app/host_platform_adapter';
import { prefsStore } from '../../../bindings/prefs.svelte';

export interface ResolvedStorageDirState {
  activeDataDir: string; defaultDataDir: string; configuredDataDir: string | null; pendingRestart: boolean;
}

export interface ChatExportReply {
  ok?: boolean; version?: number; exported_ms?: number; dst_path?: string;
  payload_json?: string; data?: Record<string, unknown>; redacted_secrets?: string[];
}

export interface ImportReport {
  backup_path?: string;
  imported?: {
    projects?: number; bots?: number; convs?: number; msgs?: number;
    tasks?: number; task_batches?: number; task_decisions?: number; schedules?: number; attachments?: number;
  };
  skipped_duplicates?: number;
  needs_reenter_secrets?: string[];
}

export interface ParsedImportPayload { ok: true; sourceKey: string; data: Record<string, unknown>; }
export interface ParsedImportError { ok: false; error: string; }

export const MAX_IMPORT_JSON_BYTES = 16 * 1024 * 1024;

const toResolvedState = (info: StorageDirInfo): ResolvedStorageDirState => ({
  activeDataDir: info.currentDir, defaultDataDir: info.defaultDir,
  configuredDataDir: info.configuredDataDir !== undefined ? info.configuredDataDir : info.isCustom ? info.currentDir : null,
  pendingRestart: info.pendingRestart ?? false,
});

export async function fetchStorageDirInfo(): Promise<ResolvedStorageDirState | null> {
  try {
    const info = await hostBridge.getStorageDirInfo();
    if (info?.currentDir) {
      prefsStore.setStorageDir(info.currentDir);
      return toResolvedState(info);
    }
  } catch (err) {
    void err;
  }
  return null;
}

export async function openResolvedStorageDir(
  currentInfo: ResolvedStorageDirState | null,
): Promise<{ info: ResolvedStorageDirState | null; feedback: string }> {
  const info = currentInfo?.activeDataDir ? currentInfo : await fetchStorageDirInfo();
  const targetDir = info?.activeDataDir || (/^([a-zA-Z]:[\\/]|\/)/.test(prefsStore.storageDir.trim()) ? prefsStore.storageDir : '');
  const res = targetDir ? await hostBridge.openPathSafe(targetDir) : { ok: false };
  return {
    info,
    feedback: res.ok ? t('已打开数据目录：{dir}', { dir: targetDir }) : t('当前运行环境不支持直接打开目录，请手动前往该路径查看'),
  };
}

export async function changeStorageDir(
  currentInfo: ResolvedStorageDirState | null,
): Promise<{ info: ResolvedStorageDirState | null; feedback: string | null }> {
  const chosen = await hostBridge.openDirDialog({ title: t('选择 BotFlow 本机数据存储目录') });
  if (!chosen) return { info: currentInfo, feedback: null };
  const res = await hostBridge.setStorageDirPref(chosen);
  if (res.ok) {
    return {
      info: { activeDataDir: currentInfo?.activeDataDir || chosen, defaultDataDir: currentInfo?.defaultDataDir || './data', configuredDataDir: chosen, pendingRestart: res.needsRestart },
      feedback: res.needsRestart
        ? t('已保存新数据目录：{dir}，重启 BotFlow 后生效（不会自动迁移已有文件）', { dir: chosen })
        : t('当前已使用该数据目录：{dir}', { dir: chosen }),
    };
  }
  prefsStore.setStorageDir(chosen);
  return {
    info: currentInfo,
    feedback: res.error || t('已记录目录偏好：{dir}（需通过环境变量 BOTFLOW_DATA_DIR 配置后于下次启动生效，不会自动迁移现有文件）', { dir: chosen }),
  };
}

export async function resetStorageDirPref(
  currentInfo: ResolvedStorageDirState | null,
): Promise<{ info: ResolvedStorageDirState | null; feedback: string | null }> {
  const defaultDir = currentInfo?.defaultDataDir || './data';
  const res = await hostBridge.setStorageDirPref(defaultDir);
  if (!res.ok) return { info: currentInfo, feedback: res.error ?? null };
  return {
    info: { activeDataDir: currentInfo?.activeDataDir || defaultDir, defaultDataDir: defaultDir, configuredDataDir: null, pendingRestart: res.needsRestart },
    feedback: res.needsRestart
      ? t('已恢复为默认数据目录：{dir}，重启 BotFlow 后生效', { dir: defaultDir })
      : t('当前已使用默认数据目录：{dir}', { dir: defaultDir }),
  };
}

const EXTRA_IMPORT_KEYS = ['tasks', 'task_batches', 'task_decisions', 'schedules', 'attachments'] as const;
const EXTRA_SUMMARY_LABELS: ReadonlyArray<readonly [keyof NonNullable<ImportReport['imported']>, string, string]> = [
  ['tasks', '任务', 'Tasks'], ['task_batches', '任务批次', 'Task Batches'],
  ['task_decisions', '决策', 'Decisions'], ['schedules', '日程', 'Schedules'], ['attachments', '附件', 'Attachments'],
];

export function normalizeImportReport(raw: Record<string, unknown> | null | undefined): ImportReport {
  if (!raw || typeof raw !== 'object') return {};
  const imp = raw.imported && typeof raw.imported === 'object' ? (raw.imported as Record<string, unknown>) : null;
  const imported: NonNullable<ImportReport['imported']> = {
    projects: Number(imp?.projects ?? raw.imported_projs ?? 0) || 0,
    bots: Number(imp?.bots ?? raw.imported_bots ?? 0) || 0,
    convs: Number(imp?.convs ?? raw.imported_convs ?? 0) || 0,
    msgs: Number(imp?.msgs ?? raw.imported_msgs ?? 0) || 0,
  };
  for (const k of EXTRA_IMPORT_KEYS) {
    const v = Number(imp?.[k] ?? raw[`imported_${k}`] ?? raw[k] ?? 0) || 0;
    if (v) imported[k] = v;
  }
  const backupPath = typeof raw.backup_path === 'string' && raw.backup_path.trim() ? raw.backup_path.trim() : undefined;
  const needsReenter = Array.isArray(raw.needs_reenter_secrets) ? raw.needs_reenter_secrets.map(String) : undefined;
  return {
    ...(backupPath ? { backup_path: backupPath } : {}),
    imported,
    skipped_duplicates: Number(raw.skipped_duplicates ?? raw.skipped_projs ?? 0) || 0,
    ...(needsReenter?.length ? { needs_reenter_secrets: needsReenter } : {}),
  };
}

export function formatImportExtraSummary(imported?: ImportReport['imported']): string {
  if (!imported) return '';
  const en = isEn();
  return EXTRA_SUMMARY_LABELS.filter(([k]) => Boolean(imported[k])).map(([k, zh, enL]) => `${en ? enL : zh} ${imported[k]}`).join(' · ');
}

export function exportFullDbBackupPayload(
  reply: ChatExportReply | null | undefined,
  download: (filename: string, content: string) => void,
): string | null {
  if (!reply || typeof reply !== 'object') return null;
  const rawPayload = typeof reply.payload_json === 'string' && reply.payload_json.trim()
    ? reply.payload_json
    : reply.data && typeof reply.data === 'object'
      ? JSON.stringify(reply.data, null, 2)
      : '';
  if (rawPayload) {
    const filename = `botflow-backup-${new Date().toISOString().slice(0, 10)}.json`;
    download(filename, rawPayload);
    try {
      const parsed = JSON.parse(rawPayload) as Record<string, unknown>;
      const extra = parsed.extra && typeof parsed.extra === 'object' && !Array.isArray(parsed.extra) ? (parsed.extra as Record<string, unknown>) : null;
      const count = (k: string): number => (Array.isArray(parsed[k]) ? parsed[k].length : extra && Array.isArray(extra[k]) ? extra[k].length : 0);
      const base = t('已导出完整全库备份（项目 {projects} · Bot {bots} · 会话 {convs} · 消息 {msgs}）', {
        projects: count('projects'), bots: count('bots'), convs: count('convs'), msgs: count('msgs'),
      });
      const extraText = formatImportExtraSummary({ tasks: count('tasks'), schedules: count('schedules'), attachments: count('attachments') });
      if (!extraText) return base;
      return base.endsWith('）') || base.endsWith(')') ? `${base.slice(0, -1)} · ${extraText}${base.slice(-1)}` : `${base} · ${extraText}`;
    } catch {
      return t('已导出完整全库备份文件：{name}', { name: filename });
    }
  }
  return typeof reply.dst_path === 'string' && reply.dst_path.trim() ? t('已导出全库备份至：{path}', { path: reply.dst_path.trim() }) : null;
}

export function exportLocalBackupSnapshot(
  data: { projects: readonly unknown[]; bots: readonly unknown[]; convs: readonly unknown[]; msgs: readonly unknown[] },
  download: (filename: string, content: string) => void,
): string {
  download(`botflow-backup-${new Date().toISOString().slice(0, 10)}.json`, JSON.stringify({ exported_at: new Date().toISOString(), version: '3.1.0', ...data }, null, 2));
  return t('已导出本机备份（项目 {projects} · Bot {bots} · 消息 {msgs}）', { projects: data.projects.length, bots: data.bots.length, msgs: data.msgs.length });
}

export function parseLegacyImportPayload(rawJson: string, sourcePath: string): ParsedImportPayload | ParsedImportError {
  const trimmed = rawJson.trim();
  if (!trimmed) return { ok: false, error: t('请先选择旧版导出 JSON 文件或粘贴导出 JSON 数据') };
  let parsed: unknown;
  try {
    parsed = JSON.parse(trimmed);
  } catch {
    return { ok: false, error: t('JSON 格式解析失败，请检查语法') };
  }
  if (!parsed || typeof parsed !== 'object' || Array.isArray(parsed)) return { ok: false, error: t('导入 JSON 必须是对象格式') };
  const rec = parsed as Record<string, unknown>;
  const sourceKey = typeof rec.source_key === 'string' && rec.source_key.trim() ? rec.source_key.trim() : sourcePath.trim() || 'legacy_v1';
  const data = rec.data && typeof rec.data === 'object' && !Array.isArray(rec.data) ? (rec.data as Record<string, unknown>) : rec;
  return Object.keys(data).length === 0 ? { ok: false, error: t('导入 JSON 数据为空，无法执行导入') } : { ok: true, sourceKey, data };
}

export async function readFileAsText(file: File): Promise<string> {
  if (file.size > MAX_IMPORT_JSON_BYTES) throw new Error(t('导出文件超过 16 MB 上限，无法读取'));
  if (typeof file.text === 'function') return file.text();
  return new Promise<string>((resolve, reject) => {
    const reader = new FileReader();
    reader.onload = () => resolve(typeof reader.result === 'string' ? reader.result : '');
    reader.onerror = () => reject(reader.error ?? new Error(t('读取 JSON 文件失败')));
    reader.readAsText(file);
  });
}

export function extractImportBasename(filePath: string): string {
  const normalized = filePath.trim().replace(/[\\/]+$/, '');
  return normalized ? normalized.split(/[\\/]/).pop()?.trim() || 'backup.json' : 'backup.json';
}
