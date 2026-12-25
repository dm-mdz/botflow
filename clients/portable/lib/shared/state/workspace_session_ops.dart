import '../proto/gen/rpc.gen.dart';
import '../proto/primary_connector.dart';
import 'workspace_state.dart';

/// Metadata for bootstrapping the Tier-1 「一级项目管理」 Bot during `createProject`.
class ProjectManagerBootstrapMeta {
  const ProjectManagerBootstrapMeta({
    this.name = '一级项目管理',
    this.roleTitle = '一级项目管理',
    this.vendorId = 'claude',
    this.modelId = 'claude-sonnet-4-5',
    this.execDeviceId = 'dev-mac-m4',
    this.groupId = 0,
    this.dmConvId,
  });

  final String name;
  final String roleTitle;
  final String vendorId;
  final String modelId;
  final String execDeviceId;
  final int groupId;
  final int? dmConvId;
}

/// Syncs server-created Tier-1 「一级项目管理」 Bot metadata when `chat.proj.create`
/// already returned `manager_bot_id > 0` (P0-1 dedup: zero duplicate `chat.bot.create`).
Future<ProjectManagerBootstrapMeta> fetchServerManagerBootstrapMeta({
  required PortableRpcClient rpc,
  required int projId,
  required int managerBotId,
  int? fallbackDmConvId,
}) async {
  String name = '一级项目管理';
  String roleTitle = '一级项目管理';
  String vendorId = 'claude';
  String modelId = 'claude-sonnet-4-5';
  String execDeviceId = 'dev-mac-m4';
  int groupId = 0;
  int? dmConvId = fallbackDmConvId;
  try {
    final Map<String, Object?> botsResp = await rpc.call(
      'chat.bot.list',
      <String, Object?>{'proj_id': projId},
      linkId: BfRpcIds.chatBotList,
    );
    final Object? rawList = botsResp['items'] ?? botsResp['bots'];
    if (botsResp['ok'] != false && rawList is List<Object?>) {
      for (final Object? entry in rawList) {
        if (entry is! Map<Object?, Object?>) {
          continue;
        }
        final int bid =
            ((entry['id'] ?? entry['bot_id']) as num?)?.toInt() ?? 0;
        if (bid != managerBotId) {
          continue;
        }
        final String sName = (entry['name'] ?? '').toString().trim();
        if (sName.isNotEmpty) name = sName;
        final String sRole = (entry['role_title'] ?? '').toString().trim();
        if (sRole.isNotEmpty) roleTitle = sRole;
        final String sVendor = (entry['vendor'] ?? '').toString().trim();
        if (sVendor.isNotEmpty) vendorId = sVendor;
        final String sModel =
            (entry['model'] ?? entry['model_id'] ?? '').toString().trim();
        if (sModel.isNotEmpty) modelId = sModel;
        final String sDev = (entry['exec_device_id'] ?? '').toString().trim();
        if (sDev.isNotEmpty) execDeviceId = sDev;
        final int sGroup = (entry['group_id'] as num?)?.toInt() ?? 0;
        if (sGroup > 0) groupId = sGroup;
        final int sDm =
            ((entry['dm_conv_id'] ?? entry['dmConvId']) as num?)?.toInt() ?? 0;
        if (sDm > 0) dmConvId = sDm;
        break;
      }
    }
  } on Object {
    // Best-effort metadata sync; keep response IDs as fallback.
  }
  return ProjectManagerBootstrapMeta(
    name: name,
    roleTitle: roleTitle,
    vendorId: vendorId,
    modelId: modelId,
    execDeviceId: execDeviceId,
    groupId: groupId,
    dmConvId: dmConvId,
  );
}

