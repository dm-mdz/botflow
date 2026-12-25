import '../diag/client_diag_ring.dart';

/// Minimum valid Unix epoch timestamp in milliseconds (`1e12`, ~2001-09-09).
const int kMinValidEpochMs = 1000000000000;

/// Threshold above which a clock anchor or host offset hard-aligns immediately (`BF-673`).
const int kClockHardAlignThresholdMs = 2000;

/// Strict turn identity equality (`BF-674` S8 / `R1220-095214` P1-2):
/// When both sides carry a non-empty `turnUid`, compares ONLY `turnUid` (safe for
/// follower streams where `turn_id == 0`). Falls back to `turnId > 0 && aId == bId`
/// only when either side lacks `turnUid`.
bool isSameTurnIdentity(int aId, String aUid, int bId, String bUid) {
  final String normA = aUid.trim();
  final String normB = bUid.trim();
  if (normA.isNotEmpty && normB.isNotEmpty) {
    return normA == normB;
  }
  return aId > 0 && bId > 0 && aId == bId;
}

/// Returns true when a `TOPIC_BOT` payload carries neither `state`/`status` nor
/// `state_name`/`stateName` (e.g. `Linux-Host` `{state:null, conv_id:0}` noise frames).
bool isNoisePresencePayload(Map<String, Object?> payload) {
  bool present(Object? v) => v != null && v.toString().trim().isNotEmpty;
  return !present(payload['state']) &&
      !present(payload['status']) &&
      !present(payload['state_name']) &&
      !present(payload['stateName']);
}

/// Dual-domain cross-device clock calibration (`BF-673` / `R1220-095214` P0-1):
/// - **Host Domain**: `observeHostServerClock` accepts ONLY directly-connected host
///   `server_now_ms` samples (`chat.snapshot`, `5929` top-level, `TOPIC_BOT`).
/// - **Per-Stream Co-Origin Domain**: `resolveStreamLocalAnchorStartMs` converts
///   per-stream `(turn_started_ms, server_now_ms)` directly into a client local
///   wall-clock anchor WITHOUT mutating global `hostClockOffsetMs`.
class ServerClock {
  ServerClock({DateTime Function()? clock}) : _clock = clock ?? DateTime.now;

  static final ServerClock instance = ServerClock();

  final DateTime Function() _clock;
  int _hostClockOffsetMs = 0;
  bool _calibrated = false;

  bool get isCalibrated => _calibrated;
  int get hostClockOffsetMs => _hostClockOffsetMs;

  /// Clears connected-host clock offset on host switch, reconnect, or logout.
  void reset() {
    _hostClockOffsetMs = 0;
    _calibrated = false;
  }

  /// Feeds a directly-connected host `server_now_ms` sample into the global Host Domain.
  /// Never call this with per-stream remote execution-host `server_now_ms`!
  void observeHostServerClock(
    Object? rawServerNowMs, {
    int? localNowMs,
    ClientDiagRing? diagRing,
  }) {
    final int serverNowMs = _readInt(rawServerNowMs);
    if (serverNowMs < kMinValidEpochMs) {
      return;
    }
    final int nowMs = localNowMs ?? _clock().millisecondsSinceEpoch;
    final int sampleOffset = serverNowMs - nowMs;
    if (!_calibrated) {
      _hostClockOffsetMs = sampleOffset;
      _calibrated = true;
      diagRecordClockSync(
        offsetMs: _hostClockOffsetMs,
        deltaMs: sampleOffset.abs(),
        ring: diagRing,
      );
      return;
    }
    final int delta = (sampleOffset - _hostClockOffsetMs).abs();
    if (delta >= kClockHardAlignThresholdMs) {
      _hostClockOffsetMs = sampleOffset;
      diagRecordClockSync(
        offsetMs: _hostClockOffsetMs,
        deltaMs: delta,
        ring: diagRing,
      );
    } else {
      _hostClockOffsetMs =
          (_hostClockOffsetMs * 0.75 + sampleOffset * 0.25).round();
    }
  }

