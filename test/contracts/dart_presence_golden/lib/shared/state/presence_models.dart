/// Canonical 11-state presence code aligned 1:1 with Desktop `BotPresenceState`
/// and `schema/wire_proto.json` (`0=IDLE..10=OFFLINE`; migrated to `wire.gen.dart`
/// in Phase-2 once `W1-0` Schema Freeze lands).
enum BotPresenceCode {
  idle(0, 'IDLE'),
  queued(1, 'QUEUED'),
  starting(2, 'STARTING'),
  streaming(3, 'STREAMING'),
  cancelling(4, 'CANCELLING'),
  thinking(5, 'THINKING'),
  toolCalling(6, 'TOOL_CALLING'),
  waitingUser(7, 'WAITING_USER'),
  paused(8, 'PAUSED'),
  error(9, 'ERROR'),
  offline(10, 'OFFLINE');

  const BotPresenceCode(this.code, this.wireName);

  final int code;
  final String wireName;

  /// All 7 active/busy presence codes (`1..7`, incl. THINKING/TOOL_CALLING/WAITING_USER).
  bool get isBusy => code >= 1 && code <= 7;

  BotPresenceStatus toLegacyStatus() => switch (this) {
        BotPresenceCode.idle => BotPresenceStatus.idle,
        BotPresenceCode.queued ||
        BotPresenceCode.starting ||
        BotPresenceCode.thinking =>
          BotPresenceStatus.starting,
        BotPresenceCode.streaming ||
        BotPresenceCode.cancelling ||
        BotPresenceCode.toolCalling =>
          BotPresenceStatus.streaming,
        BotPresenceCode.waitingUser => BotPresenceStatus.waitingApproval,
        BotPresenceCode.paused => BotPresenceStatus.paused,
        BotPresenceCode.error => BotPresenceStatus.error,
        BotPresenceCode.offline => BotPresenceStatus.offline,
      };

  static BotPresenceCode fromLegacyStatus(BotPresenceStatus status) =>
      switch (status) {
        BotPresenceStatus.idle => BotPresenceCode.idle,
        BotPresenceStatus.starting => BotPresenceCode.thinking,
        BotPresenceStatus.streaming => BotPresenceCode.streaming,
        BotPresenceStatus.waitingApproval => BotPresenceCode.waitingUser,
        BotPresenceStatus.paused => BotPresenceCode.paused,
        BotPresenceStatus.error => BotPresenceCode.error,
        BotPresenceStatus.offline => BotPresenceCode.offline,
      };
}

/// Canonical M2 presence state for a Bot (`TOPIC_BOT`).
enum BotPresenceStatus {
  idle,
  starting,
  streaming,
  waitingApproval,
  paused,
  error,
  offline;

  bool get isBusy =>
      this == BotPresenceStatus.starting ||
      this == BotPresenceStatus.streaming ||
      this == BotPresenceStatus.waitingApproval;
}

/// Authoritative M2 presence record for one Bot.
class BotPresenceEntry {
  const BotPresenceEntry({
    required this.botId,
    required this.status,
    required this.presenceSeq,
    required this.execDeviceId,
    this.bootEpoch = 0,
    this.presenceCode,
    this.activeTurnId,
    this.activeTurnUid = '',
    this.activeConvId,
    this.canStop = false,
    this.leaseExpireMs = 0,
    this.waitKind = '',
    this.errorSummary = '',
  });

  final int botId;
  final BotPresenceStatus status;
  final int presenceSeq;
  final String execDeviceId;
  final int bootEpoch;
  final BotPresenceCode? presenceCode;
  final String? activeTurnId;
  final String activeTurnUid;
  final int? activeConvId;
  final bool canStop;
  final int leaseExpireMs;
  final String waitKind;
  final String errorSummary;

  BotPresenceCode get effectivePresenceCode =>
      presenceCode ?? BotPresenceCode.fromLegacyStatus(status);

  bool get isBusy => effectivePresenceCode.isBusy;

  @override
  bool operator ==(Object other) =>
      identical(this, other) ||
      other is BotPresenceEntry &&
          other.botId == botId &&
          other.status == status &&
          other.presenceSeq == presenceSeq &&
          other.execDeviceId == execDeviceId &&
          other.bootEpoch == bootEpoch &&
          other.presenceCode == presenceCode &&
          other.activeTurnId == activeTurnId &&
          other.activeTurnUid == activeTurnUid &&
          other.activeConvId == activeConvId &&
          other.canStop == canStop &&
          other.leaseExpireMs == leaseExpireMs &&
          other.waitKind == waitKind &&
          other.errorSummary == errorSummary;