/// Legacy compatibility fallback ONLY when an older core returns `manager_bot_id == 0`.
Future<({int? managerBotId, int? dmConvId})> createLegacyProjectManagerFallback({
  required PortableRpcClient rpc,
  required int projId,
  required ProjectManagerBootstrapMeta meta,
}) async {
  try {
    final Map<String, Object?> botResp = await rpc.call(
      'chat.bot.create',
      <String, Object?>{
        'proj_id': projId,
        'name': meta.name,
        'role_title': meta.roleTitle,
        'vendor': meta.vendorId,
        'model': meta.modelId,
        'perm_mode': 'default',
      },
      linkId: BfRpcIds.chatBotCreate,
    );
    final int createdBid =
        ((botResp['id'] ?? botResp['bot_id']) as num?)?.toInt() ?? 0;
    if (botResp['ok'] != false && createdBid > 0) {
      final int createdDm = (botResp['dm_conv_id'] as num?)?.toInt() ?? 0;
      await rpc.call(
        'chat.proj.update',
        <String, Object?>{'id': projId, 'manager_bot_id': createdBid},
        linkId: BfRpcIds.chatProjUpdate,
      );
      return (
        managerBotId: createdBid,
        dmConvId: createdDm > 0 ? createdDm : null,
      );
    }
  } on Object {
    // Keep local mirror fallback if legacy RPC is unavailable.
  }
  return (managerBotId: null, dmConvId: null);
}

/// Result wrapper for `5931 chat.handoff.trigger` manual Session Switch RPC.
class SessionSwitchResult {
  const SessionSwitchResult({
    required this.ok,
    required this.mode,
    this.deferred = false,
    this.errorCode = 0,
    this.message = '',
  });

  final bool ok;
  final String mode;
  final bool deferred;
  final int errorCode;
  final String message;
}

int _extractErrCode(Map<String, Object?> resp) {
  final Object? raw = resp['error_code'] ?? resp['code'];
  if (raw is int && raw != 0) {
    return raw;
  }
  if (raw is num && raw.toInt() != 0) {
    return raw.toInt();
  }
  final Object? err = resp['error'];
  if (err is Map<Object?, Object?>) {
    final Object? nested = err['code'] ?? err['error_code'];
    if (nested is int && nested != 0) {
      return nested;
    }
    if (nested is num && nested.toInt() != 0) {
      return nested.toInt();
    }
  }
  return -1;
}

String _extractErrMessage(Map<String, Object?> resp) {
  final Object? direct = resp['error_msg'] ?? resp['message'];
  if (direct is String && direct.trim().isNotEmpty) {
    return direct.trim();
  }
  final Object? err = resp['error'];
  if (err is String && err.trim().isNotEmpty) {
    return err.trim();
  }
  if (err is Map<Object?, Object?>) {
    final Object? msg = err['message'] ?? err['msg'];
    if (msg is String && msg.trim().isNotEmpty) {
      return msg.trim();
    }
  }
  return '';
}

/// Tier-2 Foreman role toggle (`chat.bot.update`) & dual-mode manual Session Switch
/// (`5931 chat.handoff.trigger`) operations on [WorkspaceNotifier].
extension WorkspaceHierarchyAndSessionOps on WorkspaceNotifier {
  /// Updates a permanent non-Tier-1 Bot's `org_role` (`'worker'` | `'foreman'`)
  /// via `chat.bot.update(5900)`.
  Future<bool> setBotOrgRole(int botId, String orgRole) async {
    final String normalized = orgRole.trim().toLowerCase();
    if (normalized != BotItem.orgRoleWorker &&
        normalized != BotItem.orgRoleForeman) {
      return false;
    }
    final WorkspaceState cur = snapshotState;
    final BotItem? target = cur.botById(botId);
    if (target == null) {
      return false;
    }
    ProjectItem? ownerProj;
    for (final ProjectItem p in cur.projects) {
      if (p.id == target.projId) {
        ownerProj = p;
        break;
      }
    }
    final bool isDirector = target.isManager ||
        (ownerProj != null && target.isProjectDirector(ownerProj));
    if (normalized == BotItem.orgRoleForeman &&
        (isDirector || target.ephemeral)) {
      return false;
    }

    final PortableRpcClient? rpc = rpcClient;
    if (rpc != null) {
      try {
        final Map<String, Object?> resp = await rpc.call(
          'chat.bot.update',
          <String, Object?>{
            'id': botId,
            'bot_id': botId,
            'org_role': normalized,
          },
          linkId: BfRpcIds.chatBotUpdate,
        );
        if (resp['ok'] == false || resp.containsKey('error_code')) {
          return false;
        }
      } on Object {
        return false;
      }
    }

    final WorkspaceState latest = snapshotState;
    final BotItem latestTarget = latest.botById(botId) ?? target;
    final String curUid = latestTarget.botUid.trim();
    final bool demotingForeman =
        latestTarget.isForeman && normalized == BotItem.orgRoleWorker;
    final bool promotingForeman = normalized == BotItem.orgRoleForeman;
    replaceState(
      latest.copyWith(
        bots: latest.bots.map((BotItem b) {
          if (b.id == botId) {
            return b.copyWith(
              orgRole: normalized,
              parentBotUid: promotingForeman ? '' : null,
              clearParentBotId: promotingForeman,
            );
          }
          if (demotingForeman &&
              !b.ephemeral &&
              b.projId == latestTarget.projId &&
              ((curUid.isNotEmpty && b.parentBotUid.trim() == curUid) ||
                  b.parentBotId == latestTarget.id)) {
            return b.copyWith(
              parentBotUid: '',
              clearParentBotId: true,
            );
          }
          return b;
        }).toList(),
      ),
    );
    return true;
  }

