import 'dart:async';
import 'dart:math' as math;
import 'dart:typed_data';

import '../../plat/secure_storage_channel.dart';
import '../diag/client_diag_ring.dart';
import 'gen/rpc.gen.dart';
import 'gen/wire.gen.dart';
import 'primary_connector_helpers.dart';
import 'primary_connector_types.dart';
import 'reconnect_timer_controller.dart';

export 'primary_connector_types.dart';

/// Manages primary connection, SPKI pinning, portable registration (`role_tier = 1`),
/// Ed25519-verified failover with anti-replay window and multi-endpoint fallback
/// (zero FD reuse), automatic exponential backoff reconnection
/// (`5s -> 10s -> 20s -> 40s -> 60s +/- 10%`), and 30s unreachable banner.
class PrimaryConnector implements PortableRpcClient {
  PrimaryConnector({
    required PrimaryTransportFactory transportFactory,
    required Ed25519Verifier ed25519Verifier,
    required Uint8List trustedGroupPublicKey,
    this.clientOs = 'ios',
    this.failoverTimeoutSeconds = 90,
    this.failoverMaxClockSkewMs = 300000,
    math.Random? random,
  })  : _transportFactory = transportFactory,
        _ed25519Verifier = ed25519Verifier,
        _trustedGroupPublicKey = Uint8List.fromList(trustedGroupPublicKey),
        _random = random ?? math.Random();

  static const List<int> backoffStepsMs = kPrimaryBackoffStepsMs;
  static const int unreachableBannerThresholdSeconds = 30;
  static const int replayGapCooldownMs = 5000;

  final PrimaryTransportFactory _transportFactory;
  final Ed25519Verifier _ed25519Verifier;
  Uint8List _trustedGroupPublicKey;
  final String clientOs;
  final int failoverTimeoutSeconds;
  final int failoverMaxClockSkewMs;
  final math.Random _random;

  final StreamController<PrimaryConnectorState> _stateController =
      StreamController<PrimaryConnectorState>.broadcast();
  final Map<int, Set<TopicPushHandler>> _topicHandlers =
      <int, Set<TopicPushHandler>>{};
  final Set<SnapshotRecoveredCallback> _snapshotCallbacks =
      <SnapshotRecoveredCallback>{};
  final Map<int, int> _lastSeqByTopic = <int, int>{};

  PrimaryTransport? _transport;
  int _nextConnId = 1;
  int _connectGen = 0;
  bool _lastIsTablet = false;
  bool _hasConnectedBefore = false;
  bool _snapshotInFlight = false;
  bool _trailingSyncSnapshotPending = false;
  Future<Map<String, Object?>?>? _activeSnapshotFuture;
  bool _appBackgrounded = false;
  bool _suspendedForBackground = false;
  PrimaryEndpoint? _lastConnectEndpoint;
  bool _lastConnectIsTablet = false;
  int? _lastConnectEpoch;
  Future<bool>? _bgResumeFuture;
  bool _disposed = false;
  int _lastSeq = 0;
  bool _seqDirty = false;
  DateTime? _disconnectedAt;
  DateTime? _lastReplayGapRecoveredAt;
  final ReconnectTimerController _timers = ReconnectTimerController();

  PrimaryConnectorState _state = const PrimaryConnectorState(
    status: PrimaryConnStatus.disconnected,
    localEpoch: 0,
    currentEndpoint: null,
    activeConnectionId: null,
    reconnectAttempt: 0,
    unreachableSeconds: 0,
    failoverCountdownSeconds: 0,
    showUnreachableBanner: false,
  );

  PrimaryConnectorState get state {
    if (_seqDirty) {
      _state = _state.copyWith(
        lastSeq: _lastSeq,
        lastSeqByTopic: Map<int, int>.unmodifiable(_lastSeqByTopic),
      );
      _seqDirty = false;
    }
    return _state;
  }

