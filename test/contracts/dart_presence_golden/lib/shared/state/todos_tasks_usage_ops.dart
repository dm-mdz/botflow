import 'todos_decision_parser.dart';
import 'todos_tasks_models.dart';

/// Returns the local timezone offset in minutes (east positive), clamped to `[-840, 840]`.
int computeLocalTzOffsetMin({DateTime? now}) =>
    (now ?? DateTime.now()).timeZoneOffset.inMinutes.clamp(-840, 840);

/// Converts a UI range selector (`1d` | `7d` | `30d`) into local calendar midnight epoch ms.
int computeUsageSinceMsForRange(String range, {DateTime? now, int? nowMs}) {
  final DateTime base = now ??
      (nowMs != null ? DateTime.fromMillisecondsSinceEpoch(nowMs) : DateTime.now());
  final int backDays = range == '1d' ? 0 : (range == '30d' ? 29 : 6);
  final int ms = DateTime(base.year, base.month, base.day - backDays).millisecondsSinceEpoch;
  return ms > 0 ? ms : 0;
}

/// Formats token counts into compact human-readable units (`22.4M`, `480K`, `950`).
String formatCompactTokens(int tokens) {
  if (tokens < 0) return '0';
  if (tokens >= 1000000000) {
    return '${(tokens / 1000000000).toStringAsFixed(2)}B';
  }
  if (tokens >= 1000000) {
    final double m = tokens / 1000000;
    return m >= 100 ? '${m.toStringAsFixed(0)}M' : '${m.toStringAsFixed(1)}M';
  }
  if (tokens >= 1000) {
    final double k = tokens / 1000;
    return k >= 100 ? '${k.toStringAsFixed(0)}K' : '${k.toStringAsFixed(1)}K';
  }
  return '$tokens';
}

/// Computes cache hit rate percentage: `cacheRead / (input + cacheRead + cacheCreation) * 100`.
double computeCacheHitRatePct({
  required int inputTokens,
  required int cacheReadTokens,
  int cacheCreationTokens = 0,
}) {
  final int denom = inputTokens + cacheReadTokens + cacheCreationTokens;
  if (denom <= 0 || cacheReadTokens <= 0) return 0.0;
  return ((cacheReadTokens / denom) * 100.0).clamp(0.0, 100.0);
}

int _readCacheCreate(Map<Object?, Object?> src) =>
    readWireInt(src['cache_creation_tokens'] ?? src['cache_write_tokens'] ?? src['cache_create_tokens']) ?? 0;

String _isoDate(DateTime dt) =>
    '${dt.year.toString().padLeft(4, '0')}-${dt.month.toString().padLeft(2, '0')}-${dt.day.toString().padLeft(2, '0')}';

String _monthDay(String raw, String fallback) {
  final String s = raw.trim();
  if (s.length >= 10 && s[4] == '-' && s[7] == '-') return s.substring(5, 10);
  return s.isNotEmpty ? s : fallback;
}

class _DailyAcc {
  int tokens = 0;
  double cost = 0.0;
  int inputTokens = 0;
  int outputTokens = 0;
  int cacheReadTokens = 0;
  int cacheCreationTokens = 0;
  int reasoningTokens = 0;
  int turns = 0;
}

/// Picks the default selected usage point: latest non-zero day/hour, else last point (`BF-664`).
UsageTrendPoint? pickDefaultUsagePoint(List<UsageTrendPoint> points) {
  if (points.isEmpty) return null;
  for (int i = points.length - 1; i >= 0; i -= 1) {
    if (points[i].tokens > 0 || points[i].costUsd > 0.0) {
      return points[i];
    }
  }
  return points.last;
}

