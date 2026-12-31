import type { VendorId } from '@botflow/core/protocol';
import { t } from './i18n/index.svelte';
import { formatModelDisplayLabel, stripDisplayTierSuffix, stripTechnicalModelIdSuffixes } from './model_display';

export interface AggregatedBaseModel {
  baseId: string; label: string; defaultModelId: string; tiers: string[];
  tierToModelId: Readonly<Record<string, string>>; isSiblingMapped: boolean; modelIds: string[];
}

const TIER_ORDER: readonly string[] = ['default', 'off', 'minimal', 'low', 'medium', 'high', 'xhigh', 'max', 'reasoner'];
const ID_TIER_PATTERNS: readonly RegExp[] = [
  /^(.*?)\[(low|medium|med|high|xhigh|minimal|max)\]$/i,
  /^(.*?)\/(low|medium|med|high|xhigh|minimal|max)$/i,
  /^(.*?)[-_\s](low|medium|med|high|xhigh|minimal|max|extended)$/i,
];
const LABEL_TIER_EXTRACT_RE = /(?:\((low|medium|med|high|xhigh|minimal|max|低|中|高|极高|最小)\)|\[(low|medium|med|high|xhigh|minimal|max)\]|\s+[-–·]?\s*(low|medium|med|high|xhigh|minimal|max|低|中|高|极高))$/i;
const CN_TIER_MAP: Readonly<Record<string, string>> = { 低: 'low', 中: 'medium', 高: 'high', 极高: 'xhigh', 最小: 'minimal', med: 'medium' };
const VENDOR_DEFAULT_TIERS: Readonly<Partial<Record<VendorId, readonly string[]>>> = {
  claude: ['low', 'medium', 'high', 'max'], codex: ['low', 'medium', 'high', 'xhigh'],
  gemini: ['low', 'medium', 'high'], deepseek: ['off', 'reasoner'],
  qwen: ['low', 'medium', 'high'], kimi: ['low', 'medium', 'high'],
};
const TIER_PILLS: Readonly<Record<string, readonly [string, string]>> = {
  default: ['默认', '默认思考'], off: ['关闭', '标准对话'], reasoner: ['深度推理', '深度推理 (R1)'],
  minimal: ['极简', '极简思考'], low: ['低', '低思考'], medium: ['中', '中思考'],
  high: ['高', '高思考'], xhigh: ['极高', '极高思考'], max: ['极高', '极高思考'],
};

const normalizeTierToken = (raw: string): string => CN_TIER_MAP[raw.trim()] ?? CN_TIER_MAP[raw.trim().toLowerCase()] ?? raw.trim().toLowerCase();

export const stripModelTierSuffix = (label: string, vendorId?: VendorId): string => stripDisplayTierSuffix(label, vendorId);

export function extractModelBaseAndTier(
  vendorId: VendorId, modelId: string, displayLabel?: string,
): { baseId: string; baseLabel: string; tier: string; hasEmbeddedTier: boolean } {
  const id = (modelId ?? '').trim();
  const rawLabel = (displayLabel ?? '').trim();
  if (vendorId === 'opencode' || vendorId === 'qwen' || vendorId === 'kimi') {
    return { baseId: id, baseLabel: rawLabel || id, tier: '', hasEmbeddedTier: false };
  }
  const lowId = id.toLowerCase();
  if (vendorId === 'deepseek') {
    if (lowId === 'deepseek-chat' || lowId.endsWith('/deepseek-chat')) return { baseId: 'deepseek-v3', baseLabel: 'DeepSeek', tier: 'off', hasEmbeddedTier: true };
    if (lowId === 'deepseek-reasoner' || lowId.endsWith('/deepseek-reasoner')) return { baseId: 'deepseek-v3', baseLabel: 'DeepSeek', tier: 'reasoner', hasEmbeddedTier: true };
  }
  for (const re of ID_TIER_PATTERNS) {
    const m = re.exec(id);
    if (m?.[1] && m[2]) {
      const baseId = m[1].trim();
      return { baseId, baseLabel: stripModelTierSuffix(rawLabel || baseId, vendorId), tier: normalizeTierToken(m[2]), hasEmbeddedTier: true };
    }
  }
  const lm = rawLabel ? LABEL_TIER_EXTRACT_RE.exec(rawLabel) : null;
  if (lm) {
    const baseLabel = stripModelTierSuffix(rawLabel, vendorId);
    return { baseId: baseLabel.toLowerCase().replace(/\s+/g, '-'), baseLabel, tier: normalizeTierToken(lm[1] ?? lm[2] ?? lm[3] ?? ''), hasEmbeddedTier: true };
  }
  return { baseId: id, baseLabel: stripModelTierSuffix(rawLabel || id, vendorId), tier: '', hasEmbeddedTier: false };
}

