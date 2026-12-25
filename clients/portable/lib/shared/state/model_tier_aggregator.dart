import '../proto/gen/vendors.gen.dart';
import 'model_display_formatter.dart';

export 'model_display_formatter.dart';

/// Desktop-aligned aggregated base model entry (1:1 port of
/// `clients/desktop/ui/src/lib/model-tiers.ts` `AggregatedBaseModel`).
class AggregatedBaseModel {
  const AggregatedBaseModel({
    required this.baseId,
    required this.label,
    required this.defaultModelId,
    required this.tiers,
    required this.tierToModelId,
    required this.isSiblingMapped,
    required this.modelIds,
  });

  final String baseId;
  final String label;
  final String defaultModelId;
  final List<String> tiers;
  final Map<String, String> tierToModelId;
  final bool isSiblingMapped;
  final List<String> modelIds;
}

/// Extracted base model + embedded tier tuple from a flat model ID or label.
class ExtractedModelBaseTier {
  const ExtractedModelBaseTier({
    required this.baseId,
    required this.baseLabel,
    required this.tier,
    required this.hasEmbeddedTier,
  });

  final String baseId;
  final String baseLabel;
  final String tier;
  final bool hasEmbeddedTier;
}

/// Resolved composer model pill data (1:1 port of Desktop
/// `composer-model-tier.ts` `resolveComposerModelPill`).
class ComposerModelPillData {
  const ComposerModelPillData({
    required this.modelLabel,
    required this.tiers,
    required this.tierValue,
    required this.tierShort,
    this.serviceTier = '',
  });

  final String modelLabel;
  final List<String> tiers;
  final String tierValue;
  final String tierShort;
  final String serviceTier;

  /// Base model + optional thinking tier WITHOUT `· Fast` / `· Flex` suffix
  /// (used when the composer renders a compact `[zap]` / `[leaf]` badge — `BF-703`).
  String get baseAndTierText {
    if (tierShort.isEmpty) {
      return modelLabel;
    }
    return '$modelLabel · $tierShort';
  }

  /// Combined capsule label (e.g. `Gemini Neon · 高` or `Claude Opus 4.6 · 高`).
  String get formattedText {
    final StringBuffer sb = StringBuffer(modelLabel);
    if (tierShort.isNotEmpty) {
      sb
        ..write(' · ')
        ..write(tierShort);
    }
    final String st = serviceTier.trim().toLowerCase();
    if (st == 'fast') {
      sb.write(' · Fast');
    } else if (st == 'flex') {
      sb.write(' · Flex');
    }
    return sb.toString();
  }
}

const List<String> _kTierOrder = <String>[
  'default',
  'off',
  'minimal',
  'low',
  'medium',
  'high',
  'xhigh',
  'max',
  'reasoner',
];

final List<RegExp> _kIdTierPatterns = <RegExp>[
  RegExp(
    r'^(.*?)\[(low|medium|med|high|xhigh|minimal|max)\]$',
    caseSensitive: false,
  ),
  RegExp(
    r'^(.*?)\/(low|medium|med|high|xhigh|minimal|max)$',
    caseSensitive: false,
  ),
  RegExp(
    r'^(.*?)[-_\s](low|medium|med|high|xhigh|minimal|max|extended)$',
    caseSensitive: false,
  ),
];

final RegExp _kLabelTierExtractRe = RegExp(
  r'(?:\((low|medium|med|high|xhigh|minimal|max|低|中|高|超高|极高|最小)\)|'
  r'\[(low|medium|med|high|xhigh|minimal|max)\]|'
  r'\s+[-–·]?\s*(low|medium|med|high|xhigh|minimal|max|低|中|高|超高|极高))$',
  caseSensitive: false,
);

final RegExp _kWhitespaceRe = RegExp(r'\s+');

const Map<String, String> _kCnTierMap = <String, String>{
  '低': 'low',
  '中': 'medium',
  '高': 'high',
  '超高': 'xhigh',
  '极高': 'xhigh',
  '最小': 'minimal',
  'med': 'medium',
};

String _normalizeTierToken(String raw) {
  final String trimmed = raw.trim();
  final String low = trimmed.toLowerCase();
  return _kCnTierMap[trimmed] ?? _kCnTierMap[low] ?? low;
}