  /// Updates the authoritative 32-byte Ed25519 group public key used to verify
  /// signed failover notifications (`handleFailoverNotification`).
  void updateTrustedGroupPublicKey(Uint8List publicKey) {
    if (publicKey.length != 32) {
      return;
    }
    _trustedGroupPublicKey = Uint8List.fromList(publicKey);
  }
  Stream<PrimaryConnectorState> get stateStream => _stateController.stream;
  bool get hasScheduledReconnect => _timers.hasPendingReconnect;
  bool get hasActiveUnreachableTicker => _timers.isUnreachableTicking;
  bool get isSuspendedForBackground => _suspendedForBackground;
  bool get isForegroundResumeInFlight => _bgResumeFuture != null;
  bool get isConnected =>
      _transport != null && !_transport!.isClosed && _state.status == PrimaryConnStatus.connected;

  /// Awaits any in-flight foreground resume, or reports whether an open transport is active.
  Future<bool> waitForForegroundResume() async =>
      _bgResumeFuture != null ? await _bgResumeFuture! : (_transport != null && !_transport!.isClosed);

  /// Subscribes [handler] to pushed envelopes for [topic]; returns unsubscribe callback.
  void Function() onTopic(int topic, TopicPushHandler handler) {
    final Set<TopicPushHandler> set =
        _topicHandlers.putIfAbsent(topic, () => <TopicPushHandler>{});
    set.add(handler);
    return () => set.remove(handler);
  }

  /// Registers a listener invoked after reconnect/replay-gap `chat.snapshot` self-healing.
  void Function() onSnapshotRecovered(SnapshotRecoveredCallback callback) {
    _snapshotCallbacks.add(callback);
    return () => _snapshotCallbacks.remove(callback);
  }

  /// Clears global `lastSeq` and all per-topic sequence watermarks so pushes after a
  /// core restart (where server seq resets to 1) are never silently dropped.
  void resetSeqs() {
    _lastSeqByTopic.clear();
    _lastSeq = 0;
    _seqDirty = false;
    _lastReplayGapRecoveredAt = null;
    _emit(_state.copyWith(lastSeq: 0, lastSeqByTopic: const <int, int>{}));
  }

  /// Routes an inbound push frame with monotonic per-topic `seq` dedup (`seq <= prev`
  /// dropped). Because C11 `u64WsPushSeq` is global across topics and connections,
  /// non-contiguous per-topic seq jumps are normal and NEVER trigger `replay_gap`;
  /// snapshot recovery fires ONLY on explicit server gap events with >=5s cooldown (`BF-648`).
  Future<bool> dispatchPushEnvelope({
    required int topic,
    required int seq,
    required Map<String, Object?> payload,
    DateTime? now,
  }) async {
    final int prev = _lastSeqByTopic[topic] ?? 0;
    if (seq > 0 && prev > 0 && seq <= prev) {
      return false;
    }
    if (seq > 0) {
      _lastSeqByTopic[topic] = seq;
      _lastSeq = seq;
      _seqDirty = true;
    }
    final Set<TopicPushHandler>? handlers = _topicHandlers[topic];
    if (handlers != null && handlers.isNotEmpty) {
      for (final TopicPushHandler fn in List<TopicPushHandler>.of(handlers)) {
        fn(payload);
      }
    }
    if (isExplicitReplayGapPayload(payload)) {
      clientDiagRing.record(DiagMod.cliPush, 4, 'REPLAY_GAP', fields: <String, Object?>{'topic': topic, 'seq': seq});
      await recoverFromSnapshot(reason: 'replay_gap', now: now);
    }
    return true;
  }

