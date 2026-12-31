import 'dart:collection';

/// Client diagnostic module codes (`BF-658`, disjoint from C11 backend modules).
enum DiagMod {
  cliWs('CLI_WS'),
  cliIpc('CLI_IPC'),
  cliPush('CLI_PUSH'),
  cliStrm('CLI_STRM'),
  cliJank('CLI_JANK'),
  cliAsr('CLI_ASR');

  const DiagMod(this.code);
  final String code;
}

/// Exact 38-key allowlist (`BF-658` Rev 2 §1.3). All non-listed keys are dropped.
const Set<String> kAllowedDiagKeys = <String>{
  'conv', 'bot', 'proj', 'turn', 'seg', 'seq', 'code', 'rc', 'ms', 'dur_ms',
  'build_ms', 'raster_ms', 'max_ms', 'max_build_ms', 'max_raster_ms',
  'stale_ms', 'bytes', 'count', 'attempt', 'delay_ms', 'rtt_ms', 'suppressed',
  'reason', 'src', 'kind', 'state', 'mode', 'from_dev', 'to_dev', 'exec_dev',
  'failover', 'topic', 'method', 'err_name', 'native', 'is_reconnect',
  'control_only', 'hit',
};

final List<RegExp> _kSensitivePatterns = <RegExp>[
  RegExp(r'(bearer|basic)\s+\S+', caseSensitive: false),
  RegExp(r'(sk|pk|rk|ghp|gho|glpat|xoxb|xoxp)-[A-Za-z0-9_-]{8,}', caseSensitive: false),
  RegExp(r'(token|apikey|api_key|secret|password|passwd|auth)\s*[:=]\s*\S+', caseSensitive: false),
  RegExp(r'[A-Za-z0-9+/]{44,}={0,2}'),
  RegExp(r'https?:\/\/\S*\?\S+', caseSensitive: false),
];

/// Sanitizes a diagnostic scalar value: redacts secrets/Base64/URL queries & caps to 48 chars.
String sanitizeDiagValue(Object value) {
  if (value is num) {
    return value is double && value == value.roundToDouble()
        ? value.toInt().toString()
        : value.toString();
  }
  if (value is bool) {
    return value ? '1' : '0';
  }
  String s = value.toString().replaceAll(RegExp(r'[\r\n\t]'), ' ').trim();
  if (s.isEmpty) return '';
  for (final RegExp pat in _kSensitivePatterns) {
    if (pat.hasMatch(s)) return '[REDACTED]';
  }
  if (s.length > 48) s = s.substring(0, 48);
  return s.replaceAll(RegExp(r'\s+'), '_');
}

/// Non-sensitive client header metadata for `formatTextReport`.
class ClientDiagMeta {
  const ClientDiagMeta({
    this.client = 'ios',
    this.appVer = '3.0.0',
    this.proto = 2,
    this.conn = 'disconnected',
    this.reconnects = 0,
  });

  final String client;
  final String appVer;
  final int proto;
  final String conn;
  final int reconnects;
}

/// Single sanitized diagnostic record formatted in `%%01` style.
class ClientDiagEntry {
  const ClientDiagEntry({
    required this.tsMs,
    required this.mod,
    required this.lvl,
    required this.ev,
    required this.fields,
  });

  final int tsMs;
  final DiagMod mod;
  final int lvl;
  final String ev;
  final Map<String, Object> fields;

  String formatLine() {
    final String iso =
        DateTime.fromMillisecondsSinceEpoch(tsMs, isUtc: true).toIso8601String();
    final StringBuffer buf = StringBuffer()
      ..write(iso)
      ..write(' %%01')
      ..write(mod.code)
      ..write('/')
      ..write(lvl)
      ..write('/')
      ..write(ev)
      ..write('(l):');
    for (final MapEntry<String, Object> e in fields.entries) {
      buf
        ..write(' ')
        ..write(e.key)
        ..write('=')
        ..write(e.value);
    }
    return buf.toString();
  }
}

class _CoalesceBucket {
  _CoalesceBucket({
    required this.mod,
    required this.lvl,
    required this.ev,
    required this.windowStartMs,
    required this.windowMs,
    required this.baseFields,
  });

  final DiagMod mod;
  final int lvl;
  final String ev;
  int windowStartMs;
  final int windowMs;
  final Map<String, Object> baseFields;
  int suppressed = 0;
  int lastTsMs = 0;
  int maxMs = 0;
  int maxBuildMs = 0;
  int maxRasterMs = 0;
}

/// Fixed 200-entry O(1) pure-RAM ring buffer with lazy anti-storm coalescing & zero disk I/O (`BF-658`).
class ClientDiagRing {
  ClientDiagRing();

  static const int capacity = 200;
  static const int maxCoalesceBuckets = 16;
  static const int maxFieldsPerEntry = 8;

  final List<ClientDiagEntry?> _slots =
      List<ClientDiagEntry?>.filled(capacity, null);
  final LinkedHashMap<String, _CoalesceBucket> _buckets =
      LinkedHashMap<String, _CoalesceBucket>();

  int _head = 0;
  int _count = 0;
  int _totalRecorded = 0;
  int _totalEvicted = 0;
  int _totalSuppressed = 0;

