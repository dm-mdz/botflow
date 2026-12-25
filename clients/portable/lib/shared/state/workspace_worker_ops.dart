import '../diag/client_diag_ring.dart';
import '../proto/gen/rpc.gen.dart';
import '../proto/primary_connector.dart';
import 'workspace_push_helpers.dart';
import 'workspace_state.dart';

/// Result wrapper for `BF-613` elastic worker RPC operations (`5933..5936`).
class WorkerOpResult<T> {
  const WorkerOpResult({
    required this.ok,
    this.data,
    this.errorCode = 0,
    this.message = '',
    this.quotaMax,
  });

  final bool ok;
  final T? data;
  final int errorCode;
  final String message;
  final int? quotaMax;
}

int? _readPositiveInt(Object? raw) {
  if (raw is int && raw > 0) return raw;
  if (raw is num && raw.toInt() > 0) return raw.toInt();
  if (raw is String) {
    final int? parsed = int.tryParse(raw.trim());
    if (parsed != null && parsed > 0) return parsed;
  }
  return null;
}

int? _extractQuotaMax(Map<String, Object?> resp, {int? fallback}) {
  final int? direct = _readPositiveInt(resp['quota_max'] ?? resp['quotaMax']);
  if (direct != null) return direct;
  final Object? data = resp['data'];
  if (data is Map<Object?, Object?>) {
    final int? nested = _readPositiveInt(data['quota_max'] ?? data['quotaMax']);
    if (nested != null) return nested;
  }
  final Object? errObj = resp['error'];
  if (errObj is Map<Object?, Object?>) {
    final int? nested =
        _readPositiveInt(errObj['quota_max'] ?? errObj['quotaMax']);
    if (nested != null) return nested;
  }
  return (fallback != null && fallback > 0) ? fallback : null;
}

int _extractErrorCode(Map<String, Object?> resp) {
  final Object? raw = resp['error_code'] ?? resp['code'];
  if (raw is int && raw != 0) return raw;
  if (raw is num && raw.toInt() != 0) return raw.toInt();
  final Object? errObj = resp['error'];
  if (errObj is Map<Object?, Object?>) {
    final Object? nested = errObj['code'] ?? errObj['error_code'];
    if (nested is int && nested != 0) return nested;
    if (nested is num && nested.toInt() != 0) return nested.toInt();
  }
  return -1;
}

String _extractServerMessage(Map<String, Object?> resp) {
  final Object? direct = resp['error_msg'] ?? resp['message'];
  if (direct is String && direct.trim().isNotEmpty) return direct.trim();
  final Object? errObj = resp['error'];
  if (errObj is String && errObj.trim().isNotEmpty) return errObj.trim();
  if (errObj is Map<Object?, Object?>) {
    final Object? msg = errObj['message'] ?? errObj['msg'];
    if (msg is String && msg.trim().isNotEmpty) return msg.trim();
  }
  return '';
}

/// Maps `BF-613` worker error codes (`-207015..-207019`) into clear Chinese copy.
/// Dynamically interpolates [quotaMax] when present rather than hardcoding a fixed cap.
String mapWorkerErrorMessage(
  int errorCode, {
  int? quotaMax,
  String? serverMessage,
}) {
  switch (errorCode) {
    case BfErrors.bfChatEWorkerQuota:
      if (quotaMax != null && quotaMax > 0) {
        return '项目活跃临时工已达上限 $quotaMax 个，请先收缩其他分身';
      }
      return '项目活跃临时工已达上限，请先收缩其他分身';
    case BfErrors.bfChatEWorkerDepth:
      return '临时分身不可再嵌套派生';
    case BfErrors.bfChatEWorkerBusy:
      return '该分身正在执行任务，请先停止再收缩';
    case BfErrors.bfChatEWorkerRetired:
      return '该分身已收缩归档，请先唤醒';
    case BfErrors.bfChatEWorkerNotEphemeral:
      return '常驻 Bot 不支持收缩';
    case BfErrors.bfChatEExecOffline:
      return '执行设备已离线，请先恢复连接再试';
    case -5:
      return '连接超时或主设备离线，请稍后重试';
    default:
      final String trimmed = (serverMessage ?? '').trim();
      return trimmed.isNotEmpty ? trimmed : '临时分身操作失败（错误码 $errorCode）';
  }
}

