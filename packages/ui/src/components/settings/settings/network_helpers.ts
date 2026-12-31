import { t } from '../../../lib/i18n/index.svelte';
import { callSettingsRpc } from '../../../bindings/actions/settings_rpc_actions';

export interface HarnessCliRow {
  vendor: string;
  exeName: string;
  exePath: string;
  customPath?: string;
  version: string;
  expectedMin: string;
  maxMajor: number | null;
  status: 'ok' | 'unauthenticated' | 'missing_cli' | 'outdated' | 'missing' | 'unknown';
  cliExeName?: string;
  cliExePath?: string;
  cliStatus: string;
  hint: string;
}

export interface EnvConflictRow {
  name: string;
  source: string;
  suggestion: string;
}

export const HARNESS_INSTALL_COMMANDS: Readonly<Record<string, string>> = {
  agy: 'agy update',
  claude: 'npm install -g @anthropic-ai/claude-code',
  codex: 'npm install -g @openai/codex',
  deepseek: 'npm install -g @deepseek-ai/dsh@latest',
  opencode: 'npm install -g opencode-ai',
  qwen: 'npm install -g @qwen-code/qwen-code',
  kimi: 'uv tool install kimi-cli',
};

export const HARNESS_LOGIN_COMMANDS: Readonly<Record<string, string>> = {
  agy: 'agy login',
  claude: 'claude auth login',
  codex: 'codex login',
  deepseek: 'dsh --profile web',
  opencode: 'opencode auth login',
  gemini: 'gemini',
  qwen: 'qwen',
  kimi: 'kimi login',
};

export interface HarnessRowAction {
  kind: 'install' | 'login';
  command: string;
}

export function resolveHarnessRowAction(
  row: Pick<HarnessCliRow, 'vendor' | 'status'>,
): HarnessRowAction | null {
  if (row.status === 'unauthenticated') {
    const loginCmd = HARNESS_LOGIN_COMMANDS[row.vendor];
    return loginCmd ? { kind: 'login', command: loginCmd } : null;
  }
  if (
    row.status === 'missing' ||
    row.status === 'missing_cli' ||
    row.status === 'outdated'
  ) {
    if (row.vendor === 'agy' && row.status !== 'outdated') return null;
    const installCmd = HARNESS_INSTALL_COMMANDS[row.vendor];
    return installCmd ? { kind: 'install', command: installCmd } : null;
  }
  return null;
}

function classifyHarnessStatus(
  rawStatus: string,
  cliStatus: string,
  loggedIn?: boolean,
  hasPath?: boolean,
  installed?: boolean,
): HarnessCliRow['status'] {
  const s = rawStatus.toLowerCase();
  const c = cliStatus.toLowerCase();
  if (s === 'unauthenticated' || (loggedIn === false && hasPath)) return 'unauthenticated';
  if (s === 'missing_cli') return 'missing_cli';
  if (s === 'missing' || s === 'not_found') return 'missing';
  if (
    s === 'outdated' ||
    s === 'incompatible' ||
    s === 'warn' ||
    s === 'too_old' ||
    s === 'too_new'
  ) {
    return 'outdated';
  }
  if (s === 'ok' || s === 'verified' || (!s && installed === true)) {
    return c === 'missing' || c === 'not_found' ? 'missing_cli' : 'ok';
  }
  if (s === 'unknown_version') return 'unknown';
  if (c === 'missing' || c === 'not_found') return 'missing_cli';
  return installed === false ? 'missing' : 'unknown';
}

export function parseHarnessList(raw: unknown): HarnessCliRow[] {
  if (typeof raw !== 'object' || raw === null) return [];
  const rec = raw as Record<string, unknown>;
  const list = Array.isArray(rec.harnesses)
    ? rec.harnesses
    : Array.isArray(rec.items)
      ? rec.items
      : [];
  const out: HarnessCliRow[] = [];
  for (const item of list) {
    if (typeof item !== 'object' || item === null) continue;
    const row = item as Record<string, unknown>;
    const vendor = typeof row.vendor === 'string' ? row.vendor.trim() : '';
    const exeName = String(row.exe_name ?? row.cli ?? '').trim();
    if (!vendor && !exeName) continue;
    const exePath = String(row.exe_path ?? row.path ?? row.binPath ?? '').trim();
    const customPath = String(row.custom_path ?? row.customPath ?? '').trim();
    const version = typeof row.version === 'string' ? row.version.trim() : '';
    const expectedMin = typeof row.expected_min === 'string' ? row.expected_min.trim() : '';
    const maxMajor =
      typeof row.max_major === 'number' && Number.isFinite(row.max_major) ? row.max_major : null;
    const rawStatus = typeof row.status === 'string' ? row.status.trim() : '';
    const cliExeName = typeof row.cli_exe_name === 'string' ? row.cli_exe_name.trim() : '';
    const cliExePath = typeof row.cli_exe_path === 'string' ? row.cli_exe_path.trim() : '';
    const cliStatus = typeof row.cli_status === 'string' ? row.cli_status.trim() : '';
    const hint = typeof row.hint === 'string' ? row.hint.trim() : '';
    const loggedIn = typeof row.logged_in === 'boolean' ? row.logged_in : undefined;
    const installed = typeof row.installed === 'boolean' ? row.installed : undefined;
    const status = classifyHarnessStatus(rawStatus, cliStatus, loggedIn, Boolean(exePath), installed);
    out.push({
      vendor: vendor || exeName,
      exeName: exeName || vendor,
      exePath,
      ...(customPath ? { customPath } : {}),
      version: version || (status === 'missing' ? t('未安装') : t('未知版本')),
      expectedMin,
      maxMajor,
      status,
      ...(cliExeName ? { cliExeName } : {}),
      ...(cliExePath ? { cliExePath } : {}),
      cliStatus,
      hint,
    });
  }
  return out;
}

export function parseEnvConflicts(raw: unknown): EnvConflictRow[] {
  if (typeof raw !== 'object' || raw === null) return [];
  const rec = raw as Record<string, unknown>;
  const list = Array.isArray(rec.conflicts) ? rec.conflicts : [];
  const out: EnvConflictRow[] = [];
  for (const item of list) {
    if (typeof item !== 'object' || item === null) continue;
    const row = item as Record<string, unknown>;
    const name = String(row.name ?? row.key ?? '').trim();
    if (!name) continue;
    out.push({
      name,
      source: typeof row.source === 'string' ? row.source.trim() : '',
      suggestion: typeof row.suggestion === 'string' ? row.suggestion.trim() : '',
    });
  }
  return out;
}

export async function fetchHarnessVersions(force = false): Promise<HarnessCliRow[]> {
  const res = await callSettingsRpc<Record<string, unknown>>(
    'tool.diag.harness',
    force ? { force: true } : {},
  );
  return parseHarnessList(res);
}

export async function saveHarnessCustomPath(
  vendor: string,
  customPath: string,
): Promise<HarnessCliRow[]> {
  const res = await callSettingsRpc<Record<string, unknown>>('tool.diag.harness', {
    vendor,
    custom_path: customPath.trim(),
    force: true,
  });
  return parseHarnessList(res);
}

export async function fetchEnvConflicts(vendor?: string): Promise<EnvConflictRow[]> {
  const res = await callSettingsRpc<Record<string, unknown>>(
    'acct.env.check',
    vendor ? { vendor } : {},
  );
  return parseEnvConflicts(res);
}
