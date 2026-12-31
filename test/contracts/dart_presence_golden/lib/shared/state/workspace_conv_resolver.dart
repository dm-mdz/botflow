import '../proto/gen/rpc.gen.dart';
import '../proto/primary_connector.dart';
import 'workspace_state.dart';

bool _isConvEligibleForBot(ConversationItem c, int botId) =>
    c.memberBotIds.isEmpty || c.memberBotIds.contains(botId);

bool _hasRpcError(Map<String, Object?> resp) {
  if (resp['ok'] == false) {
    return true;
  }
  final Object? code = resp['error_code'];
  if (code == null || code == 0 || code == '' || code == '0') {
    return false;
  }
  return true;
}

/// Resolves the authoritative 1-Bot-1-Session human DM `conv_id` for [bot]
/// if already known via `bot.dmConvId` or synced `chat.conv.list`.
/// Never cross-matches a conversation explicitly owned by another bot.
int? findDirectConvIdForBotInState(WorkspaceState state, BotItem bot) {
  final List<ConversationItem> projDirect = state.conversations
      .where((ConversationItem c) => c.projId == bot.projId && c.isHumanDirect)
      .toList();
  if (bot.dmConvId != null && bot.dmConvId! > 0) {
    final ConversationItem? byDm = state.conversationById(bot.dmConvId!);
    if (byDm != null && byDm.isHumanDirect) {
      return bot.dmConvId!;
    }
    if (byDm == null && projDirect.isEmpty) {
      return bot.dmConvId!;
    }
  }
  for (final ConversationItem c in projDirect) {
    if (c.memberBotIds.contains(bot.id)) {
      return c.id;
    }
  }
  for (final ConversationItem c in state.conversations) {
    if (c.isHumanDirect && c.memberBotIds.contains(bot.id)) {
      return c.id;
    }
  }
  final String needle = bot.name.trim().toLowerCase();
  if (needle.isNotEmpty) {
    for (final ConversationItem c in projDirect) {
      if (!_isConvEligibleForBot(c, bot.id)) {
        continue;
      }
      final String title = c.title.trim().toLowerCase();
      if (title == needle || title.contains(needle)) {
        return c.id;
      }
    }
  }
  return null;
}

/// Synchronous best-effort direct `conv_id` resolver aligned 1:1 with Desktop
/// `chatStore.resolveDirectConvId` (`bot.dmConvId` -> member match -> eligible title match -> eligible single-direct fallback -> `bot.id`).
int resolveDirectConvIdInState(WorkspaceState state, BotItem bot) {
  final int? matched = findDirectConvIdForBotInState(state, bot);
  if (matched != null && matched > 0) {
    return matched;
  }
  final List<ConversationItem> projDirect = state.conversations
      .where((ConversationItem c) => c.projId == bot.projId && c.isHumanDirect)
      .toList();
  if (projDirect.length == 1 &&
      _isConvEligibleForBot(projDirect.first, bot.id)) {
    return projDirect.first.id;
  }
  final ConversationItem? atBotId = state.conversationById(bot.id);
  if (atBotId != null && !atBotId.isHumanDirect) {
    return 0;
  }
  return bot.id;
}

/// Resolves the [BotItem] owning a conversation (handling `bot.id != conv.id`).
BotItem? botForConversationIdInState(WorkspaceState state, int convId) {
  final ConversationItem? conv = state.conversationById(convId);
  if (conv?.primaryBotId != null) {
    final BotItem? fromMember =
        state.botById(conv!.primaryBotId!) ?? state.retiredById[conv.primaryBotId!];
    if (fromMember != null) {
      return fromMember;
    }
  }
  for (final BotItem b in state.bots) {
    if (b.dmConvId == convId) {
      return b;
    }
  }
  for (final BotItem b in state.retiredById.values) {
    if (b.dmConvId == convId) {
      return b;
    }
  }
  return state.botById(convId) ?? state.retiredById[convId];
}

/// Parses raw `chat.conv.list` item payloads into [ConversationItem]s.
List<ConversationItem> parseConversationListItems(
  List<Object?> rawItems, {
  required int fallbackProjId,
}) {
  final List<ConversationItem> fetched = <ConversationItem>[];
  for (final Object? entry in rawItems) {
    if (entry is! Map<Object?, Object?>) continue;
    final int id = (entry['id'] as num?)?.toInt() ??
        (entry['conv_id'] as num?)?.toInt() ??
        0;
    if (id <= 0) continue;
    final String kind = (entry['kind'] ?? 'dm_human').toString();
    final bool isGroup = kind.toLowerCase().contains('group');
    final List<int> members = <int>[];
    final Object? rawMembers = entry['member_bot_ids'] ?? entry['bots'];
    if (rawMembers is List<Object?>) {
      for (final Object? m in rawMembers) {
        final int mid = m is num ? m.toInt() : (int.tryParse('$m') ?? 0);
        if (mid > 0) members.add(mid);
      }
    }
    fetched.add(
      ConversationItem(
        id: id,
        projId: (entry['proj_id'] as num?)?.toInt() ?? fallbackProjId,
        title: (entry['title'] ?? '会话 #$id').toString(),
        isGroup: isGroup,
        kind: kind,
        memberBotIds: members,
        dissolved: entry['dissolved'] == true,
      ),
    );
  }
  return fetched;
}