  int get length => _count;
  int get totalRecorded => _totalRecorded;
  int get totalEvicted => _totalEvicted;
  int get totalSuppressed => _totalSuppressed;

  /// Records a diagnostic event with allowlist filtering, redaction & optional window coalescing.
  void record(
    DiagMod mod,
    int lvl,
    String ev, {
    Map<String, Object?> fields = const <String, Object?>{},
    String? coalesceKey,
    int windowMs = 0,
    int? nowMs,
  }) {
    final int ts = nowMs ?? DateTime.now().toUtc().millisecondsSinceEpoch;
    final int safeLvl = (lvl == 3 || lvl == 4 || lvl == 6) ? lvl : 6;
    final String safeEv = ev.trim().toUpperCase().replaceAll(RegExp(r'\s+'), '_');
    if (safeEv.isEmpty) return;
    final Map<String, Object> clean = _filterFields(fields);

    if (windowMs > 0) {
      final String bk = '${mod.code}|$safeEv|${coalesceKey ?? ''}';
      final _CoalesceBucket? existing = _buckets[bk];
      if (existing != null) {
        if (ts - existing.windowStartMs < existing.windowMs) {
          existing.suppressed += 1;
          existing.lastTsMs = ts;
          _totalSuppressed += 1;
          _trackMax(existing, clean);
          return;
        }
        _flushBucket(bk, existing);
      }
      if (_buckets.length >= maxCoalesceBuckets) {
        final String oldestKey = _buckets.keys.first;
        final _CoalesceBucket oldest = _buckets[oldestKey]!;
        _flushBucket(oldestKey, oldest);
      }
      final _CoalesceBucket fresh = _CoalesceBucket(
        mod: mod,
        lvl: safeLvl,
        ev: safeEv,
        windowStartMs: ts,
        windowMs: windowMs,
        baseFields: Map<String, Object>.from(clean),
      )..lastTsMs = ts;
      _trackMax(fresh, clean);
      _buckets[bk] = fresh;
    }

    _pushRaw(ClientDiagEntry(tsMs: ts, mod: mod, lvl: safeLvl, ev: safeEv, fields: clean));
  }

  /// Lazily flushes all active coalescing buckets with suppressed counts into the ring.
  void flushPendingCoalesced() {
    if (_buckets.isEmpty) return;
    final List<String> keys = List<String>.of(_buckets.keys);
    for (final String k in keys) {
      final _CoalesceBucket? b = _buckets[k];
      if (b != null && b.suppressed > 0) {
        _flushBucket(k, b);
      }
    }
  }

  /// Returns chronological snapshot of buffered entries (oldest to newest).
  List<ClientDiagEntry> entriesSnapshot({bool flushCoalesced = true}) {
    if (flushCoalesced) flushPendingCoalesced();
    if (_count == 0) return const <ClientDiagEntry>[];
    final List<ClientDiagEntry> out = <ClientDiagEntry>[];
    final int start = (_count == capacity) ? _head : 0;
    for (int i = 0; i < _count; i += 1) {
      final ClientDiagEntry? item = _slots[(start + i) % capacity];
      if (item != null) out.add(item);
    }
    return List<ClientDiagEntry>.unmodifiable(out);
  }

  /// Formats the full 3-line sanitized metadata header + `%%01` event timeline.
  String formatTextReport(ClientDiagMeta meta, {DateTime? nowUtc}) {
    final List<ClientDiagEntry> entries = entriesSnapshot(flushCoalesced: true);
    final String exportedIso = (nowUtc ?? DateTime.now().toUtc()).toIso8601String();
    final StringBuffer buf = StringBuffer()
      ..writeln('# BotFlow Client Diagnostics (BF-658)')
      ..writeln(
        '# client=${sanitizeDiagValue(meta.client)} '
        'app_ver=${sanitizeDiagValue(meta.appVer)} '
        'proto=${meta.proto} '
        'conn=${sanitizeDiagValue(meta.conn)} '
        'reconnects=${meta.reconnects}',
      )
      ..writeln(
        '# exported_utc=$exportedIso '
        'ring=${entries.length}/$capacity '
        'recorded=$_totalRecorded '
        'evicted=$_totalEvicted '
        'suppressed=$_totalSuppressed',
      );
    for (final ClientDiagEntry e in entries) {
      buf.writeln(e.formatLine());
    }
    return buf.toString();
  }

  /// Clears all entries, counters, and coalescing buckets (O(N), zero I/O).
  void reset() {
    for (int i = 0; i < capacity; i += 1) {
      _slots[i] = null;
    }
    _buckets.clear();
    _head = 0;
    _count = 0;
    _totalRecorded = 0;
    _totalEvicted = 0;
    _totalSuppressed = 0;
  }