  /// Converts a stream's start timestamp into a client local wall-clock anchor (`P0-1`).
  /// Strictly read-only with respect to global `hostClockOffsetMs`.
  ({int anchorStartMs, bool authoritative}) resolveStreamLocalAnchorStartMs({
    int turnStartedMs = 0,
    int itemServerNowMs = 0,
    int elapsedMs = 0,
    int existingAnchorMs = 0,
    bool existingAuthoritative = false,
    bool sameTurn = false,
    int? localNowMs,
  }) {
    final int nowMs = localNowMs ?? _clock().millisecondsSinceEpoch;
    int rawAnchor;
    bool isAuth;

    if (turnStartedMs > 0 && itemServerNowMs >= kMinValidEpochMs) {
      // 1) Co-origin per-stream conversion (immune to cross-host skew, e.g. Linux-Host +66s).
      final int serverElapsed = itemServerNowMs > turnStartedMs
          ? (itemServerNowMs - turnStartedMs)
          : 0;
      rawAnchor = nowMs - serverElapsed;
      isAuth = true;
    } else if (turnStartedMs > 0 && _calibrated) {
      // 2) Connected-host calibrated fallback when item lacks per-stream server_now_ms.
      rawAnchor = turnStartedMs - _hostClockOffsetMs;
      isAuth = true;
    } else if (elapsedMs > 0) {
      // 3) Legacy-core fallback when server_now_ms is unavailable.
      rawAnchor = nowMs - elapsedMs;
      isAuth = true;
    } else {
      // 4) Non-authoritative fallback.
      rawAnchor = (sameTurn && existingAnchorMs > 0)
          ? existingAnchorMs
          : (turnStartedMs > 0 ? turnStartedMs : nowMs);
      isAuth = sameTurn && existingAuthoritative;
    }

    if (isAuth) {
      final bool shouldHardAlign = !existingAuthoritative ||
          !sameTurn ||
          existingAnchorMs <= 0 ||
          (rawAnchor - existingAnchorMs).abs() >= kClockHardAlignThresholdMs;
      if (shouldHardAlign) {
        return (anchorStartMs: rawAnchor, authoritative: true);
      }
      final int smoothed =
          (existingAnchorMs * 0.75 + rawAnchor * 0.25).round();
      return (anchorStartMs: smoothed, authoritative: true);
    }
    return (
      anchorStartMs: rawAnchor,
      authoritative: sameTurn && existingAuthoritative,
    );
  }

  /// Convenience wrapper decoding `turn_started_ms`/`started_at_ms`/`server_now_ms`/
  /// `elapsed_ms`/`local_anchor_start` directly from a wire or synthetic stream payload.
  ({int anchorStartMs, bool authoritative}) resolvePayloadLocalAnchorStartMs(
    Map<String, Object?> payload, {
    int existingAnchorMs = 0,
    bool existingAuthoritative = false,
    bool sameTurn = false,
    int? localNowMs,
  }) {
    final int rawStarted = _readInt(payload['turn_started_ms']) > 0
        ? _readInt(payload['turn_started_ms'])
        : _readInt(payload['started_at_ms']);
    if (payload['local_anchor_start'] == true && rawStarted > 0) {
      return (
        anchorStartMs: rawStarted,
        authoritative: payload['has_authoritative_start'] == true,
      );
    }
    return resolveStreamLocalAnchorStartMs(
      turnStartedMs: rawStarted,
      itemServerNowMs: _readInt(payload['server_now_ms'] ?? payload['serverNowMs']),
      elapsedMs: _readInt(payload['elapsed_ms']),
      existingAnchorMs: existingAnchorMs,
      existingAuthoritative: existingAuthoritative,
      sameTurn: sameTurn,
      localNowMs: localNowMs,
    );
  }

  /// Computes client-local elapsed milliseconds with `< 2000ms` backward-jitter
  /// suppression and `>= 2000ms` hard-realignment acceptance.
  int computeMonotonicElapsedMs({
    required int startedAtMs,
    required int nowMs,
    int prevDisplayedMs = 0,
    bool sameTurn = true,
  }) {
    if (startedAtMs <= 0) return 0;
    final int raw = nowMs > startedAtMs ? (nowMs - startedAtMs) : 0;
    if (sameTurn &&
        prevDisplayedMs > 0 &&
        raw < prevDisplayedMs &&
        (prevDisplayedMs - raw) < kClockHardAlignThresholdMs) {
      return prevDisplayedMs;
    }
    return raw;
  }

  static int _readInt(Object? raw) {
    if (raw is int) return raw;
    if (raw is num) return raw.toInt();
    if (raw is String) return int.tryParse(raw.trim()) ?? 0;
    return 0;
  }
}
