import 'cluster_state.dart';

/// Vendor quota progress bucket for Drawer `QuotaAccordionCard` (`acct.quota.get`).
class QuotaBucketItem {
  const QuotaBucketItem({
    required this.vendorId,
    required this.vendorLabel,
    required this.windowLabel,
    required this.usedRatio,
    required this.remainingLabel,
    required this.resetLabel,
    this.groupLabel = '',
  });

  final String vendorId;
  final String vendorLabel;
  final String windowLabel;
  final double usedRatio;
  final String remainingLabel;
  final String resetLabel;
  final String groupLabel;
}

/// Normalizes raw upstream quota pool/group names (`BF-741` parity with Desktop).
String normalizeQuotaGroupLabel(String raw) {
  final String clean = raw.trim();
  if (clean.isEmpty) {
    return '';
  }
  final String low = clean.toLowerCase();
  if (low == 'default' || clean == '默认额度') {
    return '';
  }
  if (low.contains('gemini')) {
    return 'Gemini';
  }
  if (low.contains('claude') && low.contains('gpt')) {
    return 'Claude/GPT';
  }
  return clean;
}

/// Canonical deterministic pool priority rank (`Gemini` = 0 primary,
/// `Claude/GPT` = 1 subordinate, others = 2 preserving arrival order).
int quotaPoolRank(String groupLabel) {
  final String low = groupLabel.trim().toLowerCase();
  if (low.contains('gemini')) {
    return 0;
  }
  if (low.contains('claude') || low.contains('gpt')) {
    return 1;
  }
  return 2;
}

/// Grouped pool within a single vendor channel (`BF-741`).
class QuotaPoolGroup {
  const QuotaPoolGroup({
    required this.groupLabel,
    required this.isPrimary,
    required this.buckets,
  });

  final String groupLabel;
  final bool isPrimary;
  final List<QuotaBucketItem> buckets;
}

/// Groups a vendor's buckets by normalized pool label, sorting `Gemini` first
/// (primary) and `Claude/GPT` second (subordinate) regardless of upstream order.
List<QuotaPoolGroup> groupQuotaBucketsByPool(List<QuotaBucketItem> buckets) {
  final Map<String, List<QuotaBucketItem>> byPool =
      <String, List<QuotaBucketItem>>{};
  final List<String> arrivalOrder = <String>[];
  for (final QuotaBucketItem b in buckets) {
    final String label = normalizeQuotaGroupLabel(b.groupLabel);
    if (!byPool.containsKey(label)) {
      byPool[label] = <QuotaBucketItem>[];
      arrivalOrder.add(label);
    }
    byPool[label]!.add(b);
  }
  final List<({String label, int rank, int idx})> ranked =
      <({String label, int rank, int idx})>[
    for (int i = 0; i < arrivalOrder.length; i++)
      (label: arrivalOrder[i], rank: quotaPoolRank(arrivalOrder[i]), idx: i),
  ]..sort((a, b) {
      final int r = a.rank.compareTo(b.rank);
      return r != 0 ? r : a.idx.compareTo(b.idx);
    });
  return <QuotaPoolGroup>[
    for (int i = 0; i < ranked.length; i++)
      QuotaPoolGroup(
        groupLabel: ranked[i].label,
        isPrimary: i == 0,
        buckets: List<QuotaBucketItem>.unmodifiable(byPool[ranked[i].label]!),
      ),
  ];
}

/// Returns true iff [vendorId] + [pools] should render the BF-741 dual-pool
/// hierarchy: strictly scoped to multi-pool Antigravity (`agy`) so Codex,
/// Claude, and all non-`agy` vendors keep their exact baseline layouts.
bool shouldUseAgyDualPoolLayout(String vendorId, List<QuotaPoolGroup> pools) =>
    vendorId.trim().toLowerCase() == 'agy' && pools.length > 1;

/// Stable unique widget key string for a quota progress bar (`BF-741`).
/// Keeps legacy `quota_bar_<vendor>_<window>` when [QuotaBucketItem.groupLabel] is empty.
String quotaBarWidgetKey(QuotaBucketItem b) {
  final String grp = normalizeQuotaGroupLabel(b.groupLabel);
  if (grp.isEmpty) {
    return 'quota_bar_${b.vendorId}_${b.windowLabel}';
  }
  return 'quota_bar_${b.vendorId}_${grp}_${b.windowLabel}';
}