  /// Calls `chat.snapshot(5914)` to reconcile authoritative workspace/chat state after
  /// reconnect, `'sync'`, or explicit `replay_gap` (throttled with >=5s cooldown).
  /// Coalesces concurrent `'sync'` requests behind a bounded trailing wave and carries
  /// over any late dirty `'sync'` arriving during the trailing rerun (`BF-731` / `DAO-127`).
  Future<Map<String, Object?>?> recoverFromSnapshot({
    String reason = 'reconnect',
    DateTime? now,
  }) async {
    if (_disposed) {
      return null;
    }
    if (_snapshotInFlight) {
      if (reason == 'sync' && !_appBackgrounded) {
        _trailingSyncSnapshotPending = true;
      }
      return _activeSnapshotFuture;
    }
    final PrimaryTransport? active = _transport;
    if (active == null || active.isClosed) {
      return null;
    }
    if (reason == 'replay_gap') {
      final DateTime checkNow = now ?? DateTime.now();
      final DateTime? lastGap = _lastReplayGapRecoveredAt;
      if (lastGap != null &&
          checkNow.difference(lastGap).inMilliseconds < replayGapCooldownMs) {
        return null;
      }
      _lastReplayGapRecoveredAt = checkNow;
    }
    _snapshotInFlight = true;
    final Future<Map<String, Object?>?> run =
        _runRecoverSnapshotLoop(initialReason: reason);
    _activeSnapshotFuture = run;
    return run;
  }

  Future<Map<String, Object?>?> _runRecoverSnapshotLoop({
    required String initialReason,
  }) async {
    Map<String, Object?>? lastSnap;
    String currentReason = initialReason;
    int reruns = 0;
    try {
      while (true) {
        if (_disposed || _appBackgrounded) {
          break;
        }
        final PrimaryTransport? active = _transport;
        if (active == null || active.isClosed) {
          break;
        }
        final Stopwatch sw = Stopwatch()..start();
        try {
          final Map<String, Object?> snap = await call(
            'chat.snapshot',
            <String, Object?>{'reason': currentReason},
            linkId: BfRpcIds.chatSnapshot,
          );
          if (_disposed || _appBackgrounded) {
            break;
          }
          lastSnap = snap;
          for (final SnapshotRecoveredCallback cb
              in List<SnapshotRecoveredCallback>.of(_snapshotCallbacks)) {
            cb(snap, currentReason);
          }
        } on Object {
          clientDiagRing.record(
            DiagMod.cliPush,
            3,
            'SNAPSHOT_RECOVER',
            fields: <String, Object?>{
              'reason': currentReason,
              'ms': sw.elapsedMilliseconds,
              'hit': 0,
              'rc': -1,
            },
          );
        }
        if (_trailingSyncSnapshotPending &&
            reruns < 1 &&
            !_disposed &&
            !_appBackgrounded) {
          _trailingSyncSnapshotPending = false;
          reruns += 1;
          currentReason = 'sync';
          continue;
        }
        break;
      }
      return lastSnap;
    } finally {
      final bool carryPending = _trailingSyncSnapshotPending &&
          !_disposed &&
          !_appBackgrounded &&
          _transport != null &&
          !_transport!.isClosed;
      _snapshotInFlight = false;
      _activeSnapshotFuture = null;
      _trailingSyncSnapshotPending = false;
      if (carryPending) {
        unawaited(
          Future<void>.microtask(() => recoverFromSnapshot(reason: 'sync')),
        );
      }
    }
  }

