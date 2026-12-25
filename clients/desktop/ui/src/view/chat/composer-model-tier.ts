import type { VendorId } from '../../gen/vendors.gen';
import {
  formatModelDisplayLabel,
  prettifyModelIdFallback,
  resolveMatchingCatalogModel,
} from '../../lib/model-display';
import * as mt from '../../lib/model-tiers';

export interface ModelTierVendorMeta {
  readonly models: readonly string[];
  readonly modelLabels?: Readonly<Record<string, string>>;
  readonly reasoningTiers: readonly string[];
  readonly defaultTier: string;
}

const MODEL_ID_TIER_SUFFIX_RE =
  /^(.*?)[-_\s](low|medium|med|high|xhigh|minimal|max|extended|reasoner)$/i;
const MODEL_LABEL_TIER_SUFFIX_RE =
  /(?:\((low|medium|med|high|xhigh|minimal|max)\)|\[(low|medium|med|high|xhigh|minimal|max)\]|\s+[-–·]?\s*(low|medium|med|high|xhigh|minimal|max|低|中|高|极高|最小))$/i;

const LABEL_TIER_MAP: Readonly<Record<string, string>> = {
  低: 'low',
  中: 'medium',
  med: 'medium',
  高: 'high',
  极高: 'xhigh',
  最小: 'minimal',
};

export interface ExtractedModelTier {
  baseModelId: string;
  tier: string;
  embedded: boolean;
}

/**
 * Extracts an embedded reasoning tier from flat model IDs or labels
 * (e.g. `gemini-4-neon-high` -> `{ baseModelId: 'gemini-4-neon', tier: 'high', embedded: true }`).
 */
export function extractEmbeddedModelTier(
  modelId: string | undefined,
  displayLabel?: string,
  vendor?: VendorId,
): ExtractedModelTier {
  const id = (modelId ?? '').trim();
  const lbl = (displayLabel ?? '').trim();
  if (vendor === 'opencode') {
    return { baseModelId: id, tier: '', embedded: false };
  }
  if (id) {
    const idMatch = MODEL_ID_TIER_SUFFIX_RE.exec(id);
    if (idMatch && idMatch[1] && idMatch[2]) {
      const rawTier = idMatch[2].toLowerCase();
      return {
        baseModelId: idMatch[1],
        tier: LABEL_TIER_MAP[rawTier] ?? rawTier,
        embedded: true,
      };
    }
    if (vendor === 'agy' && /-(flash|pro)$/i.test(id)) {
      return { baseModelId: id, tier: '', embedded: true };
    }
  }
  if (lbl) {
    const lblMatch = MODEL_LABEL_TIER_SUFFIX_RE.exec(lbl);
    if (lblMatch) {
      const raw = (lblMatch[1] ?? lblMatch[2] ?? lblMatch[3] ?? '').trim();
      const tier = LABEL_TIER_MAP[raw] ?? LABEL_TIER_MAP[raw.toLowerCase()] ?? raw.toLowerCase();
      return { baseModelId: id, tier, embedded: true };
    }
  }
  return { baseModelId: id, tier: '', embedded: false };
}

/**
 * Returns true when the model id or display label already encodes its reasoning tier
 * (e.g. `gemini-4-neon-high`, `Gemini 4 Neon (High)`, `Gemini 4 Neon 高`), so the UI
 * MUST NOT append a duplicate/conflicting tier badge like `medium` or `中`.
 */
export function modelHasEmbeddedTier(
  modelId: string | undefined,
  displayLabel?: string,
  vendor?: VendorId,
): boolean {
  return extractEmbeddedModelTier(modelId, displayLabel, vendor).embedded;
}

export interface ResolvedModelTierOptions {
  baseModelId: string;
  modelId: string;
  effectiveTier: string;
  tiers: readonly string[];
  embeddedTier: boolean;
  siblingTierModelMap: Readonly<Record<string, string>>;
}

/**
 * Unified single-source-of-truth resolver for model + reasoning tier across
 * ComposerModelPopover, BotModelSubTab, and BotModal.
 */