/// Formats compact breakdown summary for the selected usage bar header (`BF-664`).
String formatUsagePointBreakdown(UsageTrendPoint p) {
  final List<String> parts = <String>[
    '${p.tokens} tokens',
    if (p.inputTokens > 0) '入 ${p.inputTokens}',
    if (p.outputTokens > 0) '出 ${p.outputTokens}',
    if (p.cacheReadTokens > 0) '缓存 ${p.cacheReadTokens}',
    if (p.cacheCreationTokens > 0) '写缓存 ${p.cacheCreationTokens}',
    if (p.reasoningTokens > 0) '推理 ${p.reasoningTokens}',
    if (p.turns > 0) '${p.turns} 轮',
  ];
  return parts.join(' · ');
}

UsageBudgetConfig? _parseSingleBudgetMap(Map<Object?, Object?> m) {
  final bool hasBudgetField = m.containsKey('enabled') ||
      m.containsKey('warn_usd') ||
      m.containsKey('block_usd') ||
      m.containsKey('warn_tokens');
  if (!hasBudgetField) return null;
  final Object? rawEnabled = m['enabled'];
  final bool enabled = rawEnabled == true || rawEnabled == 1 || rawEnabled == '1';
  return UsageBudgetConfig(
    scopeType: (m['scope_type'] ?? 'global').toString().trim().isEmpty
        ? 'global'
        : (m['scope_type'] ?? 'global').toString().trim(),
    scopeId: readWireInt(m['scope_id']) ?? 0,
    period: (m['period'] ?? 'daily').toString().trim().isEmpty
        ? 'daily'
        : (m['period'] ?? 'daily').toString().trim(),
    warnUsd: readWireDouble(m['warn_usd']),
    blockUsd: readWireDouble(m['block_usd']),
    warnTokens: readWireInt(m['warn_tokens']) ?? 0,
    enabled: enabled,
  );
}

/// Parses real `4876 acct.budget.get` response (supports single-object & `items`/`budgets` list).
({UsageBudgetConfig? config, String? error}) parseBudgetGetResponse(
  Map<String, Object?> resp, {
  int projId = 0,
}) {
  final Object? errCode = resp['error_code'];
  if (resp['ok'] == false || (errCode is int && errCode != 0)) {
    final String msg = (resp['error_message'] ?? resp['error'] ?? '预算查询失败')
        .toString()
        .trim();
    return (config: null, error: msg.isNotEmpty ? msg : '预算查询失败');
  }
  final Object? listRaw = resp['items'] ?? resp['budgets'];
  if (listRaw is List<Object?>) {
    final List<UsageBudgetConfig> parsed = <UsageBudgetConfig>[];
    for (final Object? entry in listRaw) {
      if (entry is Map<Object?, Object?>) {
        final UsageBudgetConfig? cfg = _parseSingleBudgetMap(entry);
        if (cfg != null) parsed.add(cfg);
      }
    }
    if (parsed.isEmpty) {
      return (config: const UsageBudgetConfig(enabled: false), error: null);
    }
    if (projId > 0) {
      for (final UsageBudgetConfig c in parsed) {
        if (c.enabled && c.scopeType == 'proj' && c.scopeId == projId) {
          return (config: c, error: null);
        }
      }
    }
    for (final UsageBudgetConfig c in parsed) {
      if (c.enabled && c.scopeType == 'global') {
        return (config: c, error: null);
      }
    }
    for (final UsageBudgetConfig c in parsed) {
      if (c.enabled) return (config: c, error: null);
    }
    return (config: parsed.first, error: null);
  }
  final Object? nested = resp['budget'];
  if (nested is Map<Object?, Object?>) {
    final UsageBudgetConfig? cfg = _parseSingleBudgetMap(nested);
    if (cfg != null) return (config: cfg, error: null);
  }
  final UsageBudgetConfig? top = _parseSingleBudgetMap(resp);
  return (config: top ?? const UsageBudgetConfig(enabled: false), error: null);
}