  void _flushBucket(String key, _CoalesceBucket b) {
    _buckets.remove(key);
    if (b.suppressed <= 0) return;
    final Map<String, Object> summary = <String, Object>{};
    if (b.baseFields.containsKey('src')) summary['src'] = b.baseFields['src']!;
    if (b.baseFields.containsKey('conv')) summary['conv'] = b.baseFields['conv']!;
    if (b.baseFields.containsKey('err_name')) summary['err_name'] = b.baseFields['err_name']!;
    summary['suppressed'] = b.suppressed;
    if (b.maxMs > 0) summary['max_ms'] = b.maxMs;
    if (b.maxBuildMs > 0) summary['max_build_ms'] = b.maxBuildMs;
    if (b.maxRasterMs > 0) summary['max_raster_ms'] = b.maxRasterMs;
    _pushRaw(ClientDiagEntry(
      tsMs: b.lastTsMs,
      mod: b.mod,
      lvl: b.lvl,
      ev: b.ev,
      fields: Map<String, Object>.unmodifiable(summary),
    ));
  }

  void _pushRaw(ClientDiagEntry entry) {
    if (_count == capacity) {
      _totalEvicted += 1;
    } else {
      _count += 1;
    }
    _slots[_head] = entry;
    _head = (_head + 1) % capacity;
    _totalRecorded += 1;
  }

  static void _trackMax(_CoalesceBucket b, Map<String, Object> fields) {
    int readInt(String k) => fields[k] is int ? fields[k]! as int : 0;
    final int ms = readInt('ms');
    final int buildMs = readInt('build_ms');
    final int rasterMs = readInt('raster_ms');
    if (ms > b.maxMs) b.maxMs = ms;
    if (buildMs > b.maxBuildMs) b.maxBuildMs = buildMs;
    if (rasterMs > b.maxRasterMs) b.maxRasterMs = rasterMs;
  }

  static Map<String, Object> _filterFields(Map<String, Object?> raw) {
    if (raw.isEmpty) return const <String, Object>{};
    final Map<String, Object> out = <String, Object>{};
    for (final MapEntry<String, Object?> e in raw.entries) {
      if (out.length >= maxFieldsPerEntry) break;
      if (!kAllowedDiagKeys.contains(e.key) || e.value == null) continue;
      final Object v = e.value!;
      if (v is int) {
        out[e.key] = v;
      } else if (v is num) {
        out[e.key] = v.round();
      } else if (v is bool) {
        out[e.key] = v ? 1 : 0;
      } else {
        final String clean = sanitizeDiagValue(v);
        if (clean.isNotEmpty) out[e.key] = clean;
      }
    }
    return Map<String, Object>.unmodifiable(out);
  }
}

/// Process-wide pure-RAM diagnostic ring buffer (`BF-658`).
final ClientDiagRing clientDiagRing = ClientDiagRing();

/// Thin single-line hook helper for `5929 chat.stream.resume` outcomes.
void diagRecordStreamResume({
  required int convId,
  required int count,
  required int ms,
  int? rc,
  String? errName,
}) {
  if (rc != null || (errName != null && errName.isNotEmpty)) {
    clientDiagRing.record(
      DiagMod.cliStrm,
      3,
      'RESUME_FAIL',
      fields: <String, Object?>{'conv': convId, 'ms': ms, 'rc': rc, 'err_name': errName},
    );
  }
}

/// Thin single-line hook helper for `5723 voice.asr.transcribe` outcomes (0 transcript/audio).
void diagRecordAsrTranscribe({
  required bool ok,
  required int ms,
  String execDev = '',
  bool failover = false,
  String fromDev = '',
  String toDev = '',
  int? rc,
  String errName = '',
}) {
  if (!ok) {
    clientDiagRing.record(
      DiagMod.cliAsr,
      3,
      'TRANSCRIBE_FAIL',
      fields: <String, Object?>{
        'ms': ms,
        'rc': rc,
        'err_name': errName.isNotEmpty ? errName : 'ASR_ERR',
      },
    );
    return;
  }
  if (failover) {
    clientDiagRing.record(
      DiagMod.cliAsr,
      4,
      'PROXY_FAILOVER',
      fields: <String, Object?>{
        'ms': ms,
        'failover': 1,
        if (fromDev.isNotEmpty) 'from_dev': fromDev,
        if (toDev.isNotEmpty) 'to_dev': toDev,
        if (execDev.isNotEmpty) 'exec_dev': execDev,
      },
    );
  }
}

/// Thin 60s-coalesced hook for `BF-673` host clock calibration (`CLI_STRM/CLK_SYNC`).
void diagRecordClockSync({required int offsetMs, required int deltaMs, ClientDiagRing? ring}) =>
    (ring ?? clientDiagRing).record(
      DiagMod.cliStrm, 6, 'CLK_SYNC',
      fields: <String, Object?>{'ms': offsetMs, 'stale_ms': deltaMs},
      coalesceKey: 'CLK_SYNC', windowMs: 60000,
    );

/// Thin 10s-coalesced hook for `BF-674` presence watermark reset (`CLI_PUSH/PRES_WATERMARK_RESET`).
void diagRecordPresenceWatermarkReset({required int count, ClientDiagRing? ring}) =>
    (ring ?? clientDiagRing).record(
      DiagMod.cliPush, 6, 'PRES_WATERMARK_RESET',
      fields: <String, Object?>{'count': count},
      coalesceKey: 'PRES_WATERMARK_RESET', windowMs: 10000,
    );
