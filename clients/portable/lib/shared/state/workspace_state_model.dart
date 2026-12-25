import 'workspace_conv_resolver.dart';
import 'workspace_models.dart';

/// Workspace state synced 100% from primary device RPC/M2 push (zero local business prefs).
class WorkspaceState {
  const WorkspaceState({
    required this.projects,
    required this.groups,
    required this.bots,
    required this.selectedProjectId,
    required this.selectedBotId,
    this.conversations = const <ConversationItem>[],
    this.selectedConvId,
    this.perspective = ChatPerspective.dialog,
    this.collapsedGroupIds = const <int>{},
    this.retiredByParentUid = const <String, List<BotItem>>{},
    this.retiredById = const <int, BotItem>{},
    this.workerQuotaMax,
  });

  const WorkspaceState.empty()
      : this(
          projects: const <ProjectItem>[],
          groups: const <BotGroupItem>[],
          bots: const <BotItem>[],
          selectedProjectId: 0,
          selectedBotId: 0,
        );

  final List<ProjectItem> projects;
  final List<BotGroupItem> groups;
  final List<BotItem> bots;
  final int selectedProjectId;
  final int selectedBotId;
  final List<ConversationItem> conversations;
  final int? selectedConvId;
  final ChatPerspective perspective;
  final Set<int> collapsedGroupIds;
  final Map<String, List<BotItem>> retiredByParentUid;
  final Map<int, BotItem> retiredById;
  final int? workerQuotaMax;

  ProjectItem? get activeProject {
    for (final ProjectItem p in projects) {
      if (p.id == selectedProjectId) {
        return p;
      }
    }
    return projects.isEmpty ? null : projects.first;
  }

  BotItem? get activeBot {
    for (final BotItem b in bots) {
      if (b.id == selectedBotId) {
        return b;
      }
    }
    return botsForActiveProject.isEmpty ? null : botsForActiveProject.first;
  }

  BotItem? get activeManagerBot {
    final ProjectItem? proj = activeProject;
    if (proj != null) {
      final BotItem? explicit = botById(proj.managerBotId);
      if (explicit != null) {
        return explicit;
      }
    }
    for (final BotItem b in botsForActiveProject) {
      if (b.isManager) {
        return b;
      }
    }
    return activeBot;
  }

  List<BotGroupItem> get groupsForActiveProject {
    final List<BotGroupItem> list = groups
        .where((BotGroupItem g) => g.projId == selectedProjectId)
        .toList()
      ..sort(
        (BotGroupItem a, BotGroupItem b) => a.sortOrder.compareTo(b.sortOrder),
      );
    return list;
  }

  List<BotItem> get botsForActiveProject {
    return bots
        .where((BotItem b) => b.projId == selectedProjectId && !b.hidden)
        .toList();
  }

  List<ConversationItem> get conversationsForActiveProject {
    return conversations
        .where((ConversationItem c) => c.projId == selectedProjectId)
        .toList();
  }

  List<ConversationItem> get groupConversationsForActiveProject {
    return conversations
        .where(
          (ConversationItem c) =>
              c.projId == selectedProjectId && c.isGroup && !c.dissolved,
        )
        .toList();
  }

  ConversationItem? conversationById(int convId) {
    for (final ConversationItem c in conversations) {
      if (c.id == convId) {
        return c;
      }
    }
    return null;
  }

  ConversationItem? get activeConversation {
    final int target = selectedConvId ?? selectedBotId;
    return conversationById(target);
  }

  BotItem? botById(int botId) {
    for (final BotItem b in bots) {
      if (b.id == botId) {
        return b;
      }
    }
    return null;
  }

  /// Resolves the authoritative 1-Bot-1-Session human DM `conv_id` for [bot]
  /// if already known via `bot.dmConvId` or synced `chat.conv.list`.
  int? findDirectConvIdForBot(BotItem bot) =>
      findDirectConvIdForBotInState(this, bot);

  /// Synchronous best-effort direct `conv_id` resolver aligned 1:1 with Desktop
  /// `chatStore.resolveDirectConvId`.
  int resolveDirectConvId(BotItem bot) => resolveDirectConvIdInState(this, bot);

  /// Resolves the [BotItem] owning a conversation (handling `bot.id != conv.id`).
  BotItem? botForConversationId(int convId) =>
      botForConversationIdInState(this, convId);

  WorkspaceState copyWith({
    List<ProjectItem>? projects,
    List<BotGroupItem>? groups,
    List<BotItem>? bots,
    int? selectedProjectId,
    int? selectedBotId,
    List<ConversationItem>? conversations,
    int? selectedConvId,
    ChatPerspective? perspective,
    Set<int>? collapsedGroupIds,
    Map<String, List<BotItem>>? retiredByParentUid,
    Map<int, BotItem>? retiredById,
    int? workerQuotaMax,
  }) {
    return WorkspaceState(
      projects: projects ?? this.projects,
      groups: groups ?? this.groups,
      bots: bots ?? this.bots,
      selectedProjectId: selectedProjectId ?? this.selectedProjectId,
      selectedBotId: selectedBotId ?? this.selectedBotId,
      conversations: conversations ?? this.conversations,
      selectedConvId: selectedConvId ?? this.selectedConvId,
      perspective: perspective ?? this.perspective,
      collapsedGroupIds: collapsedGroupIds ?? this.collapsedGroupIds,
      retiredByParentUid: retiredByParentUid ?? this.retiredByParentUid,
      retiredById: retiredById ?? this.retiredById,
      workerQuotaMax: workerQuotaMax ?? this.workerQuotaMax,
    );
  }
}