/// Extracts base model ID, base label, and optional embedded tier from a raw
/// model ID + optional display label (1:1 Desktop `extractModelBaseAndTier`).
ExtractedModelBaseTier extractModelBaseAndTier(
  String vendorId,
  String modelId, [
  String? displayLabel,
]) {
  final String vendor = normalizeCatalogVendorId(vendorId);
  final String id = modelId.trim();
  final String rawLabel = (displayLabel ?? '').trim();
  final String lowId = id.toLowerCase();

  if (vendor == 'opencode') {
    return ExtractedModelBaseTier(
      baseId: id,
      baseLabel: rawLabel.isNotEmpty ? rawLabel : id,
      tier: '',
      hasEmbeddedTier: false,
    );
  }

  if (vendor == 'deepseek') {
    if (lowId == 'deepseek-chat' || lowId.endsWith('/deepseek-chat')) {
      return const ExtractedModelBaseTier(
        baseId: 'deepseek-v3',
        baseLabel: 'DeepSeek',
        tier: 'off',
        hasEmbeddedTier: true,
      );
    }
    if (lowId == 'deepseek-reasoner' || lowId.endsWith('/deepseek-reasoner')) {
      return const ExtractedModelBaseTier(
        baseId: 'deepseek-v3',
        baseLabel: 'DeepSeek',
        tier: 'reasoner',
        hasEmbeddedTier: true,
      );
    }
  }

  for (final RegExp re in _kIdTierPatterns) {
    final RegExpMatch? m = re.firstMatch(id);
    if (m != null) {
      final String? baseMatch = m.group(1);
      final String? tierMatch = m.group(2);
      if (baseMatch != null &&
          baseMatch.isNotEmpty &&
          tierMatch != null &&
          tierMatch.isNotEmpty) {
        final String baseId = baseMatch.trim();
        final String tier = _normalizeTierToken(tierMatch);
        final bool hasDistinctLabel =
            rawLabel.isNotEmpty && rawLabel.toLowerCase() != lowId;
        final String labelSource =
            hasDistinctLabel ? rawLabel : prettifyModelIdFallback(baseId);
        final String baseLabel =
            stripModelTierSuffix(labelSource, vendorId: vendor);
        return ExtractedModelBaseTier(
          baseId: baseId,
          baseLabel: baseLabel,
          tier: tier,
          hasEmbeddedTier: true,
        );
      }
    }
  }

  if (rawLabel.isNotEmpty) {
    final RegExpMatch? lm = _kLabelTierExtractRe.firstMatch(rawLabel);
    if (lm != null) {
      final String rawTier =
          (lm.group(1) ?? lm.group(2) ?? lm.group(3) ?? '').trim();
      final String tier = _normalizeTierToken(rawTier);
      final String baseLabel = stripModelTierSuffix(rawLabel, vendorId: vendor);
      return ExtractedModelBaseTier(
        baseId: baseLabel.toLowerCase().replaceAll(_kWhitespaceRe, '-'),
        baseLabel: baseLabel,
        tier: tier,
        hasEmbeddedTier: true,
      );
    }
  }

  final String fallbackLabel = rawLabel.isNotEmpty
      ? stripModelTierSuffix(rawLabel, vendorId: vendor)
      : prettifyModelIdFallback(id);
  return ExtractedModelBaseTier(
    baseId: id,
    baseLabel: fallbackLabel,
    tier: '',
    hasEmbeddedTier: false,
  );
}

List<String> _sortTiers(Iterable<String> tiers) {
  final List<String> uniq = <String>{
    for (final String t in tiers)
      if (t.trim().isNotEmpty) t.trim().toLowerCase(),
  }.toList();
  uniq.sort((String a, String b) {
    final int ia = _kTierOrder.indexOf(a);
    final int ib = _kTierOrder.indexOf(b);
    if (ia >= 0 && ib >= 0) {
      return ia.compareTo(ib);
    }
    if (ia >= 0) {
      return -1;
    }
    if (ib >= 0) {
      return 1;
    }
    return a.compareTo(b);
  });
  return uniq;
}