  /// Suspends active Push WS silently while backgrounded (`BF-689` 1A Android+iOS policy),
  /// and performs single-flight reconnect on foreground return.
  void setAppBackgrounded(bool backgrounded, {DateTime? now}) {
    if (_disposed || _appBackgrounded == backgrounded) return;
    _appBackgrounded = backgrounded;
    if (backgrounded) {
      _trailingSyncSnapshotPending = false;
      _timers.pauseForBackground();
      _connectGen += 1;
      _bgResumeFuture = null;
      final PrimaryTransport? active = _transport;
      if (_state.status == PrimaryConnStatus.connected && active != null && !active.isClosed) {
        _suspendedForBackground = true;
        _transport = null;
        unawaited(_safeCloseTransport(active));
        clientDiagRing.record(
          DiagMod.cliWs, 6, 'WS_BG_SUSPEND',
          fields: <String, Object?>{'reason': 'bg_suspend', 'mode': _lastConnectIsTablet ? 'tablet' : 'phone'},
          coalesceKey: 'ws_bg_suspend', windowMs: 10000,
        );
      } else if (_state.status == PrimaryConnStatus.connecting &&
          _lastConnectEndpoint != null && _disconnectedAt == null) {
        _suspendedForBackground = true;
      }
      return;
    }
    final bool wasSuspended = _suspendedForBackground;
    _suspendedForBackground = false;
    if (wasSuspended && _lastConnectEndpoint != null) {
      final int resumeGen = _connectGen;
      late final Future<bool> pending;
      pending = _resumeFromBackgroundSuspend(
        _lastConnectEndpoint!, isTablet: _lastConnectIsTablet, epoch: _lastConnectEpoch, resumeGen: resumeGen,
      ).whenComplete(() {
        if (identical(_bgResumeFuture, pending)) _bgResumeFuture = null;
      });
      _bgResumeFuture = pending;
      return;
    }
    if (_state.status == PrimaryConnStatus.reconnecting && _disconnectedAt != null) {
      updateUnreachableElapsed(now: now);
      _startUnreachableTickerIfForeground();
      _scheduleReconnectProbe(_state.reconnectAttempt > 0 ? _state.reconnectAttempt - 1 : 0);
    }
  }

  Future<bool> _resumeFromBackgroundSuspend(
    PrimaryEndpoint endpoint, {
    required bool isTablet,
    int? epoch,
    required int resumeGen,
  }) async {
    bool ok = false;
    try {
      ok = await connect(endpoint, isTablet: isTablet, epoch: epoch);
    } on Object {
      ok = false;
    }
    if (!ok && !_disposed && !_appBackgrounded && _connectGen == resumeGen + 1) {
      markDisconnected();
    }
    return ok;
  }

  /// Resolves canonical RPC linkId from method name; throws [ArgumentError] on unknown method.
  static int resolveLinkId(String method) => resolvePrimaryRpcLinkId(method);

  /// Builds the portable handshake registration payload.
  /// Strictly enforces `role_tier = 1` (`RoleTier.portableCtrl`) and `phone | tablet`.
  Map<String, Object?> buildRegisterPayload({required bool isTablet}) =>
      buildPortableRegisterPayload(isTablet: isTablet, clientOs: clientOs);

  /// Verifies SPKI SHA-256 fingerprint pinning in constant-time-style loop.
  static bool verifySpkiFingerprint(String expected, String actual) =>
      verifyPrimarySpkiFingerprint(expected, actual);

  /// Computes reconnect probe backoff: `5s -> 10s -> 20s -> 40s -> 60s` with `+/-10%` jitter.
  int nextReconnectDelayMs(int attemptIndex, {double? jitterFactor}) =>
      computePrimaryReconnectDelayMs(attemptIndex, random: _random, jitterFactor: jitterFactor);

  /// Derives a temporary pairing digest from user-entered account + passphrase,
  /// immediately zeroing temporary secret bytes before returning.
  static String derivePairingGroupKeyHex({
    required String accountName,
    required Uint8List passphraseBytes,
  }) => derivePrimaryPairingGroupKeyHex(accountName: accountName, passphraseBytes: passphraseBytes);

