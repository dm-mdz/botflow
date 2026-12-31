import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../proto/gen/rpc.gen.dart';
import '../proto/primary_connector.dart';
import 'todos_tasks_models.dart';
import 'todos_tasks_usage_ops.dart';

/// Authoritative domain state for usage analytics (`4875 acct.usage.query`) and
/// real daily budget policy (`4876 acct.budget.get`) (`BF-702` + `BF-717`).
class UsageState {
  const UsageState({
    this.usageBuckets = const <UsageBucketSummary>[],
    this.todayUsageBuckets,
    this.usageTrendByRange = const <String, List<UsageTrendPoint>>{},
    this.selectedUsageRange = '7d',
    this.budgetConfig,
    this.budgetError,
    this.usageError,
    this.recentTurns = const <UsageTurnRecord>[],
    this.hourlyPoints = const <UsageTrendPoint>[],
    this.totalTurnCount = 0,
    this.sampledTurnCount = 0,
    this.isSampled = false,
  });

  const UsageState.empty()
      : usageBuckets = const <UsageBucketSummary>[],
        todayUsageBuckets = null,
        usageTrendByRange = const <String, List<UsageTrendPoint>>{},
        selectedUsageRange = '7d',
        budgetConfig = null,
        budgetError = null,
        usageError = null,
        recentTurns = const <UsageTurnRecord>[],
        hourlyPoints = const <UsageTrendPoint>[],
        totalTurnCount = 0,
        sampledTurnCount = 0,
        isSampled = false;

  final List<UsageBucketSummary> usageBuckets;
  final List<UsageBucketSummary>? todayUsageBuckets;
  final Map<String, List<UsageTrendPoint>> usageTrendByRange;
  final String selectedUsageRange;
  final UsageBudgetConfig? budgetConfig;
  final String? budgetError;
  final String? usageError;
  final List<UsageTurnRecord> recentTurns;
  final List<UsageTrendPoint> hourlyPoints;
  final int totalTurnCount;
  final int sampledTurnCount;
  final bool isSampled;

  List<UsageTrendPoint> get activeUsageTrend =>
      usageTrendByRange[selectedUsageRange] ?? const <UsageTrendPoint>[];

  int get totalTodayTokens {
    final List<UsageBucketSummary> source = todayUsageBuckets ?? usageBuckets;
    int sum = 0;
    for (final UsageBucketSummary u in source) {
      sum += u.totalTokens;
    }
    return sum;
  }

  double get todayCostUsd {
    final List<UsageBucketSummary> source = todayUsageBuckets ?? usageBuckets;
    double sum = 0.0;
    for (final UsageBucketSummary u in source) {
      sum += u.todayCostUsd;
    }
    return sum;
  }

  int get totalRangeTokens =>
      usageBuckets.fold<int>(0, (int s, UsageBucketSummary b) => s + b.totalTokens);

  double get totalRangeCostUsd =>
      usageBuckets.fold<double>(0.0, (double s, UsageBucketSummary b) => s + b.todayCostUsd);

  double get rangeCacheHitRatePct {
    int input = 0;
    int cacheRead = 0;
    int cacheCreate = 0;
    for (final UsageBucketSummary b in usageBuckets) {
      input += b.inputTokens;
      cacheRead += b.cacheReadTokens;
      cacheCreate += b.cacheCreationTokens;
    }
    return computeCacheHitRatePct(
      inputTokens: input,
      cacheReadTokens: cacheRead,
      cacheCreationTokens: cacheCreate,
    );
  }

