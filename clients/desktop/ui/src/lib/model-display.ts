import { t } from './i18n/index.svelte';

function parseCompositeParts(modelId: string): string[] | null {
  const trimmed = (modelId ?? '').trim();
  if (!trimmed.startsWith('[') || !trimmed.endsWith(']')) return null;
  try {
    const parsed: unknown = JSON.parse(trimmed);
    if (!Array.isArray(parsed)) return null;
    const parts = parsed
      .filter((item): item is string => typeof item === 'string')
      .map((item) => item.trim())
      .filter((item) => item.length > 0);
    return parts.length > 0 ? parts : null;
  } catch {
    return null;
  }
}

export function canonicalizeModelId(modelId: string): string {
  const trimmed = (modelId ?? '').trim();
  if (!trimmed) return '';
  const parts = parseCompositeParts(trimmed);
  if (parts) {
    return JSON.stringify(parts.map((p) => p.toLowerCase()));
  }
  return trimmed.toLowerCase().replace(/[\s_]+/g, '-');
}

export function resolveMatchingCatalogModel(
  modelId: string | undefined,
  catalogModels: readonly string[] | undefined,
): string | null {
  const trimmed = (modelId ?? '').trim();
  if (!trimmed || !catalogModels || catalogModels.length === 0) return null;
  if (catalogModels.includes(trimmed)) return trimmed;
  const canon = canonicalizeModelId(trimmed);
  for (const candidate of catalogModels) {
    if (canonicalizeModelId(candidate) === canon) return candidate;
  }
  const parts = parseCompositeParts(trimmed);
  const shortName = parts && parts.length >= 2 ? parts[1]! : trimmed;
  for (const candidate of catalogModels) {
    const cParts = parseCompositeParts(candidate);
    if (cParts && cParts.length >= 2 && cParts[1] === shortName) return candidate;
  }
  return null;
}

function lookupModelLabel(
  modelId: string,
  modelLabels?: Readonly<Record<string, string>>,
): string | null {
  if (!modelLabels) return null;
  const direct = modelLabels[modelId];
  if (typeof direct === 'string' && direct.trim().length > 0) return direct.trim();
  const canon = canonicalizeModelId(modelId);
  for (const [key, label] of Object.entries(modelLabels)) {
    if (
      typeof label === 'string' &&
      label.trim().length > 0 &&
      canonicalizeModelId(key) === canon
    ) {
      return label.trim();
    }
  }
  return null;
}

export function formatModelDisplayLabel(
  modelId: string,
  modelLabels?: Readonly<Record<string, string>>,
): string {
  const trimmed = (modelId ?? '').trim();
  if (!trimmed) return '';
  const explicitLabel = lookupModelLabel(trimmed, modelLabels);
  if (explicitLabel) return explicitLabel;
  const parts = parseCompositeParts(trimmed);
  if (parts) {
    if (parts.length >= 2) {
      const provider = parts[0]!;
      const model = parts[1]!;
      const lowProv = provider.toLowerCase();
      if (
        lowProv === 'official' ||
        lowProv === 'deepseek' ||
        lowProv.endsWith('-official') ||
        lowProv.endsWith('_official')
      ) {
        return model;
      }
      return `${model} · ${provider}`;
    }
    if (parts.length === 1) return parts[0]!;
  }
  return trimmed;
}

function prettifyModelSegment(segment: string): string {
  const parts = segment
    .split(/[-_]+/)
    .filter(Boolean)
    .map((part) => {
      const low = part.toLowerCase();
      if (low === 'gpt') return 'GPT';
      if (low === 'o1' || low === 'o3' || low === 'o4') return low;
      if (low === 'claude') return 'Claude';
      if (low === 'gemini') return 'Gemini';
      if (low === 'deepseek') return 'DeepSeek';
      if (low === 'codex') return 'Codex';
      if (low === 'opencode') return 'OpenCode';
      if (low === 'pro') return 'Pro';
      if (low === 'flash') return 'Flash';
      if (low === 'mini') return 'Mini';
      if (low === 'nano') return 'Nano';
      if (low === 'sonnet') return 'Sonnet';
      if (low === 'opus') return 'Opus';
      if (low === 'haiku') return 'Haiku';
      if (/^[0-9]/.test(part)) return part;
      return part.charAt(0).toUpperCase() + part.slice(1);
    });
  let out = '';
  for (let i = 0; i < parts.length; i++) {
    const cur = parts[i]!;
    const prev = i > 0 ? parts[i - 1]! : '';
    const sep = i === 0 ? '' : /^\d+$/.test(prev) && /^\d+$/.test(cur) ? '.' : ' ';
    out += sep + cur;
  }
  return out;
}

export function prettifyModelIdFallback(rawId: string): string {
  const trimmed = (rawId ?? '').trim();
  if (!trimmed || /\s/.test(trimmed)) return trimmed;
  if (trimmed.includes('/')) {
    return trimmed
      .split('/')
      .filter(Boolean)
      .map((seg) => prettifyModelSegment(seg))
      .join(' / ');
  }
  return prettifyModelSegment(trimmed);
}

const PERM_MODE_ZH_MAP: Readonly<Record<string, string>> = {
  default: '默认',
  build: '默认',
  suggest: '审批确认',
  review: '审批确认',
  ask: '审批确认',
  plan: '只读规划',
  'read-only': '只读规划',
  readonly: '只读规划',
  read_only: '只读规划',
  acceptedits: '自动编辑',
  'accept-edits': '自动编辑',
  accept_edits: '自动编辑',
  'accept edits': '自动编辑',
  autoedit: '自动编辑',
  'auto-edit': '自动编辑',
  auto_edit: '自动编辑',
  'auto edit': '自动编辑',
  edit: '自动编辑',
  auto: '智能自动',
  turbo: '全自动',
  fullauto: '全自动',
  'full-auto': '全自动',
  full_auto: '全自动',
  'full auto': '全自动',
  bypasspermissions: '全自动',
  bypass: '全自动',
  yolo: '全自动',
  全自动执行: '全自动',
  dontask: '免确认执行',
  'dont-ask': '免确认执行',
  dont_ask: '免确认执行',
};

const HAS_CJK_RE = /[\u4e00-\u9fff]/;

export function formatPermModeLabel(rawName: string, modeId?: string): string {
  const cleanName = (rawName ?? '').trim();
  const cleanId = (modeId ?? '').trim();
  const byName = PERM_MODE_ZH_MAP[cleanName.toLowerCase()];
  if (byName) return t(byName);
  if (cleanName && HAS_CJK_RE.test(cleanName)) {
    return t(cleanName);
  }
  const byId = PERM_MODE_ZH_MAP[cleanId.toLowerCase()];
  if (byId) return t(byId);
  return t(cleanName || cleanId || '默认');
}

const DEV_PERM_DESC_RE =
  /--dangerously-skip-permissions|独立进程槽|严禁回退|bypass-permissions|skip_perms/i;

export function formatPermModeDescription(rawDesc: string, modeId?: string): string {
  const clean = (rawDesc ?? '').trim();
  if (!clean) return '';
  const lowId = (modeId ?? '').toLowerCase();
  if (
    DEV_PERM_DESC_RE.test(clean) ||
    lowId.includes('turbo') ||
    lowId.includes('bypass') ||
    lowId.includes('yolo')
  ) {
    if (DEV_PERM_DESC_RE.test(clean)) {
      return t('全自动执行文件修改与命令，无需逐次确认（仅限受信项目）');
    }
  }
  return t(clean);
}