  /// Connects to [endpoint], verifies pinned SPKI fingerprint, and sends portable registration.
  Future<bool> connect(
    PrimaryEndpoint endpoint, {
    required bool isTablet,
    int? epoch,
  }) async {
    if (_disposed) return false;
    _lastConnectEndpoint = endpoint;
    _lastConnectIsTablet = isTablet;
    _lastConnectEpoch = epoch;
    _suspendedForBackground = false;
    final int gen = ++_connectGen;
    _lastIsTablet = isTablet;
    _timers.cancelReconnect();
    _emit(_state.copyWith(
      status: PrimaryConnStatus.connecting,
      currentEndpoint: endpoint,
      clearConnectionId: true,
    ));

    final PrimaryTransport? previous = _transport;
    _transport = null;
    if (previous != null && !previous.isClosed) {
      await _safeCloseTransport(previous);
    }
    if (_disposed || gen != _connectGen) return false;

    final int connId = _nextConnId++;
    final PrimaryTransport fresh;
    try {
      fresh = await _transportFactory(endpoint, connId);
    } on Object {
      clientDiagRing.record(DiagMod.cliWs, 3, 'WS_CONNECT_FAIL', fields: <String, Object?>{'err_name': 'CONNECT_ERR', 'attempt': _state.reconnectAttempt}, coalesceKey: 'CONNECT_ERR', windowMs: 10000);
      rethrow;
    }
    if (_disposed || gen != _connectGen) {
      await _safeCloseTransport(fresh);
      return false;
    }
    if (!verifySpkiFingerprint(endpoint.spkiFingerprint, fresh.peerSpkiFingerprint)) {
      clientDiagRing.record(DiagMod.cliWs, 3, 'WS_CONNECT_FAIL', fields: <String, Object?>{'err_name': 'SPKI_MISMATCH', 'attempt': _state.reconnectAttempt}, coalesceKey: 'SPKI_MISMATCH', windowMs: 10000);
      await _safeCloseTransport(fresh);
      if (!_disposed && gen == _connectGen) {
        _emit(_state.copyWith(
          status: PrimaryConnStatus.disconnected,
          clearConnectionId: true,
          lastSecurityAlert: 'SPKI 指纹钉扎校验失败，已拒绝连接',
        ));
      }
      return false;
    }

    try {
      await fresh.sendRegister(buildRegisterPayload(isTablet: isTablet));
    } on Object {
      clientDiagRing.record(DiagMod.cliWs, 3, 'WS_CONNECT_FAIL', fields: <String, Object?>{'err_name': 'REGISTER_ERR', 'attempt': _state.reconnectAttempt}, coalesceKey: 'REGISTER_ERR', windowMs: 10000);
      await _safeCloseTransport(fresh);
      rethrow;
    }
    if (_disposed || gen != _connectGen) {
      await _safeCloseTransport(fresh);
      return false;
    }

    final PrimaryTransport? superseded = _transport;
    if (superseded != null && !identical(superseded, fresh) && !superseded.isClosed) {
      await _safeCloseTransport(superseded);
      if (_disposed || gen != _connectGen) {
        await _safeCloseTransport(fresh);
        return false;
      }
    }

    final bool isReconnect = _hasConnectedBefore;
    _hasConnectedBefore = true;
    _transport = fresh;
    _disconnectedAt = null;
    _timers.stopUnreachableTicker();
    // Core restarts reset push seq to 1; always clear seq watermarks on every new transport open.
    _lastSeqByTopic.clear();
    _lastSeq = 0;
    _seqDirty = false;
    _lastReplayGapRecoveredAt = null;

    final int openAttempt = _state.reconnectAttempt;
    _emit(
      _state.copyWith(
        status: PrimaryConnStatus.connected,
        localEpoch: epoch ?? _state.localEpoch,
        currentEndpoint: endpoint,
        activeConnectionId: fresh.connectionId,
        reconnectAttempt: 0,
        unreachableSeconds: 0,
        failoverCountdownSeconds: 0,
        showUnreachableBanner: false,
        clearSecurityAlert: true,
        lastSeq: 0,
        lastSeqByTopic: const <int, int>{},
      ),
    );
    if (isReconnect) {
      clientDiagRing.record(DiagMod.cliWs, 6, 'WS_OPEN', fields: <String, Object?>{'attempt': openAttempt, 'mode': isTablet ? 'tablet' : 'phone', 'is_reconnect': 1});
    }
    if (isReconnect && !_disposed && gen == _connectGen) {
      await recoverFromSnapshot(reason: 'reconnect');
    }
    return true;
  }