  UsageState copyWith({
    List<UsageBucketSummary>? usageBuckets,
    List<UsageBucketSummary>? todayUsageBuckets,
    Map<String, List<UsageTrendPoint>>? usageTrendByRange,
    String? selectedUsageRange,
    UsageBudgetConfig? budgetConfig,
    bool clearBudgetConfig = false,
    String? budgetError,
    bool clearBudgetError = false,
    String? usageError,
    bool clearUsageError = false,
    List<UsageTurnRecord>? recentTurns,
    List<UsageTrendPoint>? hourlyPoints,
    int? totalTurnCount,
    int? sampledTurnCount,
    bool? isSampled,
  }) {
    return UsageState(
      usageBuckets: usageBuckets ?? this.usageBuckets,
      todayUsageBuckets: todayUsageBuckets ?? this.todayUsageBuckets,
      usageTrendByRange: usageTrendByRange ?? this.usageTrendByRange,
      selectedUsageRange: selectedUsageRange ?? this.selectedUsageRange,
      budgetConfig: clearBudgetConfig ? null : (budgetConfig ?? this.budgetConfig),
      budgetError: clearBudgetError ? null : (budgetError ?? this.budgetError),
      usageError: clearUsageError ? null : (usageError ?? this.usageError),
      recentTurns: recentTurns ?? this.recentTurns,
      hourlyPoints: hourlyPoints ?? this.hourlyPoints,
      totalTurnCount: totalTurnCount ?? this.totalTurnCount,
      sampledTurnCount: sampledTurnCount ?? this.sampledTurnCount,
      isSampled: isSampled ?? this.isSampled,
    );
  }
}

class UsageNotifier extends StateNotifier<UsageState> {
  UsageNotifier(super.initial, {required PortableRpcClient rpc}) : _rpc = rpc;

  final PortableRpcClient _rpc;
  int _usageQuerySeq = 0;
  bool _disposed = false;

  void replaceState(UsageState next) {
    if (!mounted) return;
    state = next;
  }

  @override
  void dispose() {
    if (_disposed) return;
    _disposed = true;
    super.dispose();
  }

  /// Applies cold-start `acct.usage.query(4875)` + `acct.budget.get(4876)` responses.
  void applyHydratedUsage({
    required Map<String, Object?>? usageResp,
    Map<String, Object?>? budgetResp,
    int projId = 0,
    DateTime? now,
    int? nowMs,
  }) {
    if (!mounted) return;
    final parsedUsage = usageResp != null
        ? parseUsageRangeDetailed(usageResp, range: '1d', now: now, nowMs: nowMs)
        : null;
    final parsedBudget = budgetResp != null
        ? parseBudgetGetResponse(budgetResp, projId: projId)
        : null;
    final List<UsageBucketSummary> initTodayBuckets =
        parsedUsage?.buckets ?? const <UsageBucketSummary>[];
    final Map<String, List<UsageTrendPoint>> initTrend =
        parsedUsage != null && parsedUsage.points.isNotEmpty
            ? <String, List<UsageTrendPoint>>{'1d': parsedUsage.points}
            : const <String, List<UsageTrendPoint>>{};
    state = UsageState(
      usageBuckets: initTodayBuckets,
      todayUsageBuckets: initTodayBuckets,
      usageTrendByRange: initTrend,
      selectedUsageRange: state.selectedUsageRange,
      budgetConfig: parsedBudget?.config ?? state.budgetConfig,
      budgetError: parsedBudget?.error,
      recentTurns: parsedUsage?.turns ?? const <UsageTurnRecord>[],
      hourlyPoints: parsedUsage?.hourlyPoints ?? const <UsageTrendPoint>[],
      totalTurnCount: parsedUsage?.totalTurnCount ?? 0,
      sampledTurnCount: parsedUsage?.sampledTurnCount ?? 0,
      isSampled: parsedUsage?.isSampled ?? false,
    );
  }

  /// Applies a standalone `4876 acct.budget.get` payload.
  void applyBudgetResponse(Map<String, Object?> resp, {int projId = 0}) {
    if (!mounted) return;
    final parsed = parseBudgetGetResponse(resp, projId: projId);
    state = state.copyWith(
      budgetConfig: parsed.config,
      clearBudgetConfig: parsed.error != null,
      budgetError: parsed.error,
      clearBudgetError: parsed.error == null,
    );
  }

  Future<void> refreshBudget({int projId = 0}) async {
    try {
      final Map<String, Object?> resp = await _rpc.call(
        'acct.budget.get',
        const <String, Object?>{},
        linkId: BfRpcIds.acctBudgetGet,
      );
      applyBudgetResponse(resp, projId: projId);
    } on Object {
      if (mounted) {
        state = state.copyWith(clearBudgetConfig: true, budgetError: '预算查询失败');
      }
    }
  }