Future<Map<String, Object?>> _safeWorkerRpcCall(
  PortableRpcClient rpc,
  String method,
  Map<String, Object?> params, {
  required int linkId,
}) async {
  try {
    final Map<String, Object?> resp = await rpc.call(method, params, linkId: linkId);
    if (resp['ok'] == false || resp.containsKey('error_code')) {
      clientDiagRing.record(DiagMod.cliPush, 4, 'WORKER_OP_FAIL', fields: <String, Object?>{'method': method, 'code': _extractErrorCode(resp), 'reason': 'rpc_err'});
    }
    return resp;
  } on Object catch (err) {
    final String low = err.toString().toLowerCase();
    final bool off = low.contains('offline') || low.contains('disconnect') || low.contains('timeout');
    final int code = off ? -5 : -1;
    clientDiagRing.record(DiagMod.cliPush, 4, 'WORKER_OP_FAIL', fields: <String, Object?>{'method': method, 'code': code, 'reason': off ? 'timeout_offline' : 'exception'});
    return <String, Object?>{'ok': false, 'error_code': code, 'error_msg': ''};
  }
}

/// Read-only helpers for retired workers on [WorkspaceState].
extension WorkspaceRetiredWorkerGetters on WorkspaceState {
  /// Returns all known retired workers for the active project, sorted newest-first.
  List<BotItem> get retiredWorkersForActiveProject {
    final List<BotItem> list = retiredById.values
        .where((BotItem b) => b.projId == selectedProjectId)
        .toList()
      ..sort((BotItem a, BotItem b) => b.retiredMs.compareTo(a.retiredMs));
    return list;
  }

  BotItem? retiredBotById(int botId) => retiredById[botId];

  /// Returns cached retired workers belonging to a specific parent Bot.
  List<BotItem> retiredWorkersForParent({
    String parentBotUid = '',
    int? parentBotId,
  }) {
    final String key = _parentCacheKey(parentBotUid, parentBotId);
    if (key.isEmpty) {
      return const <BotItem>[];
    }
    return retiredByParentUid[key] ?? const <BotItem>[];
  }
}

String _parentCacheKey(String? parentBotUid, int? parentBotId) {
  final String uid = (parentBotUid ?? '').trim();
  if (uid.isNotEmpty) return uid;
  if (parentBotId != null && parentBotId > 0) return 'id:$parentBotId';
  return '';
}

/// Elastic temporary worker lifecycle RPCs (`5933..5936`) and `TOPIC_BOT` push reducers
/// (`bot_retired` / `bot_woken`) on [WorkspaceNotifier].
extension WorkspaceWorkerOps on WorkspaceNotifier {
  void _recordRetiredWorker(BotItem bot) {
    final BotItem retired = bot.copyWith(
      ephemeral: true,
      hidden: true,
      retiredMs: bot.retiredMs > 0
          ? bot.retiredMs
          : DateTime.now().millisecondsSinceEpoch,
    );
    final WorkspaceState cur = snapshotState;
    final Map<int, BotItem> nextById = Map<int, BotItem>.from(cur.retiredById)
      ..[retired.id] = retired;
    final Map<String, List<BotItem>> nextByParent =
        Map<String, List<BotItem>>.from(cur.retiredByParentUid);
    final String key = _parentCacheKey(retired.parentBotUid, retired.parentBotId);
    if (key.isNotEmpty) {
      dirtyRetiredParents.add(key);
      final List<BotItem> existingList = nextByParent[key] ?? const <BotItem>[];
      final List<BotItem> updated = <BotItem>[
        retired,
        ...existingList.where((BotItem b) => b.id != retired.id),
      ]..sort((BotItem a, BotItem b) => b.retiredMs.compareTo(a.retiredMs));
      nextByParent[key] = updated;
    }
    replaceState(
      cur.copyWith(
        bots: cur.bots.where((BotItem b) => b.id != retired.id).toList(),
        retiredById: nextById,
        retiredByParentUid: nextByParent,
      ),
    );
  }