  /// Triggers dual-mode manual Session Switch (`mode='handoff'` | `'clean'`)
  /// via `5931 chat.handoff.trigger` (`BfRpcIds.chatHandoffTrigger`).
  Future<SessionSwitchResult> switchBotSession(
    int botId, {
    required String mode,
    bool clearRedlines = true,
    bool forceCancel = false,
  }) async {
    final String normalizedMode =
        mode.trim().toLowerCase() == 'clean' ? 'clean' : 'handoff';
    final bool isClean = normalizedMode == 'clean';
    final WorkspaceState cur = snapshotState;
    final BotItem? target = cur.botById(botId);
    final int convId =
        target != null ? cur.resolveDirectConvId(target) : botId;

    final PortableRpcClient? rpc = rpcClient;
    if (rpc != null) {
      try {
        final Map<String, Object?> resp = await rpc.call(
          'chat.handoff.trigger',
          <String, Object?>{
            'bot_id': botId,
            'conv_id': convId,
            'mode': normalizedMode,
            'reason': isClean ? 'manual_clean' : 'manual_handoff',
            'defer_after_turn': !forceCancel,
            'skip_summary': isClean,
            'clear_redlines': isClean ? clearRedlines : false,
            'force_cancel': forceCancel,
          },
          linkId: BfRpcIds.chatHandoffTrigger,
        );
        if (resp['ok'] == false || resp.containsKey('error_code')) {
          final int code = _extractErrCode(resp);
          final String serverMsg = _extractErrMessage(resp);
          final String friendly = switch (code) {
            BfErrors.bfChatEExecOffline => '执行电脑当前离线，无法更换 Session',
            BfErrors.bfChatEPaused => '该 Bot 已暂停，请恢复后再更换 Session',
            _ => serverMsg.isNotEmpty
                ? serverMsg
                : '更换 Session 失败（错误码 $code）',
          };
          return SessionSwitchResult(
            ok: false,
            mode: normalizedMode,
            errorCode: code,
            message: friendly,
          );
        }
        final bool deferred = resp['deferred'] == true ||
            resp['pending'] == true ||
            (resp['status'] ?? '').toString().toLowerCase() == 'deferred';
        return SessionSwitchResult(
          ok: true,
          mode: normalizedMode,
          deferred: deferred,
          message: deferred
              ? '已预约本轮结束后切换新 Session'
              : (isClean ? '已干净创建新 Session' : '已触发交接更换 Session'),
        );
      } on Object {
        return SessionSwitchResult(
          ok: false,
          mode: normalizedMode,
          message: '更换 Session 请求失败，请检查网络连接',
        );
      }
    }

    return SessionSwitchResult(
      ok: true,
      mode: normalizedMode,
      deferred: false,
      message: isClean ? '已干净创建新 Session' : '已触发交接更换 Session',
    );
  }
}