/// Formats the vendor summary quota badge (`BF-741` parity with Desktop
/// `vendor-connection.ts`): for multi-pool `agy`, derives min remaining %
/// strictly from the Gemini primary pool so a depleted Claude/GPT pool never
/// drags the Antigravity badge down.
String formatVendorQuotaSummaryBadge(
  String normalizedVendorId,
  List<QuotaBucketItem> matchingBuckets,
) {
  final List<QuotaBucketItem> valid = <QuotaBucketItem>[];
  for (final QuotaBucketItem b in matchingBuckets) {
    final String lbl = b.remainingLabel.trim();
    if (lbl.isEmpty ||
        lbl.contains('未登录') ||
        lbl.contains('未绑定') ||
        lbl.toLowerCase().contains('unlinked')) {
      continue;
    }
    valid.add(b);
  }
  if (valid.isEmpty) {
    return '';
  }
  List<QuotaBucketItem> candidates = valid;
  if (normalizedVendorId == 'agy') {
    final List<QuotaPoolGroup> pools = groupQuotaBucketsByPool(valid);
    for (final QuotaPoolGroup p in pools) {
      if (quotaPoolRank(p.groupLabel) == 0 && p.buckets.isNotEmpty) {
        candidates = p.buckets;
        break;
      }
    }
  }
  double? minRem;
  for (final QuotaBucketItem b in candidates) {
    if (b.usedRatio >= 0.0 && b.usedRatio <= 1.0) {
      final double rem = (1.0 - b.usedRatio).clamp(0.0, 1.0);
      if (minRem == null || rem < minRem) {
        minRem = rem;
      }
    }
  }
  if (minRem != null) {
    return '剩余 ${(minRem * 100).round()}%';
  }
  return candidates.first.remainingLabel.trim();
}

/// Default CLI quota vendors probed when no host-specific harness list is given.
const List<String> kDefaultQuotaVendors = <String>[
  'agy',
  'codex',
  'claude',
];

/// Deduplicates and normalizes vendor IDs, falling back to [kDefaultQuotaVendors].
List<String> normalizeQuotaVendors(List<String> vendors) {
  final List<String> out = <String>[];
  final Set<String> seen = <String>{};
  for (final String raw in vendors) {
    final String id = raw.trim().toLowerCase();
    if (id.isNotEmpty && seen.add(id)) {
      out.add(id);
    }
  }
  return out.isNotEmpty ? out : kDefaultQuotaVendors;
}

/// Returns true iff an `acct.quota.{get,probe}` RPC response indicates host offline.
bool isOfflineQuotaResponse(Map<String, Object?> resp) {
  if (resp['offline'] == true) {
    return true;
  }
  final String src = (resp['data_source'] ?? '').toString().toLowerCase();
  final String code = (resp['error_code'] ?? '').toString().toUpperCase();
  return src == 'offline' || code == 'DEVICE_OFFLINE';
}

/// Returns true iff an `acct.quota.{get,probe}` RPC response indicates timeout.
bool isTimeoutQuotaResponse(Map<String, Object?> resp) {
  if (resp['timed_out'] == true) {
    return true;
  }
  final String src = (resp['data_source'] ?? '').toString().toLowerCase();
  final String code = (resp['error_code'] ?? '').toString().toUpperCase();
  return src == 'timeout' || code == 'TIMEOUT';
}

/// Returns true iff [resp] carries a terminal/structured quota probe outcome.
bool hasStructuredQuotaOutcome(Map<String, Object?> resp) {
  if (isOfflineQuotaResponse(resp) || isTimeoutQuotaResponse(resp)) {
    return true;
  }
  if (resp['valid'] == true) {
    return true;
  }
  final Object? buckets = resp['buckets'];
  return buckets is List<Object?> && buckets.isNotEmpty;
}

/// Returns true iff [resp] carries a stale/estimated quota snapshot (`BF-670`).
bool isQuotaResponseStale(Map<String, Object?> resp) {
  if (resp['stale'] == true) {
    return true;
  }
  final String src = (resp['data_source'] ?? '').toString().trim().toLowerCase();
  return src == 'estimated' || src == 'stale' || src == 'cache';
}