  void _clearRetiredWorker(int botId, {String? parentBotUid, int? parentBotId}) {
    final WorkspaceState cur = snapshotState;
    final BotItem? prev = cur.retiredById[botId];
    final Map<int, BotItem> nextById = Map<int, BotItem>.from(cur.retiredById)
      ..remove(botId);
    final Map<String, List<BotItem>> nextByParent =
        Map<String, List<BotItem>>.from(cur.retiredByParentUid);
    final String key = _parentCacheKey(
      (parentBotUid != null && parentBotUid.trim().isNotEmpty)
          ? parentBotUid
          : prev?.parentBotUid,
      parentBotId ?? prev?.parentBotId,
    );
    if (key.isNotEmpty && nextByParent.containsKey(key)) {
      nextByParent[key] =
          nextByParent[key]!.where((BotItem b) => b.id != botId).toList();
    }
    replaceState(
      cur.copyWith(
        retiredById: nextById,
        retiredByParentUid: nextByParent,
      ),
    );
  }

  /// Lists retired temporary workers via `chat.bot.retired.list(5933)`.
  Future<WorkerOpResult<List<BotItem>>> listRetiredWorkers({
    required int projId,
    String parentBotUid = '',
    int? parentBotId,
    bool force = false,
  }) async {
    final String uid = parentBotUid.trim();
    final String cacheKey = _parentCacheKey(uid, parentBotId);
    final WorkspaceState cur = snapshotState;
    if (!force &&
        cacheKey.isNotEmpty &&
        cur.retiredByParentUid.containsKey(cacheKey) &&
        !dirtyRetiredParents.contains(cacheKey)) {
      return WorkerOpResult<List<BotItem>>(
        ok: true,
        data: cur.retiredByParentUid[cacheKey]!,
        quotaMax: cur.workerQuotaMax,
      );
    }

    final PortableRpcClient? rpc = rpcClient;
    if (rpc == null) {
      return WorkerOpResult<List<BotItem>>(
        ok: true,
        data: cacheKey.isNotEmpty
            ? (cur.retiredByParentUid[cacheKey] ?? const <BotItem>[])
            : cur.retiredWorkersForActiveProject,
        quotaMax: cur.workerQuotaMax,
      );
    }

    final Map<String, Object?> resp = await _safeWorkerRpcCall(
      rpc, 'chat.bot.retired.list',
      <String, Object?>{
        'proj_id': projId,
        if (uid.isNotEmpty) 'parent_bot_uid': uid,
        if (parentBotId != null && parentBotId > 0) 'parent_bot_id': parentBotId,
      },
      linkId: BfRpcIds.chatBotRetiredList,
    );
    if (resp['ok'] == false || resp.containsKey('error_code')) {
      final int code = _extractErrorCode(resp);
      final int? qMax = _extractQuotaMax(resp, fallback: cur.workerQuotaMax);
      return WorkerOpResult<List<BotItem>>(
        ok: false,
        errorCode: code,
        message: mapWorkerErrorMessage(
          code,
          quotaMax: qMax,
          serverMessage: _extractServerMessage(resp),
        ),
        quotaMax: qMax,
      );
    }

    final List<BotItem> parsed = <BotItem>[];
    final Object? rawItems = resp['items'];
    if (rawItems is List<Object?>) {
      for (final Object? entry in rawItems) {
        if (entry is Map<Object?, Object?>) {
          final Map<String, Object?> row = <String, Object?>{
            for (final MapEntry<Object?, Object?> e in entry.entries)
              if (e.key != null) e.key.toString(): e.value,
          };
          final BotItem? item = buildBotFromWorkerPayload(
            payload: row,
            retired: true,
          );
          if (item != null) {
            parsed.add(item);
          }
        }
      }
    }
    parsed.sort((BotItem a, BotItem b) => b.retiredMs.compareTo(a.retiredMs));

    final WorkspaceState now = snapshotState;
    final Map<int, BotItem> nextById = Map<int, BotItem>.from(now.retiredById);
    for (final BotItem item in parsed) {
      nextById[item.id] = item;
    }
    final Map<String, List<BotItem>> nextByParent =
        Map<String, List<BotItem>>.from(now.retiredByParentUid);
    if (cacheKey.isNotEmpty) {
      nextByParent[cacheKey] = parsed;
      dirtyRetiredParents.remove(cacheKey);
    }
    replaceState(
      now.copyWith(
        retiredById: nextById,
        retiredByParentUid: nextByParent,
      ),
    );
    return WorkerOpResult<List<BotItem>>(
      ok: true,
      data: parsed,
      quotaMax: now.workerQuotaMax,
    );
  }

