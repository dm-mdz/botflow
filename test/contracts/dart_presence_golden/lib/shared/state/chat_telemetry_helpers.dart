import 'chat_models.dart';

int? _readMetricInt(Map<String, Object?> map, List<String> keys) {
  for (final String key in keys) {
    final Object? v = map[key];
    if (v is num && !v.isNaN && !v.isInfinite) {
      return v.toInt();
    }
  }
  return null;
}

double? _readMetricDouble(Map<String, Object?> map, List<String> keys) {
  for (final String key in keys) {
    final Object? v = map[key];
    if (v is num && !v.isNaN && !v.isInfinite) {
      return v.toDouble();
    }
  }
  return null;
}

bool? _readMetricBool(Map<String, Object?> map, List<String> keys) {
  for (final String key in keys) {
    final Object? v = map[key];
    if (v is bool) {
      return v;
    }
  }
  return null;
}

/// Returns true if a terminal `TOPIC_TURN_STREAM` payload carries inline
/// context/telemetry fields worth folding into `usageByConv`.
bool hasInlineTelemetryPayload(Map<String, Object?> payload) {
  const List<String> telemetryKeys = <String>[
    'used_tokens',
    'usedTokens',
    'context_window',
    'contextWindow',
    'window_size',
    'windowSize',
    'context_known',
    'contextKnown',
    'has_context',
    'hasContext',
    'context_source',
    'contextSource',
    'output_tps',
    'outputTps',
    'tokens_per_sec',
    'tokensPerSec',
    'ttft_ms',
    'ttftMs',
    'cache_hit_rate',
    'cacheHitRate',
    'cache_hit_ratio',
    'cacheHitRatio',
  ];
  for (final String key in telemetryKeys) {
    if (payload.containsKey(key) && payload[key] != null) {
      return true;
    }
  }
  return false;
}

