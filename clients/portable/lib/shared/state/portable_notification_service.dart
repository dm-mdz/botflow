import 'dart:async';

import '../../plat/notification_channel.dart';
import 'todos_tasks_state.dart';

/// Application-level coordinator for Android dual-channel notifications,
/// lockscreen secret redaction, per-conversation 3s message cooldown, and
/// cross-device approval clearance (`BF-652`, `R1220-104556`).
class PortableNotificationService {
  PortableNotificationService({required PortableNotificationPlatform platform})
      : _platform = platform;

  static const String channelApprovals = 'botflow_approvals';
  static const String channelMessages = 'botflow_messages';
  static const int messageCooldownMs = 3000;
  static const int maxBodyLength = 80;
  static const String secureStoreGenericBody = '需要安全输入，请打开 BotFlow 处理';

  static final RegExp _secretTokenPattern = RegExp(
    r'(?:sk-[A-Za-z0-9_\-]{6,}|Bearer\s+[A-Za-z0-9._\-+/=]{6,}|ghp_[A-Za-z0-9]{6,}|eyJ[A-Za-z0-9_\-]{10,}(?:\.[A-Za-z0-9_\-]+){0,2})',
    caseSensitive: false,
  );
  static final RegExp _whitespacePattern = RegExp(r'\s+');

  final PortableNotificationPlatform _platform;
  final Map<int, int> _lastMessageNotifyMs = <int, int>{};
  bool _permissionRequestedThisSession = false;
  bool _permissionGranted = false;
  Future<bool>? _inFlightPermission;

  /// Sanitizes notification body text for lockscreen safety:
  /// - `secure_store` items ALWAYS return [secureStoreGenericBody].
  /// - Collapses whitespace/newlines, masks `sk-`/`Bearer `/`ghp_`/`eyJ` tokens
  ///   with `[已隐藏]`, and truncates to `<= 80` characters.
  static String sanitizeBody(
    String raw, {
    bool isSecureStore = false,
    String fallback = '',
  }) {
    if (isSecureStore) {
      return secureStoreGenericBody;
    }
    final String flat = raw.replaceAll(_whitespacePattern, ' ').trim();
    if (flat.isEmpty) {
      return fallback;
    }
    final String redacted = flat.replaceAll(_secretTokenPattern, '[已隐藏]');
    if (redacted.length <= maxBodyLength) {
      return redacted;
    }
    return '${redacted.substring(0, maxBodyLength - 1)}…';
  }

  /// Lazily requests notification permission at most once per app session.
  Future<bool> ensurePermissionOnce() async {
    if (_permissionGranted) {
      return true;
    }
    if (_inFlightPermission != null) {
      return _inFlightPermission!;
    }
    if (_permissionRequestedThisSession) {
      return false;
    }
    _permissionRequestedThisSession = true;
    final Future<bool> req = _platform.ensurePermission().then((bool ok) {
      _permissionGranted = ok;
      return ok;
    }).catchError((Object _) {
      return false;
    }).whenComplete(() {
      _inFlightPermission = null;
    });
    _inFlightPermission = req;
    return req;
  }

  /// Registers tap handler and immediately consumes any pending cold-start tap route.
  void bindTapHandler(void Function(PortableNotificationRoute route) onTap) {
    _platform.setTapHandler(onTap);
    unawaited(
      _platform.consumePendingLaunchRoute().then((PortableNotificationRoute? route) {
        if (route != null) {
          onTap(route);
        }
      }).catchError((Object _) {}),
    );
  }

  void unbindTapHandler() {
    _platform.setTapHandler(null);
  }

  /// Posts an approval/decision notification on `botflow_approvals` (`IMPORTANCE_HIGH`).
  Future<bool> notifyCrossDeviceAlert(
    CrossDeviceAlertEvent alert, {
    bool isSecureStore = false,
  }) async {
    if ((alert.kind != 'todo' && alert.kind != 'decision') ||
        alert.refId.trim().isEmpty) {
      return false;
    }
    final bool granted = await ensurePermissionOnce();
    if (!granted) {
      return false;
    }
    final String tag = '${alert.kind}:${alert.refId.trim()}';
    final String titlePrefix = alert.kind == 'decision' ? '待拍板决策' : '待确认审批';
    final String title = isSecureStore
        ? '安全凭证确认'
        : sanitizeBody(alert.title, fallback: titlePrefix);
    final String body = sanitizeBody(
      alert.subtitle.isNotEmpty ? alert.subtitle : alert.title,
      isSecureStore: isSecureStore,
      fallback: '请打开 BotFlow 查看详情',
    );
    return _platform.showNotification(
      tag: tag,
      channel: channelApprovals,
      title: title,
      body: body,
      routeKind: 'approval',
      projId: alert.projId,
      highRisk: alert.isHighRisk,
    );
  }