  /// Spawns an ephemeral worker under [parentBot] via `chat.bot.worker.spawn(5934)`.
  /// Never writes optimistic state on RPC failure.
  Future<WorkerOpResult<BotItem>> spawnWorker({
    required BotItem parentBot,
    String? label,
    String? workDir,
    String? execDeviceId,
    String? permMode,
  }) async {
    final WorkspaceState cur = snapshotState;
    final PortableRpcClient? rpc = rpcClient;
    if (rpc == null) {
      final int localId = nextLocalBotId();
      final BotItem created = BotItem(
        id: localId,
        projId: parentBot.projId,
        groupId: parentBot.groupId,
        roleId: parentBot.roleId,
        name: (label != null && label.trim().isNotEmpty)
            ? label.trim()
            : '${parentBot.name} · 临时工',
        roleTitle: parentBot.roleTitle,
        vendorId: parentBot.vendorId,
        modelId: parentBot.modelId,
        permMode: (permMode != null && permMode.trim().isNotEmpty)
            ? permMode.trim()
            : parentBot.permMode,
        execDeviceId: (execDeviceId != null && execDeviceId.trim().isNotEmpty)
            ? execDeviceId.trim()
            : parentBot.execDeviceId,
        bindEpoch: 1,
        accentColorValue: parentBot.accentColorValue,
        avatarJson: parentBot.avatarJson,
        reasoningTier: parentBot.reasoningTier,
        serviceTier: parentBot.serviceTier,
        parentBotId: parentBot.id,
        parentBotUid: parentBot.botUid,
        ephemeral: true,
      );
      replaceState(cur.copyWith(bots: <BotItem>[...cur.bots, created]));
      return WorkerOpResult<BotItem>(
        ok: true,
        data: created,
        quotaMax: cur.workerQuotaMax,
      );
    }

    final Map<String, Object?> resp = await _safeWorkerRpcCall(
      rpc, 'chat.bot.worker.spawn',
      <String, Object?>{
        'parent_bot_id': parentBot.id,
        if (parentBot.botUid.trim().isNotEmpty) 'parent_bot_uid': parentBot.botUid.trim(),
        if (label != null && label.trim().isNotEmpty) 'label': label.trim(),
        if (workDir != null && workDir.trim().isNotEmpty) 'work_dir': workDir.trim(),
        if (execDeviceId != null && execDeviceId.trim().isNotEmpty) 'exec_device_id': execDeviceId.trim(),
        if (permMode != null && permMode.trim().isNotEmpty) 'perm_mode': permMode.trim(),
      },
      linkId: BfRpcIds.chatBotWorkerSpawn,
    );
    final int? qMax = _extractQuotaMax(resp, fallback: cur.workerQuotaMax);
    if (resp['ok'] == false || resp.containsKey('error_code')) {
      final int code = _extractErrorCode(resp);
      if (qMax != null && qMax != cur.workerQuotaMax) {
        replaceState(cur.copyWith(workerQuotaMax: qMax));
      }
      return WorkerOpResult<BotItem>(
        ok: false,
        errorCode: code,
        message: mapWorkerErrorMessage(
          code,
          quotaMax: qMax,
          serverMessage: _extractServerMessage(resp),
        ),
        quotaMax: qMax,
      );
    }

    final BotItem? worker = buildBotFromWorkerPayload(
      payload: resp,
      fallbackParent: parentBot,
      retired: false,
    );
    if (worker == null) {
      return WorkerOpResult<BotItem>(
        ok: false,
        errorCode: -1,
        message: '服务端未返回有效的临时分身信息',
        quotaMax: qMax,
      );
    }
    final int dmConvId =
        _readPositiveInt(resp['dm_conv_id']) ?? worker.dmConvId ?? worker.id;
    final BotItem workerWithDm = worker.dmConvId == dmConvId
        ? worker
        : worker.copyWith(dmConvId: dmConvId);
    final WorkspaceState now = snapshotState;
    final bool exists = now.bots.any((BotItem b) => b.id == workerWithDm.id);
    final List<BotItem> nextBots = exists
        ? now.bots
            .map((BotItem b) => b.id == workerWithDm.id ? workerWithDm : b)
            .toList()
        : <BotItem>[...now.bots, workerWithDm];
    final bool hasConv =
        now.conversations.any((ConversationItem c) => c.id == dmConvId);
    final List<ConversationItem> nextConvs = hasConv
        ? now.conversations
        : <ConversationItem>[
            ...now.conversations,
            ConversationItem(
              id: dmConvId,
              projId: workerWithDm.projId,
              title: workerWithDm.name,
              isGroup: false,
              kind: 'dm_human',
              memberBotIds: <int>[workerWithDm.id],
            ),
          ];
    replaceState(
      now.copyWith(
        bots: nextBots,
        conversations: nextConvs,
        workerQuotaMax: qMax,
      ),
    );
    return WorkerOpResult<BotItem>(
      ok: true,
      data: workerWithDm,
      quotaMax: qMax,
    );
  }