void _cacheBotDmConvId(WorkspaceNotifier notifier, int botId, int convId) {
  if (convId <= 0) return;
  final WorkspaceState cur = notifier.snapshotState;
  if (cur.bots.any((BotItem b) => b.id == botId && b.dmConvId != convId)) {
    notifier.replaceState(
      cur.copyWith(
        bots: cur.bots
            .map((BotItem b) => b.id == botId ? b.copyWith(dmConvId: convId) : b)
            .toList(),
      ),
    );
  }
}

/// Resolves the bot's real active `dm_human` `conv_id` via cached `dmConvId` /
/// `chat.conv.list(5906)` / idempotent `chat.conv.create(5907)` with per-bot
/// in-flight dedup and strict list-success guard to prevent duplicate convs.
Future<int> resolveOrEnsureDirectConvIdForNotifier(
  WorkspaceNotifier notifier,
  BotItem bot, {
  required Map<int, Future<int>> inFlight,
}) async {
  final WorkspaceState cur = notifier.snapshotState;
  final BotItem liveBot =
      cur.botById(bot.id) ?? cur.retiredById[bot.id] ?? bot;
  final int? cached = cur.findDirectConvIdForBot(liveBot);
  if (cached != null && cached > 0) {
    return cached;
  }

  final PortableRpcClient? rpc = notifier.rpcClient;
  if (rpc == null) {
    return cur.resolveDirectConvId(liveBot);
  }

  final Future<int>? existing = inFlight[liveBot.id];
  if (existing != null) {
    return existing;
  }

  final Future<int> pending = _resolveDirectConvViaRpc(notifier, rpc, liveBot);
  inFlight[liveBot.id] = pending;
  try {
    return await pending;
  } finally {
    if (identical(inFlight[liveBot.id], pending)) {
      inFlight.remove(liveBot.id);
    }
  }
}

Future<int> _resolveDirectConvViaRpc(
  WorkspaceNotifier notifier,
  PortableRpcClient rpc,
  BotItem liveBot,
) async {
  bool listSucceeded = false;
  Object? listError;
  StackTrace? listStack;

  // 1. Refresh authoritative project conversations via `chat.conv.list(5906)`.
  try {
    final Map<String, Object?> listResp = await rpc.call(
      'chat.conv.list',
      <String, Object?>{'proj_id': liveBot.projId},
      linkId: BfRpcIds.chatConvList,
    );
    final Object? rawItems = listResp['items'] ?? listResp['convs'];
    if (!_hasRpcError(listResp) && rawItems is List<Object?>) {
      listSucceeded = true;
      final List<ConversationItem> fetched = parseConversationListItems(
        rawItems,
        fallbackProjId: liveBot.projId,
      );
      final WorkspaceState cur = notifier.snapshotState;
      final List<ConversationItem> mergedConvs = <ConversationItem>[
        ...cur.conversations
            .where((ConversationItem c) => c.projId != liveBot.projId),
        ...fetched,
      ];
      notifier.replaceState(cur.copyWith(conversations: mergedConvs));
      final int? afterList =
          notifier.snapshotState.findDirectConvIdForBot(liveBot);
      if (afterList != null && afterList > 0) {
        _cacheBotDmConvId(notifier, liveBot.id, afterList);
        return afterList;
      }
    } else {
      listError = StateError(
        'chat.conv.list failed for proj ${liveBot.projId}: '
        '${listResp['error'] ?? listResp['error_code'] ?? 'invalid response'}',
      );
    }
  } on Object catch (err, st) {
    listError = err;
    listStack = st;
  }

  // Only allow `chat.conv.create` when `chat.conv.list` authoritatively succeeded.
  if (!listSucceeded) {
    if (listError != null && listStack != null) {
      Error.throwWithStackTrace(listError, listStack);
    }
    throw listError ??
        StateError('chat.conv.list failed for bot ${liveBot.id}');
  }

  // 2. Ensure 1-Bot-1-Session `dm_human` conversation via `chat.conv.create(5907)`
  // ONLY after `5906 chat.conv.list` (Primary self-heal) still has no strict `dm_human`.
  try {
    final Map<String, Object?> createResp = await rpc.call(
      'chat.conv.create',
      <String, Object?>{
        'proj_id': liveBot.projId,
        'kind': 'dm_human',
        'title': liveBot.name.trim().isNotEmpty
            ? liveBot.name.trim()
            : 'Bot #${liveBot.id}',
        'bots': <int>[liveBot.id],
        'member_bot_ids': <int>[liveBot.id],
      },
      linkId: BfRpcIds.chatConvCreate,
    );
    if (!_hasRpcError(createResp)) {
      final int ensuredId = (createResp['id'] as num?)?.toInt() ??
          (createResp['conv_id'] as num?)?.toInt() ??
          0;
      if (ensuredId > 0) {
        final ConversationItem ensuredConv = ConversationItem(
          id: ensuredId,
          projId: liveBot.projId,
          title: liveBot.name,
          isGroup: false,
          kind: 'dm_human',
          memberBotIds: <int>[liveBot.id],
        );
        final WorkspaceState cur = notifier.snapshotState;
        final bool exists =
            cur.conversations.any((ConversationItem c) => c.id == ensuredId);
        final List<ConversationItem> nextConvs = exists
            ? cur.conversations
                .map((ConversationItem c) =>
                    c.id == ensuredId ? ensuredConv : c)
                .toList()
            : <ConversationItem>[...cur.conversations, ensuredConv];
        notifier.replaceState(cur.copyWith(conversations: nextConvs));
        _cacheBotDmConvId(notifier, liveBot.id, ensuredId);
        return ensuredId;
      }
    }
  } on Object {
    // Throw below; never silently fall back to dm_bot or unverified bot.id.
  }

  final int? verified = notifier.snapshotState.findDirectConvIdForBot(liveBot);
  if (verified != null && verified > 0) {
    return verified;
  }
  throw StateError('chat.conv.create failed to ensure dm_human for bot ${liveBot.id}');
}

