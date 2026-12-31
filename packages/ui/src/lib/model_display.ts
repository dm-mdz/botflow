import { t } from './i18n/index.svelte';

const ROUTING_TAG_RE = /:(?:free|beta|thinking|extended|latest|preview|online|nitro)$/i;
const ID_BRACKET_TIER_RE = /\[(?:low|medium|med|high|xhigh|minimal|max)\]$/i;
const ID_DATE_STAMP_RE = /[-_](?:20\d{2}[-_]?\d{2}[-_]?\d{2})$/;
const ID_PREVIEW_TAG_RE = /[-_](?:preview|exp|experimental|beta|alpha|latest|thinking)(?:[-_]\d{2,8}(?:[-_]\d{2}){0,2})?$/i;
const ID_SHORT_DATE_RE = /[-_](?:0[1-9]|1[0-2])[-_](?:0[1-9]|[12]\d|3[01])$/;
const ID_TRAILING_TIER_RE = /[-_](?:low|medium|med|high|xhigh|minimal|extended)$/i;
const ID_TRAILING_MAX_RE = /[-_]max$/i;
const DISP_BRACKET_TIER_RE = /\s*(?:\((?:low|medium|med|high|xhigh|minimal|max|低|中|高|极高|最小)\)|\[(?:low|medium|med|high|xhigh|minimal|max)\]|(?:^|\s)(?:低思考|中思考|高思考|极高思考))$/gi;
const DISP_TRAILING_TIER_RE = /\s+[-–·]?\s*(?:low|medium|med|high|xhigh|minimal|低|中|高|极高)$/i;
const DISP_TRAILING_MAX_RE = /\s+[-–·]?\s*max$/i;
const OFFICIAL_PROVS = new Set(['official', 'deepseek', 'qwen', 'kimi', 'moonshot']);
const SEGMENT_CASING: Readonly<Record<string, string>> = {
  gpt: 'GPT', o1: 'o1', o3: 'o3', o4: 'o4', claude: 'Claude', gemini: 'Gemini', deepseek: 'DeepSeek',
  codex: 'Codex', opencode: 'OpenCode', kimi: 'Kimi', coder: 'Coder', pro: 'Pro', max: 'Max',
  plus: 'Plus', flash: 'Flash', mini: 'Mini', nano: 'Nano', sonnet: 'Sonnet', opus: 'Opus', haiku: 'Haiku',
};
const PERM_MODE_ZH_MAP: Readonly<Record<string, string>> = {
  default: '默认', build: '默认', suggest: '审批确认', review: '审批确认', ask: '审批确认',
  plan: '只读规划', 'read-only': '只读规划', readonly: '只读规划', read_only: '只读规划',
  acceptedits: '自动编辑', 'accept-edits': '自动编辑', accept_edits: '自动编辑', 'accept edits': '自动编辑',
  autoedit: '自动编辑', 'auto-edit': '自动编辑', auto_edit: '自动编辑', 'auto edit': '自动编辑', edit: '自动编辑',
  auto: '智能自动', turbo: '全自动', fullauto: '全自动', 'full-auto': '全自动', full_auto: '全自动',
  'full auto': '全自动', bypasspermissions: '全自动', bypass: '全自动', yolo: '全自动', 全自动执行: '全自动',
  dontask: '免确认执行', 'dont-ask': '免确认执行', dont_ask: '免确认执行',
};
const HAS_CJK_RE = /[\u4e00-\u9fff]/;
const DEV_PERM_DESC_RE = /--dangerously-skip-permissions|独立进程槽|严禁回退|bypass-permissions|skip_perms/i;

function parseCompositeParts(modelId: string): string[] | null {
  const trimmed = (modelId ?? '').trim();
  if (!trimmed.startsWith('[') || !trimmed.endsWith(']')) return null;
  try {
    const parsed: unknown = JSON.parse(trimmed);
    const parts = Array.isArray(parsed) ? parsed.filter((x): x is string => typeof x === 'string').map((x) => x.trim()).filter(Boolean) : [];
    return parts.length > 0 ? parts : null;
  } catch { return null; }
}

const keepsMaxToken = (text: string, vendorId?: string): boolean =>
  vendorId === 'opencode' || vendorId === 'qwen' || vendorId === 'kimi' || /(?:qwen|minimax)/i.test(text);