/// Default reasoning tiers for a vendor when live/spec tiers are unspecified.
List<String> getVendorDefaultReasoningTiers(
  String vendorId,
  List<String> fallback,
) {
  if (fallback.isNotEmpty) {
    return List<String>.from(fallback);
  }
  return switch (normalizeCatalogVendorId(vendorId)) {
    'claude' => <String>['low', 'medium', 'high', 'max'],
    'codex' => <String>['low', 'medium', 'high', 'xhigh'],
    'gemini' => <String>['low', 'medium', 'high'],
    'deepseek' => <String>['off', 'reasoner'],
    'opencode' => <String>['low', 'medium', 'high', 'xhigh'],
    _ => <String>['low', 'medium', 'high'],
  };
}

class _MutableBaseGroup {
  _MutableBaseGroup({
    required this.baseId,
    required this.label,
    required this.hasEmbedded,
  });

  final String baseId;
  final String label;
  final List<String> modelIds = <String>[];
  final Map<String, String> tierToModelId = <String, String>{};
  bool hasEmbedded;
}

/// Aggregates flat vendor models (e.g. `gemini-4-neon-low`/`medium`/`high`)
/// into unified base model entries with thinking-tier mappings (1:1 Desktop
/// `aggregateBaseModels`).
List<AggregatedBaseModel> aggregateBaseModels({
  required String vendorId,
  required List<String> models,
  Map<String, String>? modelLabels,
  List<String> vendorTiers = const <String>[],
  String defaultTier = 'medium',
}) {
  final String vendor = normalizeCatalogVendorId(vendorId);
  final Map<String, _MutableBaseGroup> groups = <String, _MutableBaseGroup>{};

  for (final String rawId in models) {
    final String id = rawId.trim();
    if (id.isEmpty) {
      continue;
    }
    final String formatted = formatModelDisplayLabel(id, modelLabels);
    final ExtractedModelBaseTier parsed =
        extractModelBaseAndTier(vendor, id, formatted);
    final String key = parsed.baseId.toLowerCase();
    final _MutableBaseGroup entry = groups.putIfAbsent(
      key,
      () => _MutableBaseGroup(
        baseId: parsed.baseId,
        label: parsed.baseLabel.isNotEmpty ? parsed.baseLabel : formatted,
        hasEmbedded: parsed.hasEmbeddedTier,
      ),
    );
    if (!entry.modelIds.contains(id)) {
      entry.modelIds.add(id);
    }
    if (parsed.hasEmbeddedTier && parsed.tier.isNotEmpty) {
      entry.hasEmbedded = true;
      entry.tierToModelId.putIfAbsent(parsed.tier, () => id);
    }
  }

  final List<String> fallbackTiers =
      getVendorDefaultReasoningTiers(vendor, vendorTiers);
  final List<AggregatedBaseModel> result = <AggregatedBaseModel>[];

  for (final _MutableBaseGroup g in groups.values) {
    final List<String> mappedTiers = _sortTiers(g.tierToModelId.keys);
    final bool isSiblingMapped = g.hasEmbedded && mappedTiers.length > 1;
    final List<String> tiers;
    if (isSiblingMapped) {
      tiers = mappedTiers;
    } else if (g.hasEmbedded && mappedTiers.length == 1 && vendor == 'agy') {
      tiers = const <String>[];
    } else if (vendor == 'deepseek') {
      tiers = mappedTiers.isNotEmpty
          ? mappedTiers
          : (vendorTiers.isNotEmpty
              ? List<String>.from(vendorTiers)
              : const <String>[]);
    } else {
      tiers = List<String>.from(fallbackTiers);
    }

    final String cleanDefaultTier = defaultTier.trim().toLowerCase();
    final String defaultModelId =
        (cleanDefaultTier.isNotEmpty ? g.tierToModelId[cleanDefaultTier] : null) ??
            g.tierToModelId['high'] ??
            g.tierToModelId['medium'] ??
            g.tierToModelId['reasoner'] ??
            g.modelIds.first;

    result.add(
      AggregatedBaseModel(
        baseId: g.baseId,
        label: g.label,
        defaultModelId: defaultModelId,
        tiers: List<String>.unmodifiable(tiers),
        tierToModelId: Map<String, String>.unmodifiable(g.tierToModelId),
        isSiblingMapped: isSiblingMapped,
        modelIds: List<String>.unmodifiable(g.modelIds),
      ),
    );
  }
  return List<AggregatedBaseModel>.unmodifiable(result);
}