/// Extracts typed recent turn records from `4875 acct.usage.query` `turns[]`.
List<UsageTurnRecord> parseUsageTurnRecords(Map<String, Object?> resp) {
  final Object? rawTurns = resp['turns'];
  if (rawTurns is! List<Object?> || rawTurns.isEmpty) {
    return const <UsageTurnRecord>[];
  }
  final List<UsageTurnRecord> out = <UsageTurnRecord>[];
  for (final Object? entry in rawTurns) {
    if (entry is! Map<Object?, Object?>) continue;
    out.add(
      UsageTurnRecord(
        projId: readWireInt(entry['proj_id']) ?? 0,
        botId: readWireInt(entry['bot_id']) ?? 0,
        vendor: (entry['vendor'] ?? '').toString().trim(),
        model: (entry['model'] ?? '').toString().trim(),
        inputTokens: readWireInt(entry['input_tokens']) ?? 0,
        outputTokens: readWireInt(entry['output_tokens']) ?? 0,
        cacheReadTokens: readWireInt(entry['cache_read_tokens']) ?? 0,
        cacheCreationTokens: _readCacheCreate(entry),
        reasoningTokens: readWireInt(entry['reasoning_tokens']) ?? 0,
        costUsd: readWireDouble(entry['cost_usd']),
        createdMs: readWireInt(entry['created_ms'] ?? entry['ts_ms']) ?? 0,
      ),
    );
  }
  return List<UsageTurnRecord>.unmodifiable(out);
}

/// Aggregates recent `turns[]` into 24 local-hour buckets (`00`..`23`) for `1d` (`BF-702`).
List<UsageTrendPoint> buildHourlyUsagePoints(
  List<UsageTurnRecord> turns, {
  DateTime? now,
  int? nowMs,
}) {
  if (turns.isEmpty) return const <UsageTrendPoint>[];
  final DateTime base = now ??
      (nowMs != null ? DateTime.fromMillisecondsSinceEpoch(nowMs) : DateTime.now());
  final DateTime dayStart = DateTime(base.year, base.month, base.day);
  final DateTime dayEnd = DateTime(base.year, base.month, base.day + 1);
  final List<_DailyAcc> hours = List<_DailyAcc>.generate(24, (_) => _DailyAcc());
  bool anyInDay = false;
  for (final UsageTurnRecord t in turns) {
    if (t.createdMs <= 0) continue;
    final DateTime dt = DateTime.fromMillisecondsSinceEpoch(t.createdMs);
    if (dt.isBefore(dayStart) || !dt.isBefore(dayEnd)) continue;
    final _DailyAcc acc = hours[dt.hour];
    acc.tokens += t.totalTokens;
    acc.cost += t.costUsd;
    acc.inputTokens += t.inputTokens;
    acc.outputTokens += t.outputTokens;
    acc.cacheReadTokens += t.cacheReadTokens;
    acc.cacheCreationTokens += t.cacheCreationTokens;
    acc.reasoningTokens += t.reasoningTokens;
    acc.turns += 1;
    anyInDay = true;
  }
  if (!anyInDay) return const <UsageTrendPoint>[];
  return List<UsageTrendPoint>.generate(24, (int h) {
    final _DailyAcc a = hours[h];
    final String hh = h.toString().padLeft(2, '0');
    return UsageTrendPoint(
      label: hh,
      date: '$hh:00',
      tokens: a.tokens,
      costUsd: a.cost,
      inputTokens: a.inputTokens,
      outputTokens: a.outputTokens,
      cacheReadTokens: a.cacheReadTokens,
      cacheCreationTokens: a.cacheCreationTokens,
      reasoningTokens: a.reasoningTokens,
      turns: a.turns,
    );
  });
}

