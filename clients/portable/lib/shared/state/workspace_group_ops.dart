import '../proto/gen/rpc.gen.dart';
import '../proto/primary_connector.dart';
import 'workspace_state.dart';

/// Bot group CRUD, Bot deletion, and Bot private memory operations for [WorkspaceNotifier].
extension WorkspaceGroupAndMemoryOps on WorkspaceNotifier {
  /// Creates or renames a Bot group via `chat.group.upsert(5904)`.
  Future<BotGroupItem?> upsertBotGroup({
    required int projId,
    int? groupId,
    required String name,
  }) async {
    final String trimmed = name.trim();
    if (trimmed.isEmpty) {
      return null;
    }
    int resolvedId = groupId ?? nextLocalGroupId();
    final PortableRpcClient? rpc = rpcClient;
    if (rpc != null) {
      try {
        final Map<String, Object?> resp = await rpc.call(
          'chat.group.upsert',
          <String, Object?>{
            'proj_id': projId,
            if (groupId != null && groupId > 0) 'id': groupId,
            'name': trimmed,
          },
          linkId: BfRpcIds.chatGroupUpsert,
        );
        if (resp['ok'] == false || resp.containsKey('error_code')) {
          return null;
        }
        final Object? rawId = resp['id'] ?? resp['group_id'];
        if (rawId is int && rawId > 0) {
          resolvedId = rawId;
        }
      } on Object {
        return null;
      }
    }
    final WorkspaceState cur = snapshotState;
    final int existingIdx =
        cur.groups.indexWhere((BotGroupItem g) => g.id == resolvedId);
    final BotGroupItem item = existingIdx >= 0
        ? BotGroupItem(
            id: resolvedId,
            projId: cur.groups[existingIdx].projId,
            name: trimmed,
            sortOrder: cur.groups[existingIdx].sortOrder,
          )
        : BotGroupItem(
            id: resolvedId,
            projId: projId,
            name: trimmed,
            sortOrder: cur.groups.length + 1,
          );
    final List<BotGroupItem> nextGroups = existingIdx >= 0
        ? <BotGroupItem>[
            for (int i = 0; i < cur.groups.length; i++)
              i == existingIdx ? item : cur.groups[i],
          ]
        : <BotGroupItem>[...cur.groups, item];
    replaceState(cur.copyWith(groups: nextGroups));
    return item;
  }

  /// Deletes a Bot group via `chat.group.delete(5905)` and moves its bots to default (0).
  Future<bool> deleteBotGroup(int groupId) async {
    final PortableRpcClient? rpc = rpcClient;
    if (rpc != null) {
      try {
        final Map<String, Object?> resp = await rpc.call(
          'chat.group.delete',
          <String, Object?>{'id': groupId, 'group_id': groupId},
          linkId: BfRpcIds.chatGroupDelete,
        );
        if (resp['ok'] == false || resp.containsKey('error_code')) {
          return false;
        }
      } on Object {
        return false;
      }
    }
    final WorkspaceState cur = snapshotState;
    replaceState(
      cur.copyWith(
        groups: cur.groups.where((BotGroupItem g) => g.id != groupId).toList(),
        bots: cur.bots
            .map(
              (BotItem b) => b.groupId == groupId ? b.copyWith(groupId: 0) : b,
            )
            .toList(),
      ),
    );
    return true;
  }

  /// Deletes a non-manager Bot via `chat.bot.delete(5901)`.
  Future<bool> deleteBot(int botId) async {
    final WorkspaceState cur = snapshotState;
    final BotItem? target = cur.botById(botId);
    if (target == null || target.isManager) {
      return false;
    }
    final PortableRpcClient? rpc = rpcClient;
    if (rpc != null) {
      try {
        final Map<String, Object?> resp = await rpc.call(
          'chat.bot.delete',
          <String, Object?>{'id': botId, 'bot_id': botId},
          linkId: BfRpcIds.chatBotDelete,
        );
        if (resp['ok'] == false || resp.containsKey('error_code')) {
          return false;
        }
      } on Object {
        return false;
      }
    }
    final List<BotItem> nextBots =
        cur.bots.where((BotItem b) => b.id != botId).toList();
    final List<ConversationItem> nextConvs = cur.conversations
        .where((ConversationItem c) => !(c.id == botId && !c.isGroup))
        .toList();
    final int nextSelectedBot = cur.selectedBotId == botId
        ? (nextBots.isNotEmpty ? nextBots.first.id : 0)
        : cur.selectedBotId;
    replaceState(
      cur.copyWith(
        bots: nextBots,
        conversations: nextConvs,
        selectedBotId: nextSelectedBot,
        selectedConvId: cur.selectedConvId == botId ? nextSelectedBot : null,
      ),
    );
    return true;
  }

  Future<String?> loadBotMemory(int botId) async {
    final WorkspaceState cur = snapshotState;
    final BotItem? local = cur.botById(botId);
    final PortableRpcClient? rpc = rpcClient;
    if (rpc == null) {
      return local?.memorySummary;
    }
    final Map<String, Object?> resp = await rpc.call(
      'chat.mem.get',
      <String, Object?>{'scope': 'bot', 'bot_id': botId},
      linkId: BfRpcIds.chatMemGet,
    );
    if (resp['ok'] == false || resp.containsKey('error_code')) {
      return local?.memorySummary;
    }
    final Object? raw = resp['content'];
    if (raw is String) {
      replaceState(
        cur.copyWith(
          bots: cur.bots
              .map(
                (BotItem b) =>
                    b.id == botId ? b.copyWith(memorySummary: raw) : b,
              )
              .toList(),
        ),
      );
      return raw;
    }
    return local?.memorySummary;
  }

  /// Saves Bot private memory via `chat.mem.set(5916)` enforcing <= 4000 Unicode code points.
  Future<String?> saveBotMemory({
    required int botId,
    required String content,
  }) async {
    final int codePoints = content.runes.length;
    if (codePoints > WorkspaceNotifier.maxMemoryCodePoints) {
      return '私有记忆超出上限（$codePoints / ${WorkspaceNotifier.maxMemoryCodePoints} 码点）';
    }
    final PortableRpcClient? rpc = rpcClient;
    if (rpc != null) {
      final Map<String, Object?> resp = await rpc.call(
        'chat.mem.set',
        <String, Object?>{
          'scope': 'bot',
          'bot_id': botId,
          'content': content,
        },
        linkId: BfRpcIds.chatMemSet,
      );
      if (resp['ok'] == false || resp.containsKey('error_code')) {
        return '保存私有记忆失败，请稍后重试';
      }
    }
    final WorkspaceState cur = snapshotState;
    replaceState(
      cur.copyWith(
        bots: cur.bots
            .map(
              (BotItem b) =>
                  b.id == botId ? b.copyWith(memorySummary: content) : b,
            )
            .toList(),
      ),
    );
    return null;
  }
}