  @override
  int get hashCode => Object.hash(
        botId,
        status,
        presenceSeq,
        execDeviceId,
        bootEpoch,
        presenceCode,
        activeTurnId,
        activeTurnUid,
        activeConvId,
        canStop,
        leaseExpireMs,
        waitKind,
        errorSummary,
      );
}

/// Presence store consuming M2 `TOPIC_BOT` with strict monotonic `presenceSeq` guard.
class PresenceState {
  const PresenceState({required this.entries});

  const PresenceState.empty() : entries = const <int, BotPresenceEntry>{};

  final Map<int, BotPresenceEntry> entries;

  BotPresenceEntry? forBot(int botId) => entries[botId];

  bool isBotBusy(int botId) => entries[botId]?.isBusy ?? false;

  /// Returns `true` when [botId] is busy/waiting in another conversation.
  bool isBotBusyInOtherConv(int botId, int convId) {
    final BotPresenceEntry? entry = entries[botId];
    if (entry == null || !entry.isBusy) {
      return false;
    }
    return entry.activeConvId != null && entry.activeConvId != convId;
  }
}

/// Unified avatar & row display status aligned with Desktop `BotAvatarStatus`.
enum BotDisplayStatus {
  idle,
  busy,
  thinking,
  waiting,
  paused,
  error,
  offline,
  unauthenticated,
  uninstalled,
  probing;

  bool get isBusy =>
      this == BotDisplayStatus.busy || this == BotDisplayStatus.thinking;

  String get label => switch (this) {
        BotDisplayStatus.busy => '进行中',
        BotDisplayStatus.thinking => '思考中',
        BotDisplayStatus.waiting => '待确认',
        BotDisplayStatus.error => '异常',
        BotDisplayStatus.paused => '已暂停',
        BotDisplayStatus.unauthenticated => '未登录',
        BotDisplayStatus.uninstalled => '未安装',
        BotDisplayStatus.probing => '检测中',
        BotDisplayStatus.offline => '离线',
        BotDisplayStatus.idle => '空闲',
      };
}

/// Resolved single-source display status consumed by every `PlushAvatar` and Bot row.
class BotStatusDisplay {
  const BotStatusDisplay({
    required this.status,
    required this.title,
  });

  final BotDisplayStatus status;
  final String title;

  bool get isBusy => status.isBusy;

  @override
  bool operator ==(Object other) =>
      identical(this, other) ||
      other is BotStatusDisplay &&
          other.status == status &&
          other.title == title;

  @override
  int get hashCode => Object.hash(status, title);
}

/// CLI / vendor availability diagnostic entry mirrored from primary core (`BF-496`).
class VendorHarnessDiag {
  const VendorHarnessDiag({
    required this.vendor,
    required this.installed,
    required this.ready,
    required this.unauthenticated,
    required this.status,
    this.version = '',
    this.binPath = '',
    this.error = '',
  });

  final String vendor;
  final bool installed;
  final bool ready;
  final bool unauthenticated;

  /// `'ok'` | `'unauthenticated'` | `'missing'`
  final String status;
  final String version;
  final String binPath;
  final String error;

  static VendorHarnessDiag? tryFromJson(Map<Object?, Object?> item) {
    final String vendor =
        (item['vendor'] ?? item['id'] ?? '').toString().trim().toLowerCase();
    if (vendor.isEmpty) {
      return null;
    }
    final String rawStatus = (item['status'] ?? '').toString().trim().toLowerCase();
    final String binPath = (item['path'] ?? item['binPath'] ?? '').toString().trim();
    final bool unauthenticated = rawStatus == 'unauthenticated' ||
        (item['logged_in'] == false && binPath.isNotEmpty);
    final bool ready = rawStatus == 'ok' ||
        (rawStatus.isEmpty && item['installed'] == true && !unauthenticated);
    final String status =
        ready ? 'ok' : (unauthenticated ? 'unauthenticated' : 'missing');
    return VendorHarnessDiag(
      vendor: vendor,
      installed: ready || unauthenticated,
      ready: ready,
      unauthenticated: unauthenticated,
      status: status,
      version: (item['version'] ?? '').toString().trim(),
      binPath: binPath,
      error: (item['error'] ?? '').toString().trim(),
    );
  }
}

/// Live turn-stream classification (`busy` vs `thinking`) derived from `chatProvider.streamsByConv`.
enum ActiveStreamBotStatus {
  busy,
  thinking,
}