/// Builds Top destination rankings (`vendor` SQL full-table; `project` / `bot` / `model`
/// aggregated from real `4875` `turns[]`).
List<UsageDestinationRankItem> buildDestinationRankings({
  required String dim,
  required List<UsageBucketSummary> vendorBuckets,
  required List<UsageTurnRecord> turns,
  Map<int, String> projectNames = const <int, String>{},
  Map<int, String> botNames = const <int, String>{},
}) {
  if (dim == 'vendor') {
    final int grand = vendorBuckets.fold<int>(0, (int s, UsageBucketSummary b) => s + b.totalTokens);
    final List<UsageBucketSummary> sorted = List<UsageBucketSummary>.of(vendorBuckets)
      ..sort((UsageBucketSummary a, UsageBucketSummary b) => b.totalTokens.compareTo(a.totalTokens));
    return <UsageDestinationRankItem>[
      for (final UsageBucketSummary b in sorted)
        UsageDestinationRankItem(
          dim: 'vendor',
          key: b.vendorLabel,
          label: b.vendorLabel,
          totalTokens: b.totalTokens,
          inputTokens: b.inputTokens,
          outputTokens: b.outputTokens,
          cacheReadTokens: b.cacheReadTokens,
          cacheCreationTokens: b.cacheCreationTokens,
          reasoningTokens: b.reasoningTokens,
          costUsd: b.todayCostUsd,
          sharePct: grand > 0 ? (b.totalTokens / grand) * 100.0 : 0.0,
          cacheHitPct: computeCacheHitRatePct(
            inputTokens: b.inputTokens,
            cacheReadTokens: b.cacheReadTokens,
            cacheCreationTokens: b.cacheCreationTokens,
          ),
        ),
    ];
  }

  final Map<String, ({String label, _DailyAcc acc})> groups =
      <String, ({String label, _DailyAcc acc})>{};
  for (final UsageTurnRecord t in turns) {
    final String k;
    final String lbl;
    if (dim == 'project') {
      k = 'proj_${t.projId}';
      lbl = t.projId > 0 ? (projectNames[t.projId] ?? '项目 #${t.projId}') : '未归属项目';
    } else if (dim == 'bot') {
      k = 'bot_${t.botId}';
      lbl = t.botId > 0 ? (botNames[t.botId] ?? 'Bot #${t.botId}') : '未归属 Bot';
    } else {
      final String m = t.model.isNotEmpty ? t.model : '未知模型';
      k = 'model_$m';
      lbl = m;
    }
    final ({String label, _DailyAcc acc}) slot =
        groups.putIfAbsent(k, () => (label: lbl, acc: _DailyAcc()));
    slot.acc.tokens += t.totalTokens;
    slot.acc.cost += t.costUsd;
    slot.acc.inputTokens += t.inputTokens;
    slot.acc.outputTokens += t.outputTokens;
    slot.acc.cacheReadTokens += t.cacheReadTokens;
    slot.acc.cacheCreationTokens += t.cacheCreationTokens;
    slot.acc.reasoningTokens += t.reasoningTokens;
    slot.acc.turns += 1;
  }

  final int grand = groups.values.fold<int>(0, (int s, e) => s + e.acc.tokens);
  final List<MapEntry<String, ({String label, _DailyAcc acc})>> entries =
      groups.entries.toList()
        ..sort((a, b) => b.value.acc.tokens.compareTo(a.value.acc.tokens));
  return <UsageDestinationRankItem>[
    for (final MapEntry<String, ({String label, _DailyAcc acc})> e in entries)
      UsageDestinationRankItem(
        dim: dim,
        key: e.key,
        label: e.value.label,
        totalTokens: e.value.acc.tokens,
        inputTokens: e.value.acc.inputTokens,
        outputTokens: e.value.acc.outputTokens,
        cacheReadTokens: e.value.acc.cacheReadTokens,
        cacheCreationTokens: e.value.acc.cacheCreationTokens,
        reasoningTokens: e.value.acc.reasoningTokens,
        turns: e.value.acc.turns,
        costUsd: e.value.acc.cost,
        sharePct: grand > 0 ? (e.value.acc.tokens / grand) * 100.0 : 0.0,
        cacheHitPct: computeCacheHitRatePct(
          inputTokens: e.value.acc.inputTokens,
          cacheReadTokens: e.value.acc.cacheReadTokens,
          cacheCreationTokens: e.value.acc.cacheCreationTokens,
        ),
      ),
  ];
}

