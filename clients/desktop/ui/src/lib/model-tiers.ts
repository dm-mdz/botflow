import type { VendorId } from '../gen/vendors.gen';
import { t } from './i18n/index.svelte';
import { formatModelDisplayLabel } from './model-display';

export interface AggregatedBaseModel {
  baseId: string;
  label: string;
  defaultModelId: string;
  tiers: string[];
  tierToModelId: Readonly<Record<string, string>>;
  isSiblingMapped: boolean;
  modelIds: string[];
}

const TIER_ORDER: readonly string[] = ['default', 'off', 'minimal', 'low', 'medium', 'high', 'xhigh', 'max', 'reasoner'];

const ID_TIER_PATTERNS: readonly RegExp[] = [
  /^(.*?)\[(low|medium|med|high|xhigh|minimal|max)\]$/i,
  /^(.*?)\/(low|medium|med|high|xhigh|minimal|max)$/i,
  /^(.*?)[-_\s](low|medium|med|high|xhigh|minimal|max|extended)$/i,
];

const LABEL_TIER_STRIP_RE =
  /\s*(?:\((?:low|medium|med|high|xhigh|minimal|max|低|中|高|极高|最小)\)|\[(?:low|medium|med|high|xhigh|minimal|max)\]|(?:^|\s)(?:低思考|中思考|高思考|极高思考))$/gi;

const LABEL_UNBRACKETED_TIER_STRIP_RE =
  /\s+[-–·]?\s*(?:low|medium|med|high|xhigh|minimal|max|低|中|高|极高)$/i;

const LABEL_TIER_EXTRACT_RE =
  /(?:\((low|medium|med|high|xhigh|minimal|max|低|中|高|极高|最小)\)|\[(low|medium|med|high|xhigh|minimal|max)\]|\s+[-–·]?\s*(low|medium|med|high|xhigh|minimal|max|低|中|高|极高))$/i;

const CN_TIER_MAP: Readonly<Record<string, string>> = {
  低: 'low',
  中: 'medium',
  高: 'high',
  极高: 'xhigh',
  最小: 'minimal',
  med: 'medium',
};

function normalizeTierToken(raw: string): string {
  const low = raw.trim().toLowerCase();
  return CN_TIER_MAP[raw.trim()] ?? CN_TIER_MAP[low] ?? low;
}

export function stripModelTierSuffix(label: string, vendorId?: VendorId): string {
  const original = (label ?? '').trim();
  if (!original) return '';
  if (vendorId === 'opencode') return original;
  let out = original;
  let prev = '';
  while (out !== prev) {
    prev = out;
    out = out.replace(LABEL_TIER_STRIP_RE, '').trim();
    const unbracketed = out.replace(LABEL_UNBRACKETED_TIER_STRIP_RE, '').trim();
    if (unbracketed) out = unbracketed;
  }
  return out || original;
}

export function extractModelBaseAndTier(
  vendorId: VendorId,
  modelId: string,
  displayLabel?: string,
): { baseId: string; baseLabel: string; tier: string; hasEmbeddedTier: boolean } {
  const id = (modelId ?? '').trim();
  const rawLabel = (displayLabel ?? '').trim();
  const lowId = id.toLowerCase();

  // OpenCode uses "<provider>/<model>" IDs and controls thinking via an independent
  // ACP configOption ("effort"), so "/" or trailing tokens in model IDs must never
  // be misparsed as an embedded reasoning tier suffix.
  if (vendorId === 'opencode') {
    return {
      baseId: id,
      baseLabel: rawLabel || id,
      tier: '',
      hasEmbeddedTier: false,
    };
  }

  // DeepSeek: map deepseek-chat / deepseek-reasoner into a unified base model with thinking toggle
  if (vendorId === 'deepseek') {
    if (lowId === 'deepseek-chat' || lowId.endsWith('/deepseek-chat')) {
      return {
        baseId: 'deepseek-v3',
        baseLabel: 'DeepSeek',
        tier: 'off',
        hasEmbeddedTier: true,
      };
    }
    if (lowId === 'deepseek-reasoner' || lowId.endsWith('/deepseek-reasoner')) {
      return {
        baseId: 'deepseek-v3',
        baseLabel: 'DeepSeek',
        tier: 'reasoner',
        hasEmbeddedTier: true,
      };
    }
  }

  for (const re of ID_TIER_PATTERNS) {
    const m = re.exec(id);
    if (m && m[1] && m[2]) {
      const baseId = m[1].trim();
      const tier = normalizeTierToken(m[2]);
      const baseLabel = stripModelTierSuffix(rawLabel || baseId, vendorId);
      return { baseId, baseLabel, tier, hasEmbeddedTier: true };
    }
  }

  if (rawLabel) {
    const lm = LABEL_TIER_EXTRACT_RE.exec(rawLabel);
    if (lm) {
      const rawTier = (lm[1] ?? lm[2] ?? lm[3] ?? '').trim();
      const tier = normalizeTierToken(rawTier);
      const baseLabel = stripModelTierSuffix(rawLabel, vendorId);
      return {
        baseId: baseLabel.toLowerCase().replace(/\s+/g, '-'),
        baseLabel,
        tier,
        hasEmbeddedTier: true,
      };
    }
  }

  return {
    baseId: id,
    baseLabel: stripModelTierSuffix(rawLabel || id, vendorId),
    tier: '',
    hasEmbeddedTier: false,
  };
}

function sortTiers(tiers: readonly string[]): string[] {
  const uniq = Array.from(new Set(tiers.filter(Boolean)));
  return uniq.sort((a, b) => {
    const ia = TIER_ORDER.indexOf(a);
    const ib = TIER_ORDER.indexOf(b);
    if (ia >= 0 && ib >= 0) return ia - ib;
    if (ia >= 0) return -1;
    if (ib >= 0) return 1;
    return a.localeCompare(b);
  });
}