  /// Handles cluster primary failover broadcast:
  /// 1. Drops stale notices (`new_epoch <= local_epoch`).
  /// 2. Enforces anti-replay timestamp window (`|now - tsMs| <= 300s`).
  /// 3. Verifies Ed25519 signature against trusted group public key.
  /// 4. Iterates through [FailoverNotice.endpoints] in order until one succeeds (zero FD reuse).
  Future<FailoverResult> handleFailoverNotice(
    FailoverNotice notice, {
    required bool isTablet,
    int? nowMs,
  }) async {
    final ({FailoverResult? rejected, String? securityAlert}) guard =
        validateFailoverNoticeGuard(
      notice: notice,
      localEpoch: _state.localEpoch,
      nowMs: nowMs ?? DateTime.now().millisecondsSinceEpoch,
      maxClockSkewMs: failoverMaxClockSkewMs,
      trustedGroupPublicKey: _trustedGroupPublicKey,
      ed25519Verifier: _ed25519Verifier,
    );
    if (guard.securityAlert != null) {
      _emit(_state.copyWith(lastSecurityAlert: guard.securityAlert));
    }
    if (guard.rejected != null) {
      return guard.rejected!;
    }

    final Stopwatch foSw = Stopwatch()..start();
    bool sawSpkiMismatch = false;
    for (final PrimaryEndpoint candidate in notice.endpoints) {
      try {
        final bool ok = await connect(
          candidate,
          isTablet: isTablet,
          epoch: notice.newEpoch,
        );
        if (ok) {
          clientDiagRing.record(DiagMod.cliWs, 4, 'PRIMARY_FAILOVER', fields: <String, Object?>{'hit': 1, 'ms': foSw.elapsedMilliseconds});
          return FailoverResult.applied;
        }
        sawSpkiMismatch = true;
      } on Object {
        // Try next endpoint candidate in failover list.
      }
    }
    final String foErr = sawSpkiMismatch ? 'SPKI_MISMATCH' : 'ALL_FAILED';
    clientDiagRing.record(DiagMod.cliWs, 4, 'PRIMARY_FAILOVER', fields: <String, Object?>{'hit': 0, 'ms': foSw.elapsedMilliseconds, 'err_name': foErr});
    return sawSpkiMismatch
        ? FailoverResult.rejectedSpkiMismatch
        : FailoverResult.failedAllEndpoints;
  }

  /// Arms automatic background-safe exponential reconnect for an already-enrolled
  /// session whose initial cold-start connect hit a transient network outage (`BF-373`),
  /// ensuring `recoverFromSnapshot` runs automatically as soon as connectivity returns.
  void armOfflineReconnect(
    PrimaryEndpoint endpoint, {
    required bool isTablet,
  }) {
    if (_disposed) {
      return;
    }
    _lastIsTablet = isTablet;
    _hasConnectedBefore = true;
    _emit(_state.copyWith(currentEndpoint: endpoint));
    markDisconnected();
  }

  /// Marks connection lost, starts tracking unreachable duration (30s yellow banner),
  /// and schedules automatic exponential-backoff reconnect probe.
  void markDisconnected({
    DateTime? now,
    double? jitterFactor,
    Object? expectedConnId,
  }) {
    if (_disposed || _suspendedForBackground) {
      return;
    }
    if (expectedConnId != null) {
      final int? activeId = _state.activeConnectionId;
      if (activeId == null ||
          activeId.toString() != expectedConnId.toString()) {
        return;
      }
    }
    final DateTime ts = now ?? DateTime.now();
    _disconnectedAt ??= ts;
    final int attemptIndex = _state.reconnectAttempt;
    _emit(
      _state.copyWith(
        status: PrimaryConnStatus.reconnecting,
        clearConnectionId: true,
        reconnectAttempt: attemptIndex + 1,
      ),
    );
    updateUnreachableElapsed(now: ts);
    if (!_appBackgrounded) {
      _startUnreachableTickerIfForeground();
      _scheduleReconnectProbe(attemptIndex, jitterFactor: jitterFactor);
    }
  }

  void _startUnreachableTickerIfForeground() {
    if (_disposed || _appBackgrounded) {
      return;
    }
    _timers.startUnreachableTicker(updateUnreachableElapsed);
  }