/// Pure reducer applying a `BF_TOPIC_TURN_METRIC` (topic=6) or `chat.msg.history`
/// `telemetry` payload onto the existing [ContextUsage] for a conversation.
///
/// Enforces R1/R4/R8 invariants:
/// - Stream heartbeats with `used_tokens == 0` and `context_known != true` NEVER
///   clobber an existing positive `usedTokens` or `contextSource`.
/// - Explicit `context_known == true` or `context_source == 'compacted'` allows
///   legitimate resets to `0` (or `after_tokens`).
/// - Fallback cache hit ratio uses split-style additive denominator when
///   `cached > input` so ratios never erroneously saturate to 100%.
ContextUsage reduceTurnMetricPush({
  required ContextUsage? existing,
  required Map<String, Object?> payload,
}) {
  final int incomingTurnId =
      _readMetricInt(payload, const <String>['turn_id', 'turnId']) ?? 0;
  final String rawSource =
      (payload['context_source'] ?? payload['contextSource'] ?? '')
          .toString()
          .trim()
          .toLowerCase();
  final bool isCompacted = rawSource == 'compacted';

  if (existing != null &&
      !isCompacted &&
      incomingTurnId > 0 &&
      existing.turnId > 0 &&
      incomingTurnId < existing.turnId) {
    return existing;
  }

  final int? rawUsed = _readMetricInt(
    payload,
    const <String>['used_tokens', 'usedTokens', 'context_used', 'contextUsed'],
  );
  final int? rawWindow = _readMetricInt(
    payload,
    const <String>[
      'context_window',
      'contextWindow',
      'window_size',
      'windowSize',
      'context_size',
      'contextSize',
      'size',
    ],
  );
  final bool? rawContextKnown = _readMetricBool(
    payload,
    const <String>['context_known', 'contextKnown', 'has_context', 'hasContext'],
  );

  final bool hasPositiveUsed = rawUsed != null && rawUsed > 0;
  final bool shouldUpdateUsed = hasPositiveUsed ||
      (rawContextKnown == true && rawUsed != null) ||
      isCompacted;

  final int nextUsed = shouldUpdateUsed
      ? ((rawUsed != null && rawUsed >= 0) ? rawUsed : 0)
      : (existing?.usedTokens ?? 0);
  final int nextWindow = (rawWindow != null && rawWindow > 0)
      ? rawWindow
      : (existing?.windowSize ?? 0);
  final bool nextContextKnown =
      shouldUpdateUsed ? true : (existing?.contextKnown ?? false);
  final String nextSource =
      shouldUpdateUsed ? rawSource : (existing?.contextSource ?? '');

  final int? rawTtft =
      _readMetricInt(payload, const <String>['ttft_ms', 'ttftMs']);
  final double? rawTps = _readMetricDouble(
    payload,
    const <String>[
      'output_tps',
      'outputTps',
      'tokens_per_sec',
      'tokensPerSec',
      'tps',
    ],
  );
  final int? rawElapsed = _readMetricInt(
    payload,
    const <String>[
      'elapsed_ms',
      'elapsedMs',
      'last_turn_duration_ms',
      'lastTurnDurationMs',
    ],
  );
  final double? rawCache = _readMetricDouble(
    payload,
    const <String>[
      'cache_hit_rate',
      'cacheHitRate',
      'cache_hit_ratio',
      'cacheHitRatio',
    ],
  );

  double? resolvedCache;
  if (rawCache != null && rawCache > 0.0) {
    resolvedCache = rawCache.clamp(0.0, 1.0);
  } else {
    final int inTok = _readMetricInt(
          payload,
          const <String>['input_tokens', 'in_tokens', 'inputTokens'],
        ) ??
        0;
    final int cachedTok = _readMetricInt(
          payload,
          const <String>[
            'cached_input_tokens',
            'cache_read_tokens',
            'cachedInputTokens',
            'cacheReadTokens',
          ],
        ) ??
        0;
    final int cacheCreateTok = _readMetricInt(
          payload,
          const <String>[
            'cache_create_tokens',
            'cache_creation_tokens',
            'cacheCreateTokens',
          ],
        ) ??
        0;
    if (cachedTok > 0 && (inTok > 0 || cacheCreateTok > 0)) {
      final int denom = cachedTok > inTok
          ? (inTok + cachedTok + cacheCreateTok)
          : inTok;
      if (denom > 0) {
        resolvedCache = (cachedTok / denom).clamp(0.0, 1.0);
      }
    }
  }

  final int nextTurnId =
      incomingTurnId > 0 ? incomingTurnId : (existing?.turnId ?? 0);

  return ContextUsage(
    usedTokens: nextUsed,
    windowSize: nextWindow,
    ttftMs: (rawTtft != null && rawTtft > 0)
        ? rawTtft
        : (existing?.ttftMs ?? 0),
    tokensPerSec: (rawTps != null && rawTps > 0.0)
        ? rawTps
        : (existing?.tokensPerSec ?? 0.0),
    lastTurnDurationMs: (rawElapsed != null && rawElapsed > 0)
        ? rawElapsed
        : (existing?.lastTurnDurationMs ?? 0),
    cacheHitRatio: resolvedCache ?? (existing?.cacheHitRatio ?? 0.0),
    contextSource: nextSource,
    contextKnown: nextContextKnown,
    turnId: nextTurnId,
  );
}

/// Pure reducer hydrating `usageByConv[convId]` from `chat.msg.history` `telemetry`
/// without overwriting an active stream or a newer real-time turn snapshot (R2).
ContextUsage? reduceHistoryTelemetryUsage({
  required ContextUsage? existing,
  required TurnStreamSnapshot? liveStream,
  required Map<Object?, Object?> rawTelemetry,
}) {
  if (liveStream != null && liveStream.active) {
    return null;
  }
  final Map<String, Object?> normalized = <String, Object?>{};
  rawTelemetry.forEach((Object? k, Object? v) {
    if (k != null) {
      normalized[k.toString()] = v;
    }
  });
  if (normalized.isEmpty) {
    return null;
  }
  final String source =
      (normalized['context_source'] ?? normalized['contextSource'] ?? '')
          .toString()
          .trim()
          .toLowerCase();
  final int incomingTurnId =
      _readMetricInt(normalized, const <String>['turn_id', 'turnId']) ?? 0;
  if (existing != null && source != 'compacted') {
    if (existing.turnId > 0 &&
        incomingTurnId > 0 &&
        incomingTurnId < existing.turnId) {
      return null;
    }
    if (existing.turnId > 0 && incomingTurnId == 0 && existing.hasKnownContext) {
      return null;
    }
  }
  return reduceTurnMetricPush(existing: existing, payload: normalized);
}

