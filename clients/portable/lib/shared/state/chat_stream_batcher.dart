import 'dart:async';

import 'package:flutter/scheduler.dart';

/// Per-conversation coalesced stream delta bucket (`BF-497`).
class PendingStreamDeltaBatch {
  PendingStreamDeltaBatch({
    required this.convId,
    required this.turnId,
    required this.turnUid,
    required this.botId,
    required this.kind,
    required this.blockSeq,
    required this.turnStartedMs,
    required this.startedAtMs,
    required this.serverNowMs,
    required this.localAnchorStart,
    required this.hasAuthoritativeStart,
    required this.lastNowMs,
    required this.delta,
  });

  final int convId;
  final int turnId;
  final String turnUid;
  final int botId;

  /// `'delta'` | `'thinking'`
  final String kind;
  final int blockSeq;
  int turnStartedMs;
  int startedAtMs;
  int serverNowMs;
  bool localAnchorStart;
  bool hasAuthoritativeStart;
  int lastNowMs;
  String delta;

  Map<String, Object?> toPayload() => <String, Object?>{
        'conv_id': convId,
        'kind': kind,
        'bot_id': botId,
        'turn_id': turnId,
        if (turnUid.isNotEmpty) 'turn_uid': turnUid,
        if (blockSeq > 0) 'block_seq': blockSeq,
        if (turnStartedMs > 0) 'turn_started_ms': turnStartedMs,
        if (startedAtMs > 0) 'started_at_ms': startedAtMs,
        if (serverNowMs > 0) 'server_now_ms': serverNowMs,
        if (localAnchorStart) 'local_anchor_start': true,
        if (hasAuthoritativeStart) 'has_authoritative_start': true,
        'delta': delta,
      };
}

/// 16-33ms frame batcher for high-frequency `BF_TOPIC_TURN_STREAM` text/thinking
/// chunks (`BF-497`), preventing per-chunk Riverpod rebuild churn while guaranteeing
/// zero lost chunks, strict ordering, and synchronous terminal flush.
///
/// Leading-edge behavior:
/// - If `nowMs - lastFlushMs >= minIntervalMs` (16ms), flushes immediately (0ms
///   first-token latency and deterministic single-event unit tests).
/// - Rapid bursts within `< 16ms` coalesce in a plain Dart [Map] and flush once
///   on the next frame (`SchedulerBinding.scheduleFrameCallback` when Flutter
///   binding is active, falling back to a 16ms [Timer] in pure Dart tests).
/// - Zero background timers remain allocated once the pending queue drains.
class ChatStreamFrameBatcher {
  ChatStreamFrameBatcher({
    required this.onFlushBatch,
    this.minIntervalMs = 16,
  });

  final void Function(Map<String, Object?> payload, int nowMs) onFlushBatch;
  final int minIntervalMs;

  final Map<int, PendingStreamDeltaBatch> _pendingByConv =
      <int, PendingStreamDeltaBatch>{};
  final Map<int, int> _lastFlushMsByConv = <int, int>{};

  bool _frameScheduled = false;
  Timer? _fallbackTimer;
  bool _disposed = false;

  bool get hasPending => _pendingByConv.isNotEmpty;