List<UsageTrendPoint> _alignDailyPoints(
  Map<String, _DailyAcc> byDate, {
  required String range,
  DateTime? now,
  int? nowMs,
}) {
  if (byDate.isEmpty) return const <UsageTrendPoint>[];
  final DateTime base = now ??
      (nowMs != null ? DateTime.fromMillisecondsSinceEpoch(nowMs) : DateTime.now());
  final int span = range == '1d' ? 1 : (range == '30d' ? 30 : 7);
  final List<String> keys = <String>[
    for (int i = span - 1; i >= 0; i -= 1)
      _isoDate(DateTime(base.year, base.month, base.day - i)),
  ];
  UsageTrendPoint buildPt(String k, _DailyAcc? a) => UsageTrendPoint(
        label: _monthDay(k, range),
        date: k,
        tokens: a?.tokens ?? 0,
        costUsd: a?.cost ?? 0.0,
        inputTokens: a?.inputTokens ?? 0,
        outputTokens: a?.outputTokens ?? 0,
        cacheReadTokens: a?.cacheReadTokens ?? 0,
        cacheCreationTokens: a?.cacheCreationTokens ?? 0,
        reasoningTokens: a?.reasoningTokens ?? 0,
        turns: a?.turns ?? 0,
      );
  if (keys.any(byDate.containsKey)) {
    return <UsageTrendPoint>[for (final String k in keys) buildPt(k, byDate[k])];
  }
  final List<String> sorted = byDate.keys.toList()..sort();
  return <UsageTrendPoint>[for (final String k in sorted) buildPt(k, byDate[k])];
}