/// Pure reducer resetting context occupancy after compaction or `/clear` (R4).
ContextUsage reduceCompactionResetUsage({
  required ContextUsage? existing,
  int afterTokens = 0,
  int? windowSize,
}) {
  final int safeAfter = afterTokens < 0 ? 0 : afterTokens;
  final int nextWin = (windowSize != null && windowSize > 0)
      ? windowSize
      : (existing?.windowSize ?? 0);
  return ContextUsage(
    usedTokens: safeAfter,
    windowSize: nextWin,
    ttftMs: existing?.ttftMs ?? 0,
    tokensPerSec: existing?.tokensPerSec ?? 0.0,
    lastTurnDurationMs: existing?.lastTurnDurationMs ?? 0,
    cacheHitRatio: existing?.cacheHitRatio ?? 0.0,
    contextSource: 'compacted',
    contextKnown: true,
    turnId: existing?.turnId ?? 0,
  );
}

ChatState _withUpdatedUsage(ChatState state, int convId, ContextUsage usage) {
  final Map<int, ContextUsage> next =
      Map<int, ContextUsage>.from(state.usageByConv);
  next[convId] = usage;
  return state.copyWith(usageByConv: next);
}

/// Applies `BF_TOPIC_TURN_METRIC` payload onto [ChatState].
ChatState reduceTurnMetricIntoState(
  ChatState state,
  Map<String, Object?> payload,
) {
  final int convId =
      _readMetricInt(payload, const <String>['conv_id', 'convId']) ?? 0;
  if (convId <= 0) {
    return state;
  }
  return _withUpdatedUsage(
    state,
    convId,
    reduceTurnMetricPush(existing: state.usageByConv[convId], payload: payload),
  );
}

/// Applies explicit compaction/clear reset onto [ChatState] (R4).
ChatState reduceCompactionResetIntoState(
  ChatState state,
  int convId, {
  int afterTokens = 0,
  int? windowSize,
}) {
  if (convId <= 0) {
    return state;
  }
  return _withUpdatedUsage(
    state,
    convId,
    reduceCompactionResetUsage(
      existing: state.usageByConv[convId],
      afterTokens: afterTokens,
      windowSize: windowSize,
    ),
  );
}

/// Handles `TOPIC_TURN_STREAM` `kind == 'compaction'` events on [ChatState] (R4).
ChatState reduceCompactionStreamPush(
  ChatState state,
  int convId,
  Map<String, Object?> payload,
) {
  final String compState = (payload['state'] ?? payload['phase'] ?? '')
      .toString()
      .trim()
      .toLowerCase();
  if (compState != 'done') {
    return state;
  }
  final int afterTokens =
      _readMetricInt(payload, const <String>['after_tokens', 'afterTokens']) ??
          0;
  final int? win = _readMetricInt(
    payload,
    const <String>['context_window', 'contextWindow', 'window_size'],
  );
  return reduceCompactionResetIntoState(
    state,
    convId,
    afterTokens: afterTokens,
    windowSize: win,
  );
}

/// Hydrates `chat.msg.history` `telemetry` onto [ChatState] on initial page load (R2).
ChatState reduceHistoryTelemetryIntoState(
  ChatState state,
  int convId,
  int beforeSeq,
  Map<String, Object?> resp,
) {
  if (beforeSeq > 0) {
    return state;
  }
  final Object? rawTelemetry = resp['telemetry'];
  if (rawTelemetry is! Map<Object?, Object?>) {
    return state;
  }
  final ContextUsage? hydrated = reduceHistoryTelemetryUsage(
    existing: state.usageByConv[convId],
    liveStream: state.streamsByConv[convId],
    rawTelemetry: rawTelemetry,
  );
  return hydrated == null ? state : _withUpdatedUsage(state, convId, hydrated);
}