  Future<Map<String, Object?>> _callBudgetSafe() async {
    try {
      return await _rpc.call(
        'acct.budget.get',
        const <String, Object?>{},
        linkId: BfRpcIds.acctBudgetGet,
      );
    } on Object {
      return const <String, Object?>{'ok': false, 'error': '预算查询失败'};
    }
  }

  Future<Map<String, Object?>> _callUsageSafe(
    String range, {
    DateTime? now,
    int? nowMs,
  }) async {
    try {
      return await _rpc.call(
        'acct.usage.query',
        <String, Object?>{
          'since_ms': computeUsageSinceMsForRange(range, now: now, nowMs: nowMs),
          'tz_offset_min': computeLocalTzOffsetMin(now: now),
        },
        linkId: BfRpcIds.acctUsageQuery,
      );
    } on Object {
      return const <String, Object?>{'ok': false, 'error': '用量查询失败'};
    }
  }

  /// Switches usage range (`1d` | `7d` | `30d`), querying `4876 acct.budget.get` &
  /// `4875 acct.usage.query` in parallel with monotonic sequence protection and
  /// strict Home `todayUsageBuckets` isolation (`BF-702` + `BF-692`).
  Future<void> selectUsageRange(
    String range, {
    int projId = 0,
    DateTime? now,
    int? nowMs,
  }) async {
    final int reqSeq = ++_usageQuerySeq;
    state = state.copyWith(
      selectedUsageRange: range,
      clearUsageError: true,
    );
    // Start 4876 first, 4875 second synchronously inside parallel `.wait` so both
    // execute concurrently while preserving `acct.usage.query` as latest call order.
    final (Map<String, Object?> budgetResp, Map<String, Object?> usageResp) =
        await (
      _callBudgetSafe(),
      _callUsageSafe(range, now: now, nowMs: nowMs),
    ).wait;

    if (!mounted || reqSeq != _usageQuerySeq) {
      return;
    }

    final parsedBudget = parseBudgetGetResponse(budgetResp, projId: projId);
    final parsedUsage = parseUsageRangeDetailed(
      usageResp,
      range: range,
      now: now,
      nowMs: nowMs,
    );

    if (parsedUsage == null) {
      final Object? errCode = usageResp['error_code'];
      final bool isExplicitErr =
          usageResp['ok'] == false || (errCode is int && errCode != 0);
      final String? errMsg = isExplicitErr
          ? ((usageResp['error_message'] ?? usageResp['error'] ?? '用量查询失败')
              .toString()
              .trim())
          : null;
      state = state.copyWith(
        selectedUsageRange: range,
        budgetConfig: parsedBudget.config,
        clearBudgetConfig: parsedBudget.error != null,
        budgetError: parsedBudget.error,
        clearBudgetError: parsedBudget.error == null,
        usageError: (errMsg != null && errMsg.isNotEmpty) ? errMsg : null,
      );
      return;
    }

    final Map<String, List<UsageTrendPoint>> nextTrend =
        Map<String, List<UsageTrendPoint>>.from(state.usageTrendByRange)
          ..[range] = parsedUsage.points;
    state = state.copyWith(
      selectedUsageRange: range,
      usageBuckets: parsedUsage.buckets,
      todayUsageBuckets: range == '1d'
          ? parsedUsage.buckets
          : (state.todayUsageBuckets ?? state.usageBuckets),
      usageTrendByRange: nextTrend,
      budgetConfig: parsedBudget.config,
      clearBudgetConfig: parsedBudget.error != null,
      budgetError: parsedBudget.error,
      clearBudgetError: parsedBudget.error == null,
      clearUsageError: true,
      recentTurns: parsedUsage.turns,
      hourlyPoints: range == '1d' ? parsedUsage.hourlyPoints : state.hourlyPoints,
      totalTurnCount: parsedUsage.totalTurnCount,
      sampledTurnCount: parsedUsage.sampledTurnCount,
      isSampled: parsedUsage.isSampled,
    );
  }
}