  /// Posts a background/non-active-conversation Bot message notification on
  /// `botflow_messages` with per-`convId` 3s cooldown and lockscreen redaction.
  Future<bool> notifyIncomingMessage({
    required Map<String, Object?> payload,
    required bool isForActiveConv,
    required bool appBackgrounded,
    String? botDisplayName,
    int? nowMs,
  }) async {
    if (isForActiveConv && !appBackgrounded) {
      return false;
    }
    final String event = (payload['event'] ?? payload['kind'] ?? '')
        .toString()
        .trim()
        .toLowerCase();
    if (event == 'msg_withdrawn' || event == 'msg_dispatched') {
      return false;
    }
    final int senderBotId = _parseInt(payload['sender_bot_id']) > 0
        ? _parseInt(payload['sender_bot_id'])
        : _parseInt(payload['bot_id']);
    if (senderBotId <= 0) {
      return false;
    }
    final int convId = _parseInt(payload['conv_id']);
    if (convId <= 0) {
      return false;
    }
    final int ts = nowMs ?? DateTime.now().millisecondsSinceEpoch;
    final int? prevTs = _lastMessageNotifyMs[convId];
    if (prevTs != null && ts - prevTs < messageCooldownMs) {
      return false;
    }
    final bool granted = await ensurePermissionOnce();
    if (!granted) {
      return false;
    }
    _lastMessageNotifyMs[convId] = ts;

    final int projId = _parseInt(payload['proj_id']);
    final String rawTitle = (botDisplayName != null && botDisplayName.trim().isNotEmpty)
        ? botDisplayName.trim()
        : (payload['bot_name']?.toString().trim().isNotEmpty == true
            ? payload['bot_name'].toString().trim()
            : 'Bot #$senderBotId');
    final String rawBody = (payload['body_text'] ??
            payload['content'] ??
            payload['text'] ??
            '')
        .toString();
    final String body = sanitizeBody(rawBody, fallback: '发来一条新消息');
    return _platform.showNotification(
      tag: 'msg:$convId',
      channel: channelMessages,
      title: sanitizeBody(rawTitle, fallback: 'BotFlow'),
      body: body,
      routeKind: 'message',
      convId: convId,
      projId: projId,
    );
  }

  /// Syncs currently pending approval/decision tags with Android system tray so
  /// any approval settled on another device is immediately canceled (never touching `msg:*`).
  Future<void> syncActiveApprovals({
    required List<ApprovalTodoItem> todos,
    required List<PendingDecisionItem> decisions,
  }) async {
    final Set<String> activeTags = <String>{
      for (final ApprovalTodoItem t in todos)
        if (t.todoId.trim().isNotEmpty) 'todo:${t.todoId.trim()}',
      for (final PendingDecisionItem d in decisions)
        if (!d.isAnswered && d.id.trim().isNotEmpty) 'decision:${d.id.trim()}',
    };
    await _platform.syncActiveApprovalTags(activeTags);
  }

  /// Cancels any message notification for [convId] once the user opens that chat.
  Future<void> cancelMessageNotification(int convId) async {
    if (convId <= 0) {
      return;
    }
    await _platform.cancelNotification('msg:$convId');
  }

  /// Returns `true` when the currently displayed foreground [CrossDeviceAlertEvent]
  /// refers to a todo or decision that has already been answered/removed.
  static bool shouldClearStaleAlert(
    CrossDeviceAlertEvent? current, {
    required List<ApprovalTodoItem> todos,
    required List<PendingDecisionItem> decisions,
  }) {
    if (current == null) {
      return false;
    }
    if (current.kind == 'todo') {
      return !todos.any((ApprovalTodoItem t) => t.todoId == current.refId);
    }
    if (current.kind == 'decision') {
      return !decisions.any(
        (PendingDecisionItem d) => !d.isAnswered && d.id == current.refId,
      );
    }
    return false;
  }

  static int _parseInt(Object? raw) {
    if (raw is int) return raw;
    if (raw is num) return raw.toInt();
    if (raw is String) return int.tryParse(raw.trim()) ?? 0;
    return 0;
  }
}