export function getVendorDefaultReasoningTiers(vendorId: VendorId, fallback: readonly string[]): string[] {
  switch (vendorId) {
    case 'claude':
      return ['low', 'medium', 'high', 'max'];
    case 'codex':
      return ['low', 'medium', 'high', 'xhigh'];
    case 'gemini':
      return ['low', 'medium', 'high'];
    case 'deepseek':
      return ['off', 'reasoner'];
    case 'opencode':
      return fallback.length > 0 ? [...fallback] : ['low', 'medium', 'high', 'xhigh'];
    default:
      return fallback.length > 0 ? [...fallback] : ['low', 'medium', 'high'];
  }
}

export function aggregateBaseModels(opts: {
  vendorId: VendorId;
  models: readonly string[];
  modelLabels?: Readonly<Record<string, string>>;
  vendorTiers?: readonly string[];
  defaultTier?: string;
}): AggregatedBaseModel[] {
  const { vendorId, models, modelLabels, vendorTiers = [], defaultTier = 'medium' } = opts;
  const groups = new Map<
    string,
    {
      baseId: string;
      label: string;
      modelIds: string[];
      tierToModelId: Record<string, string>;
      hasEmbedded: boolean;
    }
  >();

  for (const rawId of models) {
    const id = (rawId ?? '').trim();
    if (!id) continue;
    const formatted = formatModelDisplayLabel(id, modelLabels);
    const parsed = extractModelBaseAndTier(vendorId, id, formatted);
    const key = parsed.baseId.toLowerCase();
    let entry = groups.get(key);
    if (!entry) {
      entry = {
        baseId: parsed.baseId,
        label: parsed.baseLabel || formatted,
        modelIds: [],
        tierToModelId: {},
        hasEmbedded: parsed.hasEmbeddedTier,
      };
      groups.set(key, entry);
    }
    if (!entry.modelIds.includes(id)) entry.modelIds.push(id);
    if (parsed.hasEmbeddedTier && parsed.tier) {
      entry.hasEmbedded = true;
      if (!entry.tierToModelId[parsed.tier]) {
        entry.tierToModelId[parsed.tier] = id;
      }
    }
  }

  const fallbackTiers = getVendorDefaultReasoningTiers(vendorId, vendorTiers);
  const result: AggregatedBaseModel[] = [];

  for (const g of groups.values()) {
    const mappedTiers = sortTiers(Object.keys(g.tierToModelId));
    const isSiblingMapped = g.hasEmbedded && mappedTiers.length > 1;
    let tiers: string[];
    if (isSiblingMapped) {
      tiers = mappedTiers;
    } else if (g.hasEmbedded && mappedTiers.length === 1 && vendorId === 'agy') {
      // Single fixed-tier model on Antigravity (e.g. flash with no siblings)
      tiers = [];
    } else if (vendorId === 'deepseek') {
      tiers = mappedTiers.length > 0 ? mappedTiers : vendorTiers.length > 0 ? [...vendorTiers] : [];
    } else {
      tiers = [...fallbackTiers];
    }

    const defaultModelId =
      (defaultTier && g.tierToModelId[defaultTier]) ||
      g.tierToModelId.high ||
      g.tierToModelId.medium ||
      g.tierToModelId.reasoner ||
      g.modelIds[0]!;

    result.push({
      baseId: g.baseId,
      label: g.label,
      defaultModelId,
      tiers,
      tierToModelId: g.tierToModelId,
      isSiblingMapped,
      modelIds: g.modelIds,
    });
  }

  return result;
}

export function findBaseModelForId(
  groups: readonly AggregatedBaseModel[],
  modelId: string | undefined,
): AggregatedBaseModel | null {
  const target = (modelId ?? '').trim().toLowerCase();
  if (!target) return groups[0] ?? null;
  for (const g of groups) {
    if (g.baseId.toLowerCase() === target) return g;
    if (g.modelIds.some((id) => id.toLowerCase() === target)) return g;
  }
  return null;
}

export function resolveModelIdForTier(
  group: AggregatedBaseModel | null,
  tier: string,
  fallbackModelId: string,
): { modelId: string; tier: string } {
  const cleanTier = (tier ?? '').trim().toLowerCase();
  if (!group) return { modelId: fallbackModelId, tier: cleanTier };
  if (group.isSiblingMapped) {
    const mapped = group.tierToModelId[cleanTier];
    if (mapped) return { modelId: mapped, tier: cleanTier };
    const firstTier = group.tiers[0] ?? cleanTier;
    return {
      modelId: group.tierToModelId[firstTier] ?? group.defaultModelId,
      tier: firstTier,
    };
  }
  return {
    modelId: fallbackModelId || group.defaultModelId,
    tier: cleanTier || group.tiers[0] || '',
  };
}

export function formatThinkingTierPill(tier: string, compact = false): string {
  switch ((tier ?? '').trim().toLowerCase()) {
    case 'default':
      return compact ? t('默认') : t('默认思考');
    case 'off':
      return compact ? t('关闭') : t('标准对话');
    case 'reasoner':
      return compact ? t('深度推理') : t('深度推理 (R1)');
    case 'minimal':
      return compact ? t('极简') : t('极简思考');
    case 'low':
      return compact ? t('低') : t('低思考');
    case 'medium':
      return compact ? t('中') : t('中思考');
    case 'high':
      return compact ? t('高') : t('高思考');
    case 'xhigh':
    case 'max':
      return compact ? t('极高') : t('极高思考');
    default:
      return tier;
  }
}