/// Conversation CRUD helpers for [WorkspaceNotifier].
extension WorkspaceConvCrudOps on WorkspaceNotifier {
  Future<ConversationItem?> createConversation({
    required int projId,
    required String title,
    required bool isGroup,
    required List<int> memberBotIds,
  }) async {
    final String trimmed = title.trim();
    if (trimmed.isEmpty || memberBotIds.isEmpty) {
      return null;
    }
    int convId = nextLocalConvId();
    final PortableRpcClient? rpc = rpcClient;
    if (rpc != null) {
      final Map<String, Object?> resp = await rpc.call(
        'chat.conv.create',
        <String, Object?>{
          'proj_id': projId,
          'kind': isGroup ? 'named_group' : 'dm',
          'title': trimmed,
          'bots': memberBotIds,
        },
        linkId: BfRpcIds.chatConvCreate,
      );
      if (resp['ok'] == false) {
        return null;
      }
      final Object? rawConvId = resp['id'] ?? resp['conv_id'];
      if (rawConvId is int && rawConvId > 0) {
        convId = rawConvId;
      }
    }
    final ConversationItem conv = ConversationItem(
      id: convId,
      projId: projId,
      title: trimmed,
      isGroup: isGroup,
      memberBotIds: List<int>.unmodifiable(memberBotIds),
    );
    final WorkspaceState cur = snapshotState;
    replaceState(
      cur.copyWith(
        conversations: <ConversationItem>[...cur.conversations, conv],
        selectedConvId: convId,
      ),
    );
    return conv;
  }

  Future<bool> updateConversation({
    required int convId,
    String? title,
    List<int>? memberBotIds,
  }) async {
    final PortableRpcClient? rpc = rpcClient;
    if (rpc != null) {
      final Map<String, Object?> resp = await rpc.call(
        'chat.conv.update',
        <String, Object?>{
          'id': convId,
          if (title != null) 'title': title.trim(),
          if (memberBotIds != null) 'bots': memberBotIds,
        },
        linkId: BfRpcIds.chatConvUpdate,
      );
      if (resp['ok'] == false) {
        return false;
      }
    }
    final WorkspaceState cur = snapshotState;
    replaceState(
      cur.copyWith(
        conversations: cur.conversations
            .map(
              (ConversationItem c) => c.id == convId
                  ? c.copyWith(
                      title: title?.trim().isNotEmpty == true
                          ? title!.trim()
                          : null,
                      memberBotIds: memberBotIds,
                    )
                  : c,
            )
            .toList(),
      ),
    );
    return true;
  }

  Future<bool> dissolveConversation(int convId) async {
    final PortableRpcClient? rpc = rpcClient;
    if (rpc != null) {
      final Map<String, Object?> resp = await rpc.call(
        'chat.conv.dissolve',
        <String, Object?>{'id': convId},
        linkId: BfRpcIds.chatConvDissolve,
      );
      if (resp['ok'] == false) {
        return false;
      }
    }
    final WorkspaceState cur = snapshotState;
    replaceState(
      cur.copyWith(
        conversations: cur.conversations
            .map(
              (ConversationItem c) =>
                  c.id == convId ? c.copyWith(dissolved: true) : c,
            )
            .toList(),
      ),
    );
    return true;
  }
}