/// Formats relative elapsed copy for the last successful quota probe (`BF-670`).
String formatQuotaUpdatedAgo(int lastProbedAtMs, {int? nowMs}) {
  if (lastProbedAtMs <= 0) {
    return '';
  }
  final int now = nowMs ?? DateTime.now().millisecondsSinceEpoch;
  final int deltaSec = ((now - lastProbedAtMs) / 1000).floor();
  if (deltaSec < 60) {
    return '更新于刚刚';
  }
  final int mins = deltaSec ~/ 60;
  if (mins < 60) {
    return '更新于 $mins 分钟前';
  }
  final int hrs = mins ~/ 60;
  return '更新于 $hrs 小时前';
}

/// Returns true iff [node] has at least one enabled executable Harness capability.
bool hasEnabledHarnessCap(ClusterNode node) =>
    node.harnessCaps.values.any((HarnessCapEntry c) => c.enabled);

/// Canonical cross-client harness readiness check (`BF-669` + `BF-677` parity with Desktop
/// `cluster.svelte.ts:40-44` & live C11 `bot_cap`):
/// - `'harness_ready'` -> `true`
/// - `'managed_only'` | `'control_only'` -> `false`
/// - empty legacy fallback -> `n.isComputer && hasEnabledHarnessCap(n)`.
bool isNodeHarnessReady(ClusterNode n) {
  final String cap = n.botCap.trim().toLowerCase();
  if (cap == 'harness_ready') {
    return true;
  }
  if (cap == 'managed_only' || cap == 'control_only') {
    return false;
  }
  return n.isComputer && hasEnabledHarnessCap(n);
}

/// Filters cluster nodes strictly to currently ONLINE desktop compute hosts
/// passing [isNodeHarnessReady] (`BF-669` / `BF-677`).
List<ClusterNode> resolveEligibleQuotaNodes(ClusterState cluster) {
  final List<ClusterNode> list = cluster.nodes
      .where(
        (ClusterNode n) => n.isComputer && n.online && isNodeHarnessReady(n),
      )
      .toList();
  bool isPrim(ClusterNode n) =>
      n.isPrimary ||
      (cluster.primaryDeviceId.isNotEmpty &&
          n.deviceId == cluster.primaryDeviceId);
  list.sort((ClusterNode a, ClusterNode b) {
    final int primCmp = (isPrim(a) ? 0 : 1).compareTo(isPrim(b) ? 0 : 1);
    if (primCmp != 0) {
      return primCmp;
    }
    return a.displayName.toLowerCase().compareTo(b.displayName.toLowerCase());
  });
  return list;
}

/// Resolves the fallback online harness node (Primary first, else first online).
ClusterNode? resolveQuotaFallbackNode(
  List<ClusterNode> eligibleNodes,
  String primaryDeviceId,
) {
  if (eligibleNodes.isEmpty) {
    return null;
  }
  for (final ClusterNode n in eligibleNodes) {
    if (n.isPrimary ||
        (primaryDeviceId.isNotEmpty && n.deviceId == primaryDeviceId)) {
      return n;
    }
  }
  return eligibleNodes.first;
}

/// Resolves the active online harness compute node from [selectedDeviceId],
/// falling back cleanly to Primary or the first online harness host.
ClusterNode? resolveActiveQuotaNode(
  List<ClusterNode> eligibleNodes,
  String selectedDeviceId, {
  String primaryDeviceId = '',
}) {
  if (eligibleNodes.isEmpty) {
    return null;
  }
  final String sel = selectedDeviceId.trim();
  if (sel.isNotEmpty) {
    for (final ClusterNode n in eligibleNodes) {
      if (n.deviceId == sel) {
        return n;
      }
    }
  }
  return resolveQuotaFallbackNode(eligibleNodes, primaryDeviceId);
}

/// Derives quota-capable CLI vendors enabled on [node].
List<String> resolveQuotaVendorsForNode(ClusterNode? node) {
  if (node == null || node.harnessCaps.isEmpty) {
    return kDefaultQuotaVendors;
  }
  const Set<String> quotaCapable = <String>{'agy', 'codex', 'claude', 'gemini'};
  final List<String> enabled = <String>[];
  for (final MapEntry<String, HarnessCapEntry> e in node.harnessCaps.entries) {
    final String id = e.key.trim().toLowerCase();
    if (e.value.enabled && quotaCapable.contains(id)) {
      enabled.add(id);
    }
  }
  return enabled.isNotEmpty ? enabled : kDefaultQuotaVendors;
}