const sortTiers = (tiers: readonly string[]): string[] =>
  Array.from(new Set(tiers.filter(Boolean))).sort((a, b) => {
    const ia = TIER_ORDER.indexOf(a);
    const ib = TIER_ORDER.indexOf(b);
    return ia >= 0 && ib >= 0 ? ia - ib : ia >= 0 ? -1 : ib >= 0 ? 1 : a.localeCompare(b);
  });

export function getVendorDefaultReasoningTiers(vendorId: VendorId, fallback: readonly string[]): string[] {
  const preset = VENDOR_DEFAULT_TIERS[vendorId];
  if (preset) return [...preset];
  if (fallback.length > 0) return [...fallback];
  return vendorId === 'opencode' ? ['low', 'medium', 'high', 'xhigh'] : ['low', 'medium', 'high'];
}

export function aggregateBaseModels(opts: {
  vendorId: VendorId; models: readonly string[]; modelLabels?: Readonly<Record<string, string>>;
  vendorTiers?: readonly string[]; tierOptions?: readonly string[]; defaultTier?: string;
}): AggregatedBaseModel[] {
  const { vendorId, models, modelLabels, defaultTier = 'medium' } = opts;
  const vendorTiers = opts.tierOptions?.length ? opts.tierOptions : (opts.vendorTiers ?? []);
  const groups = new Map<string, { baseId: string; label: string; modelIds: string[]; tierToModelId: Record<string, string>; hasEmbedded: boolean }>();
  for (const rawId of models) {
    const id = (rawId ?? '').trim();
    if (!id) continue;
    const formatted = formatModelDisplayLabel(id, modelLabels, vendorId);
    const parsed = extractModelBaseAndTier(vendorId, id, formatted);
    const key = parsed.baseId.toLowerCase();
    let entry = groups.get(key);
    if (!entry) {
      entry = { baseId: parsed.baseId, label: parsed.baseLabel || formatted, modelIds: [], tierToModelId: {}, hasEmbedded: parsed.hasEmbeddedTier };
      groups.set(key, entry);
    }
    if (!entry.modelIds.includes(id)) entry.modelIds.push(id);
    if (parsed.hasEmbeddedTier && parsed.tier) {
      entry.hasEmbedded = true;
      entry.tierToModelId[parsed.tier] ??= id;
    }
  }
  const fallbackTiers = getVendorDefaultReasoningTiers(vendorId, vendorTiers);
  return Array.from(groups.values(), (g) => {
    const mappedTiers = sortTiers(Object.keys(g.tierToModelId));
    const isSiblingMapped = g.hasEmbedded && mappedTiers.length > 1;
    const tiers = isSiblingMapped ? mappedTiers
      : g.hasEmbedded && mappedTiers.length === 1 && vendorId === 'agy' ? []
        : vendorId === 'deepseek' ? (mappedTiers.length ? mappedTiers : [...vendorTiers])
          : [...fallbackTiers];
    const defaultModelId = (defaultTier && g.tierToModelId[defaultTier]) || g.tierToModelId.high || g.tierToModelId.medium || g.tierToModelId.reasoner || g.modelIds[0]!;
    return { baseId: g.baseId, label: g.label, defaultModelId, tiers, tierToModelId: g.tierToModelId, isSiblingMapped, modelIds: g.modelIds };
  });
}

export function findBaseModelForId(groups: readonly AggregatedBaseModel[], modelId: string | undefined): AggregatedBaseModel | null {
  const target = (modelId ?? '').trim().toLowerCase();
  if (!target) return groups[0] ?? null;
  const exact = groups.find((g) => g.baseId.toLowerCase() === target || g.modelIds.some((id) => id.toLowerCase() === target));
  if (exact) return exact;
  const stripped = stripTechnicalModelIdSuffixes(target).toLowerCase();
  if (!stripped || stripped === target) return null;
  return groups.find((g) => stripTechnicalModelIdSuffixes(g.baseId).toLowerCase() === stripped || g.modelIds.some((id) => stripTechnicalModelIdSuffixes(id).toLowerCase() === stripped)) ?? null;
}

export function resolveModelIdForTier(group: AggregatedBaseModel | null, tier: string, fallbackModelId: string): { modelId: string; tier: string } {
  const cleanTier = (tier ?? '').trim().toLowerCase();
  if (!group) return { modelId: fallbackModelId, tier: cleanTier };
  if (group.isSiblingMapped) {
    if (group.tierToModelId[cleanTier]) return { modelId: group.tierToModelId[cleanTier]!, tier: cleanTier };
    const first = group.tiers[0] ?? cleanTier;
    return { modelId: group.tierToModelId[first] ?? group.defaultModelId, tier: first };
  }
  return { modelId: fallbackModelId || group.defaultModelId, tier: cleanTier || group.tiers[0] || '' };
}

export function formatThinkingTierPill(tier: string, compact = false): string {
  const pair = TIER_PILLS[(tier ?? '').trim().toLowerCase()];
  return pair ? t(compact ? pair[0] : pair[1]) : tier;
}