export function canonicalizeModelId(modelId: string): string {
  const trimmed = (modelId ?? '').trim();
  if (!trimmed) return '';
  const parts = parseCompositeParts(trimmed);
  return parts ? JSON.stringify(parts.map((p) => p.toLowerCase())) : trimmed.toLowerCase().replace(/[\s_]+/g, '-');
}

export function resolveMatchingCatalogModel(modelId: string | undefined, catalogModels: readonly string[] | undefined): string | null {
  const trimmed = (modelId ?? '').trim();
  if (!trimmed || !catalogModels?.length) return null;
  if (catalogModels.includes(trimmed)) return trimmed;
  const canon = canonicalizeModelId(trimmed);
  const byCanon = catalogModels.find((c) => canonicalizeModelId(c) === canon);
  if (byCanon) return byCanon;
  const parts = parseCompositeParts(trimmed);
  const shortName = parts && parts.length >= 2 ? parts[1]! : trimmed;
  return catalogModels.find((c) => { const cp = parseCompositeParts(c); return Boolean(cp && cp.length >= 2 && cp[1] === shortName); }) ?? null;
}

export function stripTechnicalModelIdSuffixes(rawId: string, vendorId?: string): string {
  const original = (rawId ?? '').trim();
  if (!original) return '';
  let out = original.replace(/^models\//i, '');
  const skipTier = vendorId === 'opencode' || vendorId === 'qwen' || vendorId === 'kimi';
  let prev = '';
  while (out && out !== prev) {
    prev = out;
    out = out.replace(ROUTING_TAG_RE, '').trim();
    if (vendorId !== 'opencode') out = out.replace(ID_BRACKET_TIER_RE, '').trim();
    out = out.replace(ID_PREVIEW_TAG_RE, '').trim().replace(ID_DATE_STAMP_RE, '').trim();
    if (out.split(/[-_]/).length >= 4) out = out.replace(ID_SHORT_DATE_RE, '').trim();
    if (!skipTier) {
      out = out.replace(ID_TRAILING_TIER_RE, '').trim();
      if (!keepsMaxToken(out, vendorId)) out = out.replace(ID_TRAILING_MAX_RE, '').trim();
    }
  }
  return out || original;
}

export function stripDisplayTierSuffix(label: string, vendorId?: string): string {
  const original = (label ?? '').trim();
  if (!original || vendorId === 'opencode') return original;
  let out = original;
  let prev = '';
  while (out !== prev) {
    prev = out;
    out = out.replace(DISP_BRACKET_TIER_RE, '').trim();
    out = out.replace(DISP_TRAILING_TIER_RE, '').trim() || out;
    if (!keepsMaxToken(out, vendorId)) out = out.replace(DISP_TRAILING_MAX_RE, '').trim() || out;
  }
  return out || original;
}

function lookupModelLabel(modelId: string, modelLabels?: Readonly<Record<string, string>>, vendorId?: string): string | null {
  const trimmed = (modelId ?? '').trim();
  if (!modelLabels || !trimmed) return null;
  const direct = modelLabels[trimmed];
  if (typeof direct === 'string' && direct.trim()) return direct.trim();
  const entries = Object.entries(modelLabels).filter((kv): kv is [string, string] => typeof kv[1] === 'string' && kv[1].trim().length > 0);
  if (!entries.length) return null;
  const canon = canonicalizeModelId(trimmed);
  const byCanon = entries.find(([k]) => canonicalizeModelId(k) === canon);
  if (byCanon) return byCanon[1].trim();
  const parts = parseCompositeParts(trimmed);
  const body = parts && parts.length >= 2 ? parts[1]! : trimmed;
  const targets = [body !== trimmed ? canonicalizeModelId(body) : '', canonicalizeModelId(stripTechnicalModelIdSuffixes(body, vendorId))].filter(Boolean);
  for (const target of targets) {
    const hit = entries.find(([k]) => {
      const kp = parseCompositeParts(k);
      const kb = kp && kp.length >= 2 ? kp[1]! : k;
      return canonicalizeModelId(k) === target || canonicalizeModelId(stripTechnicalModelIdSuffixes(kb, vendorId)) === target;
    });
    if (hit) return hit[1].trim();
  }
  return null;
}

export function formatModelDisplayLabel(modelId: string, modelLabels?: Readonly<Record<string, string>>, vendorId?: string): string {
  const trimmed = (modelId ?? '').trim();
  if (!trimmed) return '';
  const explicit = lookupModelLabel(trimmed, modelLabels, vendorId);
  if (explicit) return explicit;
  const parts = parseCompositeParts(trimmed);
  if (!parts) return trimmed;
  if (parts.length === 1) return parts[0]!;
  const [provider, model] = [parts[0]!, parts[1]!];
  const low = provider.toLowerCase();
  return OFFICIAL_PROVS.has(low) || low.endsWith('-official') || low.endsWith('_official') ? model : `${model} · ${provider}`;
}

function prettifyModelSegment(segment: string): string {
  const parts = segment.split(/[-_]+/).filter(Boolean).map((p) => {
    const low = p.toLowerCase();
    return SEGMENT_CASING[low] ?? (low.startsWith('qwen') ? `Qwen${p.slice(4)}` : /^[0-9]/.test(p) ? p : p[0]!.toUpperCase() + p.slice(1));
  });
  return parts.reduce((acc, cur, i) => acc + (i === 0 ? '' : /^\d+$/.test(parts[i - 1]!) && /^\d+$/.test(cur) ? '.' : ' ') + cur, '');
}

export function prettifyModelIdFallback(rawId: string, vendorId?: string): string {
  const trimmed = (rawId ?? '').trim();
  if (!trimmed || /\s/.test(trimmed)) return trimmed;
  if (trimmed.includes('/')) {
    const segs = trimmed.replace(/^models\//i, '').split('/').filter(Boolean);
    return segs.map((s, i) => prettifyModelSegment(i === segs.length - 1 ? stripTechnicalModelIdSuffixes(s, vendorId) : s)).join(' / ');
  }
  return prettifyModelSegment(stripTechnicalModelIdSuffixes(trimmed, vendorId));
}

export function resolveCleanModelLabel(opts: {
  modelId?: string | null; vendorId?: string | null; modelLabels?: Readonly<Record<string, string>>;
  baseLabel?: string | null; fallbackLabel?: string;
}): string {
  const vendorId = opts.vendorId ?? undefined;
  const fallback = opts.fallbackLabel ?? '';
  const base = (opts.baseLabel ?? '').trim();
  if (base && /[A-Z\s\u4e00-\u9fff]/.test(base)) return stripDisplayTierSuffix(base, vendorId) || base;
  const rawId = (opts.modelId ?? '').trim();
  if (!rawId) return fallback;
  const explicit = lookupModelLabel(rawId, opts.modelLabels, vendorId);
  if (explicit) return stripDisplayTierSuffix(explicit, vendorId) || fallback || explicit;
  const formatted = formatModelDisplayLabel(rawId, opts.modelLabels, vendorId);
  if (formatted !== rawId && /\s/.test(formatted)) {
    const dotIdx = formatted.indexOf(' · ');
    if (dotIdx > 0) {
      const m = stripDisplayTierSuffix(prettifyModelIdFallback(formatted.slice(0, dotIdx), vendorId), vendorId);
      const p = formatted.slice(dotIdx + 3).trim();
      return p ? `${m} · ${p}` : m;
    }
    return stripDisplayTierSuffix(formatted, vendorId) || fallback || formatted;
  }
  const pretty = prettifyModelIdFallback(formatted || rawId, vendorId);
  return stripDisplayTierSuffix(pretty, vendorId) || fallback || pretty;
}

export function formatPermModeLabel(rawName: string, modeId?: string): string {
  const cleanName = (rawName ?? '').trim();
  const cleanId = (modeId ?? '').trim();
  const byName = PERM_MODE_ZH_MAP[cleanName.toLowerCase()];
  if (byName) return t(byName);
  if (cleanName && HAS_CJK_RE.test(cleanName)) return t(cleanName);
  return t(PERM_MODE_ZH_MAP[cleanId.toLowerCase()] ?? (cleanName || cleanId || '默认'));
}

export function formatPermModeDescription(rawDesc: string, _modeId?: string): string {
  const clean = (rawDesc ?? '').trim();
  if (!clean) return '';
  return DEV_PERM_DESC_RE.test(clean) ? t('全自动执行文件修改与命令，无需逐次确认（仅限受信项目）') : t(clean);
}