/// Convenience overload aggregating directly from a [VendorSpec].
List<AggregatedBaseModel> aggregateVendorBaseModels(VendorSpec vendor) {
  final List<String> ids = <String>[];
  final Map<String, String> labels = <String, String>{};
  for (final VendorModelSpec m in vendor.models) {
    final String id = m.id.trim();
    if (id.isEmpty) {
      continue;
    }
    ids.add(id);
    if (m.displayName.trim().isNotEmpty) {
      labels[id] = m.displayName.trim();
    }
  }
  if (ids.isEmpty && vendor.defaultModel.trim().isNotEmpty) {
    ids.add(vendor.defaultModel.trim());
  }
  return aggregateBaseModels(
    vendorId: vendor.id,
    models: ids,
    modelLabels: labels,
    vendorTiers: vendor.reasoningTiers,
    defaultTier: vendor.defaultTier,
  );
}

/// Finds the aggregated base model matching [modelId] (by `baseId` or any
/// concrete sibling ID).
AggregatedBaseModel? findBaseModelForId(
  List<AggregatedBaseModel> groups,
  String? modelId,
) {
  final String target = (modelId ?? '').trim().toLowerCase();
  if (target.isEmpty) {
    return groups.isNotEmpty ? groups.first : null;
  }
  for (final AggregatedBaseModel g in groups) {
    if (g.baseId.toLowerCase() == target) {
      return g;
    }
    if (g.modelIds.any((String id) => id.toLowerCase() == target)) {
      return g;
    }
  }
  return null;
}

/// Resolves the concrete `(modelId, tier)` pair when picking a [tier] for
/// [group] (1:1 Desktop `resolveModelIdForTier`).
({String modelId, String tier}) resolveModelIdForTier(
  AggregatedBaseModel? group,
  String tier,
  String fallbackModelId,
) {
  final String cleanTier = tier.trim().toLowerCase();
  if (group == null) {
    return (modelId: fallbackModelId, tier: cleanTier);
  }
  if (group.isSiblingMapped) {
    final String? mapped = group.tierToModelId[cleanTier];
    if (mapped != null && mapped.isNotEmpty) {
      return (modelId: mapped, tier: cleanTier);
    }
    final String firstTier =
        group.tiers.isNotEmpty ? group.tiers.first : cleanTier;
    return (
      modelId: group.tierToModelId[firstTier] ?? group.defaultModelId,
      tier: firstTier,
    );
  }
  return (
    modelId: fallbackModelId.isNotEmpty ? fallbackModelId : group.defaultModelId,
    tier: cleanTier.isNotEmpty
        ? cleanTier
        : (group.tiers.isNotEmpty ? group.tiers.first : ''),
  );
}

/// Formats a thinking-tier pill label (1:1 Desktop `formatThinkingTierPill`,
/// preserving Mobile's `超高` for `xhigh`).
String formatThinkingTierPill(String tier, {bool compact = false}) {
  return switch (tier.trim().toLowerCase()) {
    'default' => compact ? '默认' : '默认思考',
    'off' => compact ? '关闭' : '标准对话',
    'reasoner' => compact ? '深度推理' : '深度推理 (R1)',
    'minimal' => compact ? '极简' : '极简思考',
    'low' => compact ? '低' : '低思考',
    'medium' => compact ? '中' : '中思考',
    'high' => compact ? '高' : '高思考',
    'xhigh' => compact ? '超高' : '超高思考',
    'max' => compact ? '极高' : '极高思考',
    'extended' => compact ? '扩展' : '扩展思考',
    _ => tier.trim(),
  };
}

VendorSpec? _lookupVendor(String vendorId, List<VendorSpec>? catalogVendors) {
  final String norm = normalizeCatalogVendorId(vendorId);
  final List<VendorSpec> pool = catalogVendors ?? bfVendors;
  for (final VendorSpec v in pool) {
    if (v.id.toLowerCase() == norm) {
      return v;
    }
  }
  return null;
}