export function resolveModelTierOptions(opts: {
  vendor: VendorId;
  model: string;
  tier?: string;
  meta?: ModelTierVendorMeta | null;
}): ResolvedModelTierOptions {
  const models = opts.meta?.models ?? [];
  const modelLabels = opts.meta?.modelLabels;
  const matched = resolveMatchingCatalogModel(opts.model, models) ?? opts.model.trim();
  const displayLabel = matched && modelLabels ? modelLabels[matched] : undefined;
  const extracted = extractEmbeddedModelTier(matched, displayLabel, opts.vendor);
  const vendorTiers = opts.meta?.reasoningTiers ?? [];
  const defaultTier = opts.meta?.defaultTier || vendorTiers[0] || 'medium';

  const siblingTierModelMap: Record<string, string> = {};
  if (extracted.baseModelId && models.length > 0) {
    const baseCanon = extracted.baseModelId.toLowerCase();
    for (const candidate of models) {
      const candEx = extractEmbeddedModelTier(candidate, modelLabels?.[candidate], opts.vendor);
      if (candEx.tier && candEx.baseModelId.toLowerCase() === baseCanon) {
        siblingTierModelMap[candEx.tier] = candidate;
      }
    }
  }

  let effectiveTier = (opts.tier ?? '').trim().toLowerCase();
  if (extracted.embedded && extracted.tier) {
    effectiveTier = extracted.tier;
  } else if (!effectiveTier) {
    effectiveTier = defaultTier;
  } else if (vendorTiers.length > 0 && !vendorTiers.includes(effectiveTier)) {
    effectiveTier = defaultTier;
  }

  const tiers =
    extracted.embedded && Object.keys(siblingTierModelMap).length > 1
      ? vendorTiers.filter((t) => t in siblingTierModelMap).length > 0
        ? vendorTiers.filter((t) => t in siblingTierModelMap)
        : Object.keys(siblingTierModelMap)
      : vendorTiers;

  return {
    baseModelId: extracted.baseModelId || matched,
    modelId: matched,
    effectiveTier,
    tiers,
    embeddedTier: extracted.embedded,
    siblingTierModelMap,
  };
}

/**
 * Bidirectional normalization when either model or tier changes in any UI entry point.
 */
export function normalizeModelTierSelection(opts: {
  vendor: VendorId;
  model: string;
  tier: string;
  changed?: 'model' | 'tier' | 'vendor';
  meta?: ModelTierVendorMeta | null;
}): { model: string; tier: string } {
  const resolved = resolveModelTierOptions({
    vendor: opts.vendor,
    model: opts.model,
    tier: opts.tier,
    meta: opts.meta,
  });
  if (opts.changed === 'tier') {
    const desiredTier = opts.tier.trim().toLowerCase();
    const sibling = resolved.siblingTierModelMap[desiredTier];
    if (sibling) {
      return { model: sibling, tier: desiredTier };
    }
    if (resolved.embeddedTier && resolved.effectiveTier) {
      return { model: resolved.modelId, tier: resolved.effectiveTier };
    }
    return { model: resolved.modelId, tier: desiredTier || resolved.effectiveTier };
  }
  return {
    model: resolved.modelId,
    tier: resolved.effectiveTier,
  };
}

export function formatReasoningTierLabel(tier: string, tr: (k: string) => string): string {
  switch (tier.trim().toLowerCase()) {
    case 'default':
      return tr('默认');
    case 'off':
      return tr('关闭');
    case 'minimal':
      return tr('极简');
    case 'low':
      return tr('低');
    case 'medium':
      return tr('中');
    case 'high':
      return tr('高');
    case 'xhigh':
      return tr('极高');
    case 'max':
      return tr('极高');
    case 'extended':
      return tr('扩展');
    case 'reasoner':
      return tr('推理');
    default:
      return tier;
  }
}

export function resolveComposerModelPill(opts: {
  vendor: VendorId;
  effectiveModelId: string;
  tier: string;
  currentVendor: ModelTierVendorMeta | null;
  activeBaseModel: mt.AggregatedBaseModel | null;
  fallbackSelectLabel: string;
}): {
  modelLabel: string;
  tiers: readonly string[];
  tierValue: string;
  tierShort: string;
} {
  const { vendor, effectiveModelId, tier, currentVendor, activeBaseModel, fallbackSelectLabel } = opts;
  const rawDisplay = formatModelDisplayLabel(effectiveModelId, currentVendor?.modelLabels);
  const extracted = extractEmbeddedModelTier(
    effectiveModelId,
    rawDisplay !== effectiveModelId ? rawDisplay : undefined,
    vendor,
  );
  let modelLabel: string;
  if (activeBaseModel?.label) {
    modelLabel = mt.stripModelTierSuffix(activeBaseModel.label, vendor) || fallbackSelectLabel;
  } else if (!effectiveModelId) {
    modelLabel = fallbackSelectLabel;
  } else if (rawDisplay !== effectiveModelId) {
    modelLabel = mt.stripModelTierSuffix(rawDisplay, vendor) || fallbackSelectLabel;
  } else {
    const baseRaw = extracted.embedded ? extracted.baseModelId : effectiveModelId;
    modelLabel = mt.stripModelTierSuffix(prettifyModelIdFallback(baseRaw), vendor) || fallbackSelectLabel;
  }

  const resolvedTierInfo = resolveModelTierOptions({
    vendor,
    model: effectiveModelId,
    tier,
    meta: currentVendor,
  });
  const tiers = activeBaseModel ? activeBaseModel.tiers : resolvedTierInfo.tiers;
  const tierValue =
    resolvedTierInfo.effectiveTier ||
    extracted.tier ||
    currentVendor?.defaultTier ||
    tiers[0] ||
    '';
  const tierShort =
    (tiers.length > 1 || Boolean(extracted.tier)) && tierValue
      ? mt.formatThinkingTierPill(tierValue, true)
      : '';
  return { modelLabel, tiers, tierValue, tierShort };
}
