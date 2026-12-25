import 'dart:convert';

/// Normalizes vendor aliases (e.g. `antigravity` -> `agy`).
String normalizeCatalogVendorId(String raw) {
  final String low = raw.trim().toLowerCase();
  if (low == 'antigravity') {
    return 'agy';
  }
  return low;
}

final RegExp _kWhitespaceOrUnderscoreRe = RegExp(r'[\s_]+');
final RegExp _kDashOrUnderscoreRe = RegExp(r'[-_]+');
final RegExp _kDigitsOnlyRe = RegExp(r'^\d+$');
final RegExp _kStartsWithDigitRe = RegExp(r'^[0-9]');
final RegExp _kWhitespaceRe = RegExp(r'\s+');

final RegExp _kLabelTierStripRe = RegExp(
  r'\s*(?:\((?:low|medium|med|high|xhigh|minimal|max|低|中|高|超高|极高|最小)\)|'
  r'\[(?:low|medium|med|high|xhigh|minimal|max)\]|'
  r'(?:^|\s)(?:低思考|中思考|高思考|超高思考|极高思考))$',
  caseSensitive: false,
);

final RegExp _kLabelUnbracketedTierStripRe = RegExp(
  r'\s+[-–·]?\s*(?:low|medium|med|high|xhigh|minimal|max|低|中|高|超高|极高)$',
  caseSensitive: false,
);

List<String>? _parseCompositeParts(String modelId) {
  final String trimmed = modelId.trim();
  if (!trimmed.startsWith('[') || !trimmed.endsWith(']')) {
    return null;
  }
  try {
    final Object? parsed = jsonDecode(trimmed);
    if (parsed is! List<Object?>) {
      return null;
    }
    final List<String> parts = <String>[];
    for (final Object? item in parsed) {
      if (item is String && item.trim().isNotEmpty) {
        parts.add(item.trim());
      }
    }
    return parts.isNotEmpty ? parts : null;
  } on Object {
    return null;
  }
}

/// Canonicalizes a model ID for case/separator-insensitive matching (1:1
/// Desktop `lib/model-display.ts` `canonicalizeModelId`).
String canonicalizeModelId(String modelId) {
  final String trimmed = modelId.trim();
  if (trimmed.isEmpty) {
    return '';
  }
  final List<String>? parts = _parseCompositeParts(trimmed);
  if (parts != null) {
    return jsonEncode(parts.map((String p) => p.toLowerCase()).toList());
  }
  return trimmed.toLowerCase().replaceAll(_kWhitespaceOrUnderscoreRe, '-');
}

/// Resolves a model ID against a catalog model list using exact, canonical, or
/// composite short-name match.
String? resolveMatchingCatalogModel(
  String? modelId,
  List<String> catalogModels,
) {
  final String trimmed = (modelId ?? '').trim();
  if (trimmed.isEmpty || catalogModels.isEmpty) {
    return null;
  }
  if (catalogModels.contains(trimmed)) {
    return trimmed;
  }
  final String canon = canonicalizeModelId(trimmed);
  for (final String candidate in catalogModels) {
    if (canonicalizeModelId(candidate) == canon) {
      return candidate;
    }
  }
  final List<String>? parts = _parseCompositeParts(trimmed);
  final String shortName =
      parts != null && parts.length >= 2 ? parts[1] : trimmed;
  for (final String candidate in catalogModels) {
    final List<String>? cParts = _parseCompositeParts(candidate);
    if (cParts != null && cParts.length >= 2 && cParts[1] == shortName) {
      return candidate;
    }
  }
  return null;
}

String? _lookupModelLabel(String modelId, Map<String, String>? modelLabels) {
  if (modelLabels == null || modelLabels.isEmpty) {
    return null;
  }
  final String? direct = modelLabels[modelId];
  if (direct != null && direct.trim().isNotEmpty) {
    return direct.trim();
  }
  final String canon = canonicalizeModelId(modelId);
  for (final MapEntry<String, String> entry in modelLabels.entries) {
    if (entry.value.trim().isNotEmpty &&
        canonicalizeModelId(entry.key) == canon) {
      return entry.value.trim();
    }
  }
  return null;
}