/// Full parsed `acct.usage.query(4875)` snapshot (SQL authoritative totals + `daily_buckets[]`
/// + `by_vendor[]` + recent `turns[]` + `isSampled` transparency; ZERO fake `cost*2`/`$20`!).
({
  List<UsageBucketSummary> buckets,
  List<UsageTrendPoint> points,
  List<UsageTurnRecord> turns,
  List<UsageTrendPoint> hourlyPoints,
  int totalTurnCount,
  int sampledTurnCount,
  bool isSampled,
})? parseUsageRangeDetailed(
  Map<String, Object?> resp, {
  required String range,
  DateTime? now,
  int? nowMs,
}) {
  final Object? errCode = resp['error_code'];
  if (resp['ok'] == false || (errCode is int && errCode != 0)) return null;
  final bool hasUsagePayload = resp.containsKey('summary') ||
      resp.containsKey('turns') ||
      resp.containsKey('by_vendor') ||
      resp.containsKey('daily_buckets') ||
      resp.containsKey('input_tokens') ||
      resp.containsKey('output_tokens') ||
      resp.containsKey('cost_usd') ||
      resp.containsKey('row_count');
  if (!hasUsagePayload) return null;

  final bool hasAuthSummary = resp['summary'] is Map<Object?, Object?> ||
      resp.containsKey('row_count') ||
      resp.containsKey('input_tokens') ||
      resp.containsKey('output_tokens') ||
      resp.containsKey('cost_usd');
  final Map<Object?, Object?> summary = resp['summary'] is Map<Object?, Object?>
      ? resp['summary']! as Map<Object?, Object?>
      : resp;
  int readSum(String k) => readWireInt(summary[k] ?? resp[k]) ?? 0;
  final int sumIn = readSum('input_tokens');
  final int sumOut = readSum('output_tokens');
  final int sumCr = readSum('cache_read_tokens');
  final int sumCc = _readCacheCreate(summary) > 0 ? _readCacheCreate(summary) : _readCacheCreate(resp);
  final int sumR = readSum('reasoning_tokens');
  final int sumTotal = sumIn + sumOut + sumCr + sumCc + sumR;
  final double sumCost = readWireDouble(summary['cost_usd'] ?? resp['cost_usd']);
  final int rowCount = readSum('row_count');
  final bool isAuthEmpty = hasAuthSummary && rowCount == 0 && sumTotal == 0 && sumCost == 0.0;

  final bool hasByVendor = resp['by_vendor'] is List<Object?>;
  final List<UsageBucketSummary> sqlVendors = <UsageBucketSummary>[];
  if (hasByVendor) {
    for (final Object? entry in resp['by_vendor']! as List<Object?>) {
      if (entry is! Map<Object?, Object?>) continue;
      final String v = (entry['vendor'] ?? '').toString().trim();
      final double cost = readWireDouble(entry['cost_usd']);
      sqlVendors.add(
        UsageBucketSummary(
          vendorLabel: v.isEmpty ? '当前周期合计' : v,
          todayCostUsd: cost,
          dailyBudgetUsd: 0.0,
          inputTokens: readWireInt(entry['input_tokens']) ?? 0,
          outputTokens: readWireInt(entry['output_tokens']) ?? 0,
          cacheReadTokens: readWireInt(entry['cache_read_tokens']) ?? 0,
          cacheCreationTokens: _readCacheCreate(entry),
          reasoningTokens: readWireInt(entry['reasoning_tokens']) ?? 0,
        ),
      );
    }
  }

  final bool hasDaily = resp['daily_buckets'] is List<Object?>;
  final Map<String, _DailyAcc> sqlDaily = <String, _DailyAcc>{};
  if (hasDaily) {
    for (final Object? entry in resp['daily_buckets']! as List<Object?>) {
      if (entry is! Map<Object?, Object?>) continue;
      final String dateKey = (entry['date'] ?? '').toString().trim();
      final int inT = readWireInt(entry['input_tokens']) ?? 0;
      final int outT = readWireInt(entry['output_tokens']) ?? 0;
      final int crT = readWireInt(entry['cache_read_tokens']) ?? 0;
      final int ccT = _readCacheCreate(entry);
      final int rT = readWireInt(entry['reasoning_tokens']) ?? 0;
      final int turns = readWireInt(entry['turns'] ?? entry['turn_count'] ?? entry['row_count']) ?? 0;
      final double cost = readWireDouble(entry['cost_usd']);
      final String k = dateKey.isNotEmpty ? dateKey : range;
      final _DailyAcc acc = sqlDaily.putIfAbsent(k, _DailyAcc.new);
      acc.tokens += inT + outT + crT + ccT + rT;
      acc.cost += cost;
      acc.inputTokens += inT;
      acc.outputTokens += outT;
      acc.cacheReadTokens += crT;
      acc.cacheCreationTokens += ccT;
      acc.reasoningTokens += rT;
      acc.turns += turns;
    }
  }

  final List<UsageTurnRecord> turnRecords =
      isAuthEmpty ? const <UsageTurnRecord>[] : parseUsageTurnRecords(resp);

  final Map<String, List<num>> legVendor = <String, List<num>>{};
  final Map<String, _DailyAcc> legDay = <String, _DailyAcc>{};
  if (!isAuthEmpty && (!hasByVendor || !hasDaily) && turnRecords.isNotEmpty) {
    for (final UsageTurnRecord t in turnRecords) {
      final String vKey = t.vendor.isEmpty ? '当前周期合计' : t.vendor;
      if (!hasByVendor) {
        final List<num> acc = legVendor.putIfAbsent(vKey, () => <num>[0, 0, 0.0]);
        acc[0] = (acc[0] as int) + t.inputTokens;
        acc[1] = (acc[1] as int) + t.outputTokens;
        acc[2] = (acc[2] as double) + t.costUsd;
      }
      if (!hasDaily) {
        final DateTime? utc = t.createdMs > 0
            ? DateTime.fromMillisecondsSinceEpoch(t.createdMs, isUtc: true)
            : null;
        final String dayKey = utc != null ? _isoDate(utc) : range;
        final _DailyAcc dAcc = legDay.putIfAbsent(dayKey, _DailyAcc.new);
        dAcc.tokens += t.totalTokens;
        dAcc.cost += t.costUsd;
        dAcc.inputTokens += t.inputTokens;
        dAcc.outputTokens += t.outputTokens;
        dAcc.cacheReadTokens += t.cacheReadTokens;
        dAcc.cacheCreationTokens += t.cacheCreationTokens;
        dAcc.reasoningTokens += t.reasoningTokens;
        dAcc.turns += 1;
      }
    }
  }

  final List<UsageBucketSummary> buckets;
  if (sqlVendors.isNotEmpty) {
    buckets = sqlVendors;
  } else if (isAuthEmpty || hasByVendor) {
    buckets = const <UsageBucketSummary>[];
  } else if (legVendor.isNotEmpty) {
    buckets = <UsageBucketSummary>[
      for (final MapEntry<String, List<num>> e in legVendor.entries)
        UsageBucketSummary(
          vendorLabel: e.key,
          todayCostUsd: e.value[2].toDouble(),
          dailyBudgetUsd: 0.0,
          inputTokens: e.value[0].toInt(),
          outputTokens: e.value[1].toInt(),
        ),
    ];
  } else if (sumTotal > 0 || sumCost > 0.0 || rowCount > 0) {
    buckets = <UsageBucketSummary>[
      UsageBucketSummary(
        vendorLabel: '当前周期合计',
        todayCostUsd: sumCost,
        dailyBudgetUsd: 0.0,
        inputTokens: sumIn,
        outputTokens: sumOut,
        cacheReadTokens: sumCr,
        cacheCreationTokens: sumCc,
        reasoningTokens: sumR,
      ),
    ];
  } else {
    buckets = const <UsageBucketSummary>[];
  }

  final List<UsageTrendPoint> points;
  if (sqlDaily.isNotEmpty) {
    points = _alignDailyPoints(sqlDaily, range: range, now: now, nowMs: nowMs);
  } else if (isAuthEmpty || hasDaily) {
    points = const <UsageTrendPoint>[];
  } else if (legDay.isNotEmpty) {
    final List<String> days = legDay.keys.toList()..sort();
    points = <UsageTrendPoint>[
      for (final String d in days)
        UsageTrendPoint(
          label: _monthDay(d, range),
          date: d,
          tokens: legDay[d]!.tokens,
          costUsd: legDay[d]!.cost,
          inputTokens: legDay[d]!.inputTokens,
          outputTokens: legDay[d]!.outputTokens,
          cacheReadTokens: legDay[d]!.cacheReadTokens,
          cacheCreationTokens: legDay[d]!.cacheCreationTokens,
          reasoningTokens: legDay[d]!.reasoningTokens,
          turns: legDay[d]!.turns,
        ),
    ];
  } else if (sumTotal > 0 || sumCost > 0.0) {
    points = <UsageTrendPoint>[
      UsageTrendPoint(
        label: range,
        date: range,
        tokens: sumTotal,
        costUsd: sumCost,
        inputTokens: sumIn,
        outputTokens: sumOut,
        cacheReadTokens: sumCr,
        cacheCreationTokens: sumCc,
        reasoningTokens: sumR,
        turns: rowCount,
      ),
    ];
  } else {
    points = const <UsageTrendPoint>[];
  }

  final int totalTurns = rowCount > 0 ? rowCount : turnRecords.length;
  final int sampledTurns = turnRecords.length;
  final bool isSampled = totalTurns > sampledTurns && sampledTurns > 0;
  final List<UsageTrendPoint> hourlyPoints = range == '1d'
      ? buildHourlyUsagePoints(turnRecords, now: now, nowMs: nowMs)
      : const <UsageTrendPoint>[];

  return (
    buckets: buckets,
    points: points,
    turns: turnRecords,
    hourlyPoints: hourlyPoints,
    totalTurnCount: totalTurns,
    sampledTurnCount: sampledTurns,
    isSampled: isSampled,
  );
}

/// Backward-compatible wrapper returning `(buckets, points)`.
({List<UsageBucketSummary> buckets, List<UsageTrendPoint> points})?
    parseUsageRangeResponse(
  Map<String, Object?> resp, {
  required String range,
  DateTime? now,
  int? nowMs,
}) {
  final parsed = parseUsageRangeDetailed(resp, range: range, now: now, nowMs: nowMs);
  if (parsed == null) return null;
  return (buckets: parsed.buckets, points: parsed.points);
}