/// Applies double-insurance context reset after `/compact` or `/clear` RPC (R4).
ChatState reduceSlashResetResponse(
  ChatState state,
  int convId,
  String cmdName,
  Map<String, Object?> resp,
) {
  final String normalized = cmdName.toLowerCase();
  if (normalized != '/compact' && normalized != '/clear') {
    return state;
  }
  final bool sessionReset = resp['session_reset'] == true ||
      (resp['mode']?.toString().trim().toLowerCase() == 'handoff_fallback');
  if (!sessionReset) {
    return state;
  }
  final int afterTokens =
      _readMetricInt(resp, const <String>['after_tokens', 'afterTokens']) ?? 0;
  return reduceCompactionResetIntoState(state, convId, afterTokens: afterTokens);
}

bool _isPresenceRowBusy(Map<Object?, Object?> row) {
  final Object? rawName = row['state_name'] ?? row['stateName'];
  if (rawName is String) {
    final String s = rawName.trim().toLowerCase();
    if (s == 'starting' || s == 'thinking' || s == 'streaming' || s == 'waiting_user') {
      return true;
    }
    if (s == 'idle' || s == 'error' || s == 'offline') {
      return false;
    }
  }
  final Object? rawState = row['state'] ?? row['status'];
  if (rawState is num) {
    final int code = rawState.toInt();
    // 1=STARTING, 2=THINKING, 3=STREAMING, 4=WAITING_USER
    return code >= 1 && code <= 4;
  }
  if (rawState is String) {
    final String s = rawState.trim().toLowerCase();
    return s == 'starting' || s == 'thinking' || s == 'streaming' || s == 'waiting_user';
  }
  return false;
}

/// Clears stale zombie active streams during `chat.snapshot` recovery without wiping
/// live streams on sync snapshots that omit `active_turns` (C11 `chat.snapshot` only
/// returns `presences`, not `active_turns`).
ChatState reduceClearStaleSnapshotStreams(
  ChatState state,
  Map<String, Object?> snapshot,
) {
  if (state.streamsByConv.isEmpty) {
    return state;
  }
  final Set<int> busyBotIds = <int>{};
  final Set<int> nonBusyBotIds = <int>{};
  final Set<int> busyPresenceConvIds = <int>{};
  final Object? rawPresences = snapshot['presences'];
  if (rawPresences is List<Object?>) {
    for (final Object? item in rawPresences) {
      if (item is! Map<Object?, Object?>) continue;
      final int bid = (item['bot_id'] as num?)?.toInt() ?? 0;
      final int cid = (item['conv_id'] as num?)?.toInt() ??
          (item['active_conv_id'] as num?)?.toInt() ??
          0;
      if (_isPresenceRowBusy(item)) {
        if (bid > 0) busyBotIds.add(bid);
        if (cid > 0) busyPresenceConvIds.add(cid);
      } else if (bid > 0) {
        nonBusyBotIds.add(bid);
      }
    }
  }

  final bool hasExplicitActiveTurns = snapshot.containsKey('active_turns');
  final Set<int> activeConvIds = <int>{...busyPresenceConvIds};
  if (hasExplicitActiveTurns) {
    final Object? rawActiveTurns = snapshot['active_turns'];
    if (rawActiveTurns is List<Object?>) {
      for (final Object? item in rawActiveTurns) {
        if (item is Map<Object?, Object?>) {
          final int cid = (item['conv_id'] as num?)?.toInt() ?? 0;
          if (cid > 0) activeConvIds.add(cid);
        }
      }
    }
  }

  final Map<int, TurnStreamSnapshot> nextStreams =
      Map<int, TurnStreamSnapshot>.from(state.streamsByConv);
  nextStreams.removeWhere((int cid, TurnStreamSnapshot s) {
    if (!s.active) return false;
    if (s.phase == 'sending') return false;
    if (activeConvIds.contains(cid)) return false;
    if (s.botId > 0 && busyBotIds.contains(s.botId)) return false;
    if (hasExplicitActiveTurns) {
      return true;
    }
    // Without an explicit `active_turns` list (e.g. C11 sync `chat.snapshot`),
    // only clear when `presences` authoritatively reports this bot is no longer busy.
    return s.botId > 0 && nonBusyBotIds.contains(s.botId);
  });
  return state.copyWith(streamsByConv: nextStreams);
}