  /// Enqueues a pure text (`delta`/`text`) or `thinking` push.
  /// Returns `true` if handled (either flushed immediately or buffered).
  bool enqueueOrFlush({
    required int convId,
    required String kind,
    required Map<String, Object?> payload,
    required int nowMs,
  }) {
    if (_disposed) {
      return false;
    }
    final String normKind =
        (kind == 'text' || kind == 'delta') ? 'delta' : kind;
    if (normKind != 'delta' && normKind != 'thinking') {
      return false;
    }

    final int turnId = (payload['turn_id'] as num?)?.toInt() ?? 0;
    final String turnUid =
        (payload['turn_uid'] ?? payload['turnUid'] ?? '').toString().trim();
    final int botId = (payload['bot_id'] as num?)?.toInt() ?? 0;
    final int blockSeq = (payload['block_seq'] as num?)?.toInt() ?? 0;
    final int turnStartedMs = (payload['turn_started_ms'] as num?)?.toInt() ?? 0;
    final int startedAtMs = (payload['started_at_ms'] as num?)?.toInt() ?? 0;
    final int serverNowMs = (payload['server_now_ms'] as num?)?.toInt() ??
        (payload['serverNowMs'] as num?)?.toInt() ??
        0;
    final bool localAnchorStart = payload['local_anchor_start'] == true;
    final bool hasAuthoritativeStart =
        payload['has_authoritative_start'] == true;
    final String chunk = normKind == 'thinking'
        ? (payload['delta'] ??
                payload['text'] ??
                payload['thinking'] ??
                payload['thinking_text'] ??
                '')
            .toString()
        : (payload['delta'] ?? payload['text'] ?? '').toString();

    final PendingStreamDeltaBatch? existing = _pendingByConv[convId];
    if (existing != null) {
      final bool sameTurnForBatch =
          (existing.turnUid.isNotEmpty && turnUid.isNotEmpty)
              ? existing.turnUid == turnUid
              : (existing.turnUid == turnUid && existing.turnId == turnId);
      final bool compatible = existing.kind == normKind &&
          sameTurnForBatch &&
          existing.blockSeq == blockSeq;
      if (compatible) {
        existing.delta = '${existing.delta}$chunk';
        existing.lastNowMs = nowMs;
        if (turnStartedMs > 0) existing.turnStartedMs = turnStartedMs;
        if (startedAtMs > 0) existing.startedAtMs = startedAtMs;
        if (serverNowMs > 0) existing.serverNowMs = serverNowMs;
        if (localAnchorStart) existing.localAnchorStart = true;
        if (hasAuthoritativeStart) existing.hasAuthoritativeStart = true;
        return true;
      }
      // Kind, turn, or block_seq changed: flush pending synchronously first.
      flushConv(convId);
    }

    final int lastFlush = _lastFlushMsByConv[convId] ?? -1;
    final bool canFlushImmediately =
        lastFlush < 0 || (nowMs - lastFlush) >= minIntervalMs || nowMs < lastFlush;
    if (canFlushImmediately) {
      _lastFlushMsByConv[convId] = nowMs;
      onFlushBatch(payload, nowMs);
      return true;
    }

    _pendingByConv[convId] = PendingStreamDeltaBatch(
      convId: convId,
      turnId: turnId,
      turnUid: turnUid,
      botId: botId,
      kind: normKind,
      blockSeq: blockSeq,
      turnStartedMs: turnStartedMs,
      startedAtMs: startedAtMs,
      serverNowMs: serverNowMs,
      localAnchorStart: localAnchorStart,
      hasAuthoritativeStart: hasAuthoritativeStart,
      lastNowMs: nowMs,
      delta: chunk,
    );
    _scheduleFlush();
    return true;
  }

  /// Synchronously flushes any buffered delta for [convId] in causal order.
  void flushConv(int convId) {
    final PendingStreamDeltaBatch? batch = _pendingByConv.remove(convId);
    if (batch == null) {
      return;
    }
    _lastFlushMsByConv[convId] = batch.lastNowMs;
    onFlushBatch(batch.toPayload(), batch.lastNowMs);
  }

  /// Synchronously flushes all buffered conversations and cancels pending timers.
  void flushAll() {
    _fallbackTimer?.cancel();
    _fallbackTimer = null;
    _frameScheduled = false;
    if (_pendingByConv.isEmpty) {
      return;
    }
    final List<PendingStreamDeltaBatch> items =
        _pendingByConv.values.toList(growable: false);
    _pendingByConv.clear();
    for (final PendingStreamDeltaBatch batch in items) {
      _lastFlushMsByConv[batch.convId] = batch.lastNowMs;
      onFlushBatch(batch.toPayload(), batch.lastNowMs);
    }
  }

  void _scheduleFlush() {
    if (_disposed || _frameScheduled || _fallbackTimer != null) {
      return;
    }
    bool usedScheduler = false;
    try {
      final SchedulerBinding binding = SchedulerBinding.instance;
      if (binding.lifecycleState != AppLifecycleState.paused &&
          binding.lifecycleState != AppLifecycleState.hidden) {
        _frameScheduled = true;
        binding.scheduleFrameCallback((_) {
          _frameScheduled = false;
          if (!_disposed) {
            flushAll();
          }
        });
        binding.scheduleFrame();
        usedScheduler = true;
      }
    } on Object {
      usedScheduler = false;
    }
    if (!usedScheduler) {
      _fallbackTimer = Timer(Duration(milliseconds: minIntervalMs), () {
        _fallbackTimer = null;
        if (!_disposed) {
          flushAll();
        }
      });
    }
  }

  void dispose() {
    _disposed = true;
    _fallbackTimer?.cancel();
    _fallbackTimer = null;
    _frameScheduled = false;
    _pendingByConv.clear();
  }
}