  void _scheduleReconnectProbe(int attemptIndex, {double? jitterFactor}) {
    _timers.cancelReconnect();
    final PrimaryEndpoint? target = _state.currentEndpoint;
    if (_disposed || _appBackgrounded || _suspendedForBackground || target == null) {
      return;
    }
    final int delayMs =
        nextReconnectDelayMs(attemptIndex, jitterFactor: jitterFactor);
    clientDiagRing.record(
      DiagMod.cliWs, 4, 'WS_DISCONNECT',
      fields: <String, Object?>{'attempt': attemptIndex + 1, 'delay_ms': delayMs},
      coalesceKey: 'ws_disconnect', windowMs: 60000,
    );
    _timers.scheduleReconnect(Duration(milliseconds: delayMs), () async {
      if (_disposed || _state.status == PrimaryConnStatus.connected) {
        return;
      }
      final int probeGen = _connectGen;
      try {
        final bool ok = await connect(target, isTablet: _lastIsTablet);
        if (!ok && !_disposed && _connectGen == probeGen + 1) {
          markDisconnected();
        }
      } on Object {
        if (!_disposed && _connectGen == probeGen + 1) {
          markDisconnected();
        }
      }
    });
  }

  /// Recomputes unreachable elapsed seconds and 30s banner visibility.
  void updateUnreachableElapsed({DateTime? now}) {
    final DateTime? since = _disconnectedAt;
    if (since == null) return;
    final metrics = computePrimaryUnreachableMetrics(
      since: since,
      now: now ?? DateTime.now(),
      bannerThresholdSeconds: unreachableBannerThresholdSeconds,
      failoverTimeoutSeconds: failoverTimeoutSeconds,
    );
    _emit(_state.copyWith(
      unreachableSeconds: metrics.unreachableSeconds,
      failoverCountdownSeconds: metrics.failoverCountdownSeconds,
      showUnreachableBanner: metrics.showUnreachableBanner,
    ));
  }

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    final int resolvedLinkId = linkId ?? resolveLinkId(method);
    final PrimaryTransport? active = _transport;
    if (active == null || active.isClosed) {
      throw StateError('Primary connector is not connected');
    }
    final int flags = bfSensitiveLinkIds.contains(resolvedLinkId)
        ? DmFrameFlags.dmFrameFSensitive
        : 0;
    return active.sendRpc(
      linkId: resolvedLinkId,
      method: method,
      params: params,
      frameFlags: flags,
    );
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async {
    final PrimaryTransport? active = _transport;
    if (active == null || active.isClosed) {
      throw StateError('Primary connector is not connected');
    }
    return active.sendRpc(
      linkId: linkId,
      method: method,
      params: params,
      frameFlags: DmFrameFlags.dmFrameFSensitive,
    );
  }

  Future<void> dispose() async {
    _disposed = true;
    _trailingSyncSnapshotPending = false;
    _activeSnapshotFuture = null;
    _suspendedForBackground = false;
    _bgResumeFuture = null;
    _connectGen += 1;
    _timers.dispose();
    _topicHandlers.clear();
    _snapshotCallbacks.clear();
    _lastSeqByTopic.clear();
    final PrimaryTransport? active = _transport;
    _transport = null;
    if (active != null && !active.isClosed) {
      await _safeCloseTransport(active);
    }
    zeroizeBytes(_trustedGroupPublicKey);
    await _stateController.close();
  }

  Future<void> _safeCloseTransport(PrimaryTransport transport) async {
    if (transport.isClosed) {
      return;
    }
    try {
      await transport.closeGracefully();
    } on Object {
      // Best-effort cleanup of abandoned or failed transport.
    }
  }

  void _emit(PrimaryConnectorState next) {
    final PrimaryConnectorState resolved = _seqDirty
        ? next.copyWith(
            lastSeq: _lastSeq,
            lastSeqByTopic: Map<int, int>.unmodifiable(_lastSeqByTopic),
          )
        : next;
    _seqDirty = false;
    _state = resolved;
    if (!_stateController.isClosed) {
      _stateController.add(resolved);
    }
  }
}