  /// Retires an ephemeral worker via `chat.bot.worker.retire(5935)`.
  Future<WorkerOpResult<BotItem>> retireWorker({
    required int botId,
    String? reason,
    bool forceOfflineRetire = false,
  }) async {
    final WorkspaceState cur = snapshotState;
    final BotItem? target = cur.botById(botId);
    final PortableRpcClient? rpc = rpcClient;
    if (rpc == null) {
      if (target == null) {
        return const WorkerOpResult<BotItem>(
          ok: false,
          errorCode: -1,
          message: '未找到目标分身',
        );
      }
      if (!target.ephemeral) {
        return WorkerOpResult<BotItem>(
          ok: false,
          errorCode: BfErrors.bfChatEWorkerNotEphemeral,
          message: mapWorkerErrorMessage(BfErrors.bfChatEWorkerNotEphemeral),
        );
      }
      _recordRetiredWorker(target);
      return WorkerOpResult<BotItem>(
        ok: true,
        data: snapshotState.retiredById[botId],
      );
    }

    final Map<String, Object?> resp = await _safeWorkerRpcCall(
      rpc, 'chat.bot.worker.retire',
      <String, Object?>{
        'bot_id': botId,
        if (target != null && target.botUid.trim().isNotEmpty) 'bot_uid': target.botUid.trim(),
        if (reason != null && reason.trim().isNotEmpty) 'reason': reason.trim(),
        if (forceOfflineRetire) 'force_offline_retire': true,
      },
      linkId: BfRpcIds.chatBotWorkerRetire,
    );
    if (resp['ok'] == false || resp.containsKey('error_code')) {
      final int code = _extractErrorCode(resp);
      return WorkerOpResult<BotItem>(
        ok: false,
        errorCode: code,
        message: mapWorkerErrorMessage(
          code,
          quotaMax: _extractQuotaMax(resp, fallback: cur.workerQuotaMax),
          serverMessage: _extractServerMessage(resp),
        ),
      );
    }

    final BotItem? retired = buildBotFromWorkerPayload(
      payload: <String, Object?>{...resp, 'bot_id': botId},
      existing: target,
      retired: true,
    );
    if (retired != null) {
      _recordRetiredWorker(retired);
    }
    return WorkerOpResult<BotItem>(
      ok: true,
      data: retired,
      quotaMax: snapshotState.workerQuotaMax,
    );
  }