/// Resolves Desktop-aligned composer model pill label & active tier metadata.
ComposerModelPillData resolveComposerModelPill({
  required String vendorId,
  required String modelId,
  required String reasoningTier,
  VendorSpec? vendorSpec,
  List<VendorSpec>? catalogVendors,
  String serviceTier = '',
  String fallbackSelectLabel = '选择模型',
}) {
  final String vendor = normalizeCatalogVendorId(vendorId);
  final VendorSpec? spec = vendorSpec ?? _lookupVendor(vendor, catalogVendors);
  final List<String> modelIds =
      spec?.models.map((VendorModelSpec m) => m.id).toList() ?? const <String>[];
  final Map<String, String> modelLabels = <String, String>{
    if (spec != null)
      for (final VendorModelSpec m in spec.models)
        if (m.displayName.trim().isNotEmpty) m.id: m.displayName.trim(),
  };

  final String effectiveId =
      modelId.trim().isNotEmpty ? modelId.trim() : (spec?.defaultModel ?? '');
  final String matchedId =
      resolveMatchingCatalogModel(effectiveId, modelIds) ?? effectiveId;

  final List<AggregatedBaseModel> bases = spec != null
      ? aggregateVendorBaseModels(spec)
      : const <AggregatedBaseModel>[];
  final AggregatedBaseModel? activeBase = findBaseModelForId(bases, matchedId);

  final String rawDisplay = formatModelDisplayLabel(matchedId, modelLabels);
  final ExtractedModelBaseTier extracted = extractModelBaseAndTier(
    vendor,
    matchedId,
    rawDisplay != matchedId ? rawDisplay : null,
  );

  final String modelLabel;
  if (activeBase != null && activeBase.label.isNotEmpty) {
    final String stripped =
        stripModelTierSuffix(activeBase.label, vendorId: vendor);
    modelLabel = stripped.isNotEmpty ? stripped : fallbackSelectLabel;
  } else if (matchedId.isEmpty) {
    modelLabel = fallbackSelectLabel;
  } else if (rawDisplay != matchedId) {
    final String stripped = stripModelTierSuffix(rawDisplay, vendorId: vendor);
    modelLabel = stripped.isNotEmpty ? stripped : fallbackSelectLabel;
  } else {
    final String baseRaw =
        extracted.hasEmbeddedTier ? extracted.baseId : matchedId;
    final String pretty = prettifyModelIdFallback(baseRaw);
    final String stripped = stripModelTierSuffix(pretty, vendorId: vendor);
    modelLabel = stripped.isNotEmpty ? stripped : fallbackSelectLabel;
  }

  final List<String> tiers = activeBase != null
      ? activeBase.tiers
      : (spec?.reasoningTiers ?? const <String>[]);
  final String cleanTier = reasoningTier.trim().toLowerCase();
  final String effectiveTier;
  if (extracted.hasEmbeddedTier && extracted.tier.isNotEmpty) {
    effectiveTier = extracted.tier;
  } else if (cleanTier.isNotEmpty &&
      (tiers.isEmpty || tiers.contains(cleanTier))) {
    effectiveTier = cleanTier;
  } else if (spec != null &&
      spec.defaultTier.isNotEmpty &&
      (tiers.isEmpty || tiers.contains(spec.defaultTier))) {
    effectiveTier = spec.defaultTier;
  } else {
    effectiveTier = tiers.isNotEmpty ? tiers.first : cleanTier;
  }

  final String tierShort =
      (tiers.length > 1 || extracted.tier.isNotEmpty) && effectiveTier.isNotEmpty
          ? formatThinkingTierPill(effectiveTier, compact: true)
          : '';

  final String normalizedSvc = (spec?.supportsFast == true || vendor == 'codex')
      ? serviceTier.trim().toLowerCase()
      : '';

  return ComposerModelPillData(
    modelLabel: modelLabel,
    tiers: tiers,
    tierValue: effectiveTier,
    tierShort: tierShort,
    serviceTier: normalizedSvc,
  );
}

/// Formats the Desktop-identical composer model pill string
/// (e.g. `Gemini Neon · 高`, `Claude Opus 4.6 · 高`, never raw truncated slug).
String formatComposerModelPill(
  String vendorId,
  String modelId,
  String reasoningTier, {
  VendorSpec? vendorSpec,
  List<VendorSpec>? catalogVendors,
  String serviceTier = '',
  String fallbackSelectLabel = '选择模型',
}) {
  return resolveComposerModelPill(
    vendorId: vendorId,
    modelId: modelId,
    reasoningTier: reasoningTier,
    vendorSpec: vendorSpec,
    catalogVendors: catalogVendors,
    serviceTier: serviceTier,
    fallbackSelectLabel: fallbackSelectLabel,
  ).formattedText;
}