/// Resolves explicit display label from [modelLabels] or formats composite IDs.
String formatModelDisplayLabel(
  String modelId, [
  Map<String, String>? modelLabels,
]) {
  final String trimmed = modelId.trim();
  if (trimmed.isEmpty) {
    return '';
  }
  final String? explicitLabel = _lookupModelLabel(trimmed, modelLabels);
  if (explicitLabel != null) {
    return explicitLabel;
  }
  final List<String>? parts = _parseCompositeParts(trimmed);
  if (parts != null) {
    if (parts.length >= 2) {
      final String provider = parts[0];
      final String model = parts[1];
      final String lowProv = provider.toLowerCase();
      if (lowProv == 'official' ||
          lowProv == 'deepseek' ||
          lowProv.endsWith('-official') ||
          lowProv.endsWith('_official')) {
        return model;
      }
      return '$model · $provider';
    }
    if (parts.length == 1) {
      return parts[0];
    }
  }
  return trimmed;
}

String _prettifyModelSegment(String segment) {
  final List<String> parts = segment
      .split(_kDashOrUnderscoreRe)
      .where((String s) => s.isNotEmpty)
      .map((String part) {
    final String low = part.toLowerCase();
    return switch (low) {
      'gpt' => 'GPT',
      'o1' || 'o3' || 'o4' => low,
      'claude' => 'Claude',
      'gemini' => 'Gemini',
      'deepseek' => 'DeepSeek',
      'codex' => 'Codex',
      'opencode' => 'OpenCode',
      'pro' => 'Pro',
      'flash' => 'Flash',
      'mini' => 'Mini',
      'nano' => 'Nano',
      'sonnet' => 'Sonnet',
      'opus' => 'Opus',
      'haiku' => 'Haiku',
      _ => _kStartsWithDigitRe.hasMatch(part)
          ? part
          : '${part[0].toUpperCase()}${part.substring(1)}',
    };
  }).toList();
  final StringBuffer out = StringBuffer();
  for (int i = 0; i < parts.length; i++) {
    final String cur = parts[i];
    final String prev = i > 0 ? parts[i - 1] : '';
    final String sep = i == 0
        ? ''
        : (_kDigitsOnlyRe.hasMatch(prev) && _kDigitsOnlyRe.hasMatch(cur)
            ? '.'
            : ' ');
    out
      ..write(sep)
      ..write(cur);
  }
  return out.toString();
}

/// Converts raw model slugs (e.g. `gemini-4-neon`, `claude-opus-4-6`) into
/// human-friendly titles (`Gemini 4 Neon`, `Claude Opus 4.6`) when no live
/// `display_name` is available.
String prettifyModelIdFallback(String rawId) {
  final String trimmed = rawId.trim();
  if (trimmed.isEmpty || _kWhitespaceRe.hasMatch(trimmed)) {
    return trimmed;
  }
  if (trimmed.contains('/')) {
    return trimmed
        .split('/')
        .where((String s) => s.isNotEmpty)
        .map(_prettifyModelSegment)
        .join(' / ');
  }
  return _prettifyModelSegment(trimmed);
}

/// Strips trailing thinking-tier annotations like `(High)`, `[medium]`, `· 高`
/// from a model display label.
String stripModelTierSuffix(String label, {String? vendorId}) {
  final String original = label.trim();
  if (original.isEmpty) {
    return '';
  }
  if (vendorId != null && normalizeCatalogVendorId(vendorId) == 'opencode') {
    return original;
  }
  String out = original;
  String prev = '';
  while (out != prev) {
    prev = out;
    out = out.replaceAll(_kLabelTierStripRe, '').trim();
    final String unbracketed =
        out.replaceAll(_kLabelUnbracketedTierStripRe, '').trim();
    if (unbracketed.isNotEmpty) {
      out = unbracketed;
    }
  }
  return out.isNotEmpty ? out : original;
}