  /// Wakes a retired worker back into active roster via `chat.bot.worker.wake(5936)`.
  Future<WorkerOpResult<BotItem>> wakeWorker({
    required int botId,
  }) async {
    final WorkspaceState cur = snapshotState;
    final BotItem? prev = cur.botById(botId) ?? cur.retiredById[botId];
    final PortableRpcClient? rpc = rpcClient;
    if (rpc == null) {
      if (prev == null) {
        return const WorkerOpResult<BotItem>(
          ok: false,
          errorCode: -1,
          message: '未找到已收缩的临时分身',
        );
      }
      final BotItem woken = prev.copyWith(hidden: false, retiredMs: 0);
      final List<BotItem> nextBots = cur.bots.any((BotItem b) => b.id == botId)
          ? cur.bots.map((BotItem b) => b.id == botId ? woken : b).toList()
          : <BotItem>[...cur.bots, woken];
      replaceState(cur.copyWith(bots: nextBots));
      _clearRetiredWorker(
        woken.id,
        parentBotUid: woken.parentBotUid,
        parentBotId: woken.parentBotId,
      );
      return WorkerOpResult<BotItem>(ok: true, data: woken);
    }

    final Map<String, Object?> resp = await _safeWorkerRpcCall(
      rpc,
      'chat.bot.worker.wake',
      <String, Object?>{
        'bot_id': botId,
        if (prev != null && prev.botUid.trim().isNotEmpty)
          'bot_uid': prev.botUid.trim(),
      },
      linkId: BfRpcIds.chatBotWorkerWake,
    );
    final int? qMax = _extractQuotaMax(resp, fallback: cur.workerQuotaMax);
    if (resp['ok'] == false || resp.containsKey('error_code')) {
      final int code = _extractErrorCode(resp);
      if (qMax != null && qMax != cur.workerQuotaMax) {
        replaceState(cur.copyWith(workerQuotaMax: qMax));
      }
      return WorkerOpResult<BotItem>(
        ok: false,
        errorCode: code,
        message: mapWorkerErrorMessage(
          code,
          quotaMax: qMax,
          serverMessage: _extractServerMessage(resp),
        ),
        quotaMax: qMax,
      );
    }

    final BotItem? woken = buildBotFromWorkerPayload(
      payload: <String, Object?>{...resp, 'bot_id': botId},
      existing: prev,
      retired: false,
    );
    if (woken == null) {
      return WorkerOpResult<BotItem>(
        ok: false,
        errorCode: -1,
        message: '服务端未返回唤醒后的分身信息',
        quotaMax: qMax,
      );
    }
    final WorkspaceState now = snapshotState;
    final bool exists = now.bots.any((BotItem b) => b.id == woken.id);
    final List<BotItem> nextBots = exists
        ? now.bots.map((BotItem b) => b.id == woken.id ? woken : b).toList()
        : <BotItem>[...now.bots, woken];
    replaceState(now.copyWith(bots: nextBots, workerQuotaMax: qMax));
    _clearRetiredWorker(
      woken.id,
      parentBotUid: woken.parentBotUid,
      parentBotId: woken.parentBotId,
    );
    return WorkerOpResult<BotItem>(ok: true, data: woken, quotaMax: qMax);
  }

  /// Applies `TOPIC_BOT(2)` `event == 'bot_retired'` push payload onto workspace state.
  bool applyWorkerRetiredPush(Map<String, Object?> payload) {
    final WorkspaceState cur = snapshotState;
    final Object? nested = payload['bot'];
    final Map<Object?, Object?> raw =
        nested is Map<Object?, Object?> ? nested : payload;
    final int botId = _readPositiveInt(raw['bot_id'] ?? raw['id']) ?? 0;
    if (botId <= 0) {
      return false;
    }
    final BotItem? existing = cur.botById(botId) ?? cur.retiredById[botId];
    final BotItem? retired = buildBotFromWorkerPayload(
      payload: payload,
      existing: existing,
      retired: true,
    );
    if (retired == null) {
      return false;
    }
    _recordRetiredWorker(retired);
    return true;
  }

  /// Applies `TOPIC_BOT(2)` `event == 'bot_woken'` push payload onto workspace state.
  bool applyWorkerWokenPush(Map<String, Object?> payload) {
    final WorkspaceState cur = snapshotState;
    final Object? nested = payload['bot'];
    final Map<Object?, Object?> raw =
        nested is Map<Object?, Object?> ? nested : payload;
    final int botId = _readPositiveInt(raw['bot_id'] ?? raw['id']) ?? 0;
    if (botId <= 0) {
      return false;
    }
    final BotItem? existing = cur.botById(botId) ?? cur.retiredById[botId];
    final BotItem? woken = buildBotFromWorkerPayload(
      payload: payload,
      existing: existing,
      retired: false,
    );
    if (woken == null) {
      return false;
    }
    final bool exists = cur.bots.any((BotItem b) => b.id == woken.id);
    final List<BotItem> nextBots = exists
        ? cur.bots.map((BotItem b) => b.id == woken.id ? woken : b).toList()
        : <BotItem>[...cur.bots, woken];
    replaceState(cur.copyWith(bots: nextBots));
    _clearRetiredWorker(
      woken.id,
      parentBotUid: woken.parentBotUid,
      parentBotId: woken.parentBotId,
    );
    return true;
  }
}
