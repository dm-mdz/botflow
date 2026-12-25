import 'dart:typed_data';

import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/media/attachment_transfer.dart';
import 'package:botflow_portable/shared/media/remote_media_controller.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/gen/wire.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/account_state.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/cluster_state.dart';
import 'package:botflow_portable/shared/state/files_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/todos_tasks_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';

/// Test-only RPC client used exclusively inside `clients/portable/test/` widget tests.
class TestPortableRpcClient implements PortableRpcClient {
  int _seqCounter = 100;
  int _vaultCounter = 100;
  int _entityCounter = 400;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    final int resolved = linkId ?? PrimaryConnector.resolveLinkId(method);
    if (resolved == BfRpcIds.chatMsgSend) {
      return <String, Object?>{'ok': true, 'conv_seq': ++_seqCounter};
    }
    if (resolved == BfRpcIds.botExecDeviceSwitch) {
      final int expected = (params['expected_bind_epoch'] as int?) ?? 1;
      return <String, Object?>{'ok': true, 'bind_epoch': expected + 1};
    }
    if (resolved == BfRpcIds.toolAttachmentSave) {
      final String name =
          (params['file_name'] ?? params['name'] ?? 'attachment.bin').toString();
      final String mime =
          (params['mime_type'] ?? params['mime'] ?? 'application/octet-stream')
              .toString();
      final String sha = (params['sha256'] ?? '').toString();
      final int size = (params['size_bytes'] as num?)?.toInt() ?? 0;
      final String id = 'att_${++_seqCounter}';
      return <String, Object?>{
        'ok': true,
        'attachment_id': id,
        'path':
            '/data/attachments/${sha.isNotEmpty ? sha.substring(0, sha.length > 8 ? 8 : sha.length) : id}_$name',
        'sha256': sha,
        'name': name,
        'mime_type': mime,
        'size_bytes': size,
      };
    }
    if (resolved == BfRpcIds.chatBotCreate) {
      return <String, Object?>{'ok': true, 'id': ++_entityCounter};
    }
    if (resolved == BfRpcIds.chatConvCreate) {
      return <String, Object?>{'ok': true, 'id': 900 + (++_entityCounter)};
    }
    if (resolved == BfRpcIds.chatProjCreate) {
      return <String, Object?>{
        'ok': true,
        'id': ++_entityCounter,
        'manager_bot_id': ++_entityCounter,
      };
    }
    if (resolved == BfRpcIds.taskCreate) {
      return <String, Object?>{
        'id': ++_entityCounter,
        'status': 'TODO',
      };
    }
    if (resolved == BfRpcIds.taskScheduleUpsert) {
      return <String, Object?>{'id': ++_entityCounter};
    }
    if (resolved == BfRpcIds.chatSlashExec) {
      return <String, Object?>{
        'ok': true,
        'message': '已执行 ${params['cmd'] ?? ''}',
      };
    }
    return <String, Object?>{'ok': true, 'link_id': resolved};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async {
    return <String, Object?>{
      'ok': true,
      'link_id': linkId,
      'flags': DmFrameFlags.dmFrameFSensitive,
      'vault_id': 'v_${++_vaultCounter}',
    };
  }
}

class TestMediaSocketTransport implements MediaSocketTransport {
  bool _closed = false;

  @override
  bool get isClosed => _closed;

  @override
  Future<void> sendFrame(Uint8List frameBytes) async {}

  @override
  Future<void> sendKillAndCloseBounded({
    Duration timeout = const Duration(milliseconds: 50),
  }) async {
    _closed = true;
  }
}

class TestBlobChannelTransport implements BlobChannelTransport {
  @override
  Future<Map<String, Object?>> sendUploadInit({
    required int subtype,
    required String sha256Hex,
    required int sizeBytes,
    required String mimeType,
    required String fileName,
  }) async {
    return <String, Object?>{
      'dedup_hit': false,
      'upload_id': 'up_$sha256Hex',
    };
  }

  @override
  Future<void> sendUploadChunk({
    required int subtype,
    required String uploadId,
    required int chunkIndex,
    required Uint8List data,
  }) async {}

  @override
  Future<String> sendUploadCommit({
    required int commitSubtype,
    required int ackSubtype,
    required String uploadId,
    required String sha256Hex,
  }) async {
    return 'att_$sha256Hex';
  }

  @override
  Stream<Uint8List> requestAttachmentChunks({
    required int reqSubtype,
    required int chunkSubtype,
    required String attachmentId,
  }) async* {}
}

/// Builds Riverpod `ProviderScope(overrides: ...)` pre-populated with deterministic
/// UI test fixtures (strictly for tests; never imported by production `lib/`).
List<Override> buildTestFixtureOverrides({
  PortableRpcClient? rpcClient,
  List<Override> extra = const <Override>[],
}) {
  final PortableRpcClient rpc = rpcClient ?? TestPortableRpcClient();
  return <Override>[
    primaryConnectorProvider.overrideWithValue(rpc),
    mediaSocketFactoryProvider.overrideWithValue(
      (String _) => TestMediaSocketTransport(),
    ),
    blobChannelTransportProvider.overrideWithValue(TestBlobChannelTransport()),
    workspaceProvider.overrideWith(
      (Ref ref) => WorkspaceNotifier(
        buildInitialWorkspaceState(),
        rpc: ref.watch(primaryConnectorProvider),
        catalogVendorsReader: () => ref.read(liveCatalogVendorsProvider),
      ),
    ),
    accountProvider.overrideWith(
      (Ref ref) => AccountNotifier(
        buildInitialAccountState(),
        rpc: ref.watch(primaryConnectorProvider),
      ),
    ),
    presenceProvider.overrideWith(
      (Ref ref) => PresenceNotifier(buildInitialPresenceState()),
    ),
    chatProvider.overrideWith(
      (Ref ref) => ChatNotifier(
        buildInitialChatState(),
        rpc: ref.watch(primaryConnectorProvider),
      ),
    ),
    clusterProvider.overrideWith(
      (Ref ref) => ClusterNotifier(
        buildInitialClusterState(),
        rpc: ref.watch(primaryConnectorProvider),
      ),
    ),
    todosTasksProvider.overrideWith(
      (Ref ref) => TodosTasksNotifier(
        buildInitialTodosTasksState(),
        rpc: ref.watch(primaryConnectorProvider),
      ),
    ),
    filesProvider.overrideWith(
      (Ref ref) => FilesNotifier(buildInitialFilesState()),
    ),
    ...extra,
  ];
}

WorkspaceState buildInitialWorkspaceState() {
  return const WorkspaceState(
    selectedProjectId: 1,
    selectedBotId: 101,
    selectedConvId: 101,
    projects: <ProjectItem>[
      ProjectItem(
        id: 1,
        name: 'BotFlow 三期工程',
        managerBotId: 101,
        stages: <ProjectStage>[
          ProjectStage(id: 's1', title: '契约与核心库', completed: true),
          ProjectStage(id: 's2', title: '多端协同与远控', completed: true),
          ProjectStage(id: 's3', title: '6 OS 真机验收', completed: false),
        ],
      ),
      ProjectItem(
        id: 2,
        name: '多机自动化发布流水线',
        managerBotId: 201,
        stages: <ProjectStage>[
          ProjectStage(id: 's4', title: '构建清单强门禁', completed: true),
          ProjectStage(id: 's5', title: '离线验证脚本', completed: false),
        ],
      ),
    ],
    groups: <BotGroupItem>[
      BotGroupItem(id: 1, projId: 1, name: '核心研发组', sortOrder: 1),
      BotGroupItem(id: 2, projId: 1, name: '测试与验收组', sortOrder: 2),
      BotGroupItem(id: 3, projId: 2, name: '发布值守组', sortOrder: 1),
    ],
    conversations: <ConversationItem>[
      ConversationItem(
        id: 101,
        projId: 1,
        title: '架构师 Bot',
        isGroup: false,
        memberBotIds: <int>[101],
        lastSnippet: '当前主运行设备为 MacBook-Pro (M4)（epoch #3）',
      ),
      ConversationItem(
        id: 102,
        projId: 1,
        title: '客户端工程师 Bot',
        isGroup: false,
        memberBotIds: <int>[102],
        lastSnippet: '正在验证平板三栏外接键鼠快捷键与 H.264 解码策略',
      ),
      ConversationItem(
        id: 103,
        projId: 1,
        title: '质检门禁 Bot',
        isGroup: false,
        memberBotIds: <int>[103],
        lastSnippet: '静态门禁 14 项待回归复核',
      ),
      ConversationItem(
        id: 901,
        projId: 1,
        title: '三期联调专项群',
        isGroup: true,
        memberBotIds: <int>[101, 102, 103],
        lastSnippet: '架构师 Bot：请同步移动与桌面端对账进度',
      ),
      ConversationItem(
        id: 201,
        projId: 2,
        title: '发布指挥 Bot',
        isGroup: false,
        memberBotIds: <int>[201],
        lastSnippet: '6 OS 打包清单已就绪',
      ),
    ],
    bots: <BotItem>[
      BotItem(
        id: 101,
        projId: 1,
        groupId: 1,
        name: '架构师 Bot',
        roleTitle: '主控协调 · 管理 Bot',
        vendorId: 'claude',
        modelId: 'claude-sonnet-4-5',
        permMode: 'default',
        execDeviceId: 'dev-mac-m4',
        bindEpoch: 3,
        accentColorValue: 0xFF2563EB,
        avatarJson:
            '{"shape":"cloud","color":"#4D8DFF","eyes":"classic","accessories":["cap","vest"]}',
        isManager: true,
        pinned: true,
        handoffSummary: '已完成双分区设备协议同步，待验收远控急停链路。',
        memorySummary: '严格遵循极简架构，便携端作为远程控制端协作。',
        extraDirs: <String>['/workspace/shared-specs'],
      ),
      BotItem(
        id: 102,
        projId: 1,
        groupId: 1,
        name: '客户端工程师 Bot',
        roleTitle: '跨端 UI 与协议',
        vendorId: 'gemini',
        modelId: 'gemini-2.5-pro',
        permMode: 'autoEdit',
        execDeviceId: 'dev-win-50',
        bindEpoch: 2,
        accentColorValue: 0xFF0D9488,
        avatarJson:
            '{"shape":"drop","color":"#12B5A5","eyes":"sparkle","accessories":["beanie"]}',
        memorySummary: '已启用音频输入能力位（cap_audio=true）。',
      ),
      BotItem(
        id: 103,
        projId: 1,
        groupId: 2,
        name: '质检门禁 Bot',
        roleTitle: '自动化回归与审计',
        vendorId: 'codex',
        modelId: 'gpt-5-codex',
        permMode: 'default',
        execDeviceId: 'dev-linux-srv',
        bindEpoch: 1,
        accentColorValue: 0xFFD97706,
        avatarJson:
            '{"shape":"soft_triangle","color":"#E7B416","eyes":"round","accessories":["vest"]}',
      ),
      BotItem(
        id: 201,
        projId: 2,
        groupId: 3,
        name: '发布指挥 Bot',
        roleTitle: '6 OS 打包验证',
        vendorId: 'agy',
        modelId: 'gemini-2.5-pro',
        permMode: 'default',
        execDeviceId: 'dev-mac-m4',
        bindEpoch: 1,
        accentColorValue: 0xFF7C3AED,
        avatarJson:
            '{"shape":"round","color":"#C462E8","eyes":"smile","accessories":["beret"]}',
        isManager: true,
      ),
    ],
  );
}

PresenceState buildInitialPresenceState() {
  return const PresenceState(
    entries: <int, BotPresenceEntry>{
      101: BotPresenceEntry(
        botId: 101,
        status: BotPresenceStatus.idle,
        presenceSeq: 12,
        execDeviceId: 'dev-mac-m4',
        canStop: false,
      ),
      102: BotPresenceEntry(
        botId: 102,
        status: BotPresenceStatus.streaming,
        presenceSeq: 18,
        execDeviceId: 'dev-win-50',
        activeTurnId: 'turn-102-8',
        activeConvId: 102,
        canStop: true,
      ),
      103: BotPresenceEntry(
        botId: 103,
        status: BotPresenceStatus.idle,
        presenceSeq: 5,
        execDeviceId: 'dev-linux-srv',
      ),
      201: BotPresenceEntry(
        botId: 201,
        status: BotPresenceStatus.idle,
        presenceSeq: 3,
        execDeviceId: 'dev-mac-m4',
      ),
    },
  );
}

ChatState buildInitialChatState() {
  return const ChatState(
    activeConvId: 101,
    messagesByConv: <int, List<ChatMessage>>{
      101: <ChatMessage>[
        ChatMessage(
          convId: 101,
          convSeq: 1,
          clientMsgId: 'seed_101_1',
          senderName: '我',
          isUser: true,
          content: '请汇报当前集群在线电脑和双分区设备绑定状态。',
          createdAtMs: 1733390000000,
        ),
        ChatMessage(
          convId: 101,
          convSeq: 2,
          clientMsgId: 'seed_101_2',
          senderName: '架构师 Bot',
          isUser: false,
          content:
              '### 集群绑定汇报\n\n当前主运行设备为 **MacBook-Pro (M4)**（epoch #3），已纳管 3 台在线电脑；手机与平板控制端已自动过滤隐藏。\n\n| 设备 | 角色 | 状态 |\n| --- | --- | --- |\n| MacBook-Pro (M4) | 核心主设备 | 在线 |\n| Win11-Workstation | 计算节点 | 在线 |\n\n```dart\nfinal tier = RoleTier.portableCtrl; // 1\n```',
          createdAtMs: 1733390005000,
          replyToSeq: 1,
          thinkingSummary: '已同步在线状态与集群节点列表',
          processSteps: <String>[
            'dev.node.list → 4 台电脑在线',
            'bot.managed_devices.list → 校验纳管清单完成',
          ],
          appStreamCard: ChatAppStreamData(
            kind: 'desktop',
            deviceId: 'dev-win-50',
            deviceName: 'Win11-Workstation (.5)',
            heading: '需要操作',
            statusText: '点击下方按钮直接接管远程电脑画面',
            urlOrDetail: 'Win11-Workstation · 远程桌面就绪',
            isLive: true,
            needsAction: true,
          ),
        ),
      ],
      102: <ChatMessage>[
        ChatMessage(
          convId: 102,
          convSeq: 1,
          clientMsgId: 'seed_102_1',
          senderName: '客户端工程师 Bot',
          isUser: false,
          content: '正在验证平板三栏外接键鼠快捷键与 H.264 硬件解码降级策略。',
          createdAtMs: 1733390100000,
          isStreaming: true,
        ),
      ],
      901: <ChatMessage>[
        ChatMessage(
          convId: 901,
          convSeq: 1,
          clientMsgId: 'seed_901_1',
          senderName: '架构师 Bot',
          isUser: false,
          content: '三期联调专项群已就绪，请各位同步毛绒形象、指挥板与 Markdown 渲染验证结果。',
          createdAtMs: 1733390200000,
        ),
      ],
    },
    queuedByConv: <int, List<QueuedMessage>>{
      102: <QueuedMessage>[
        QueuedMessage(
          queueId: 'q_seed_1',
          convId: 102,
          clientMsgId: 'seed_q_102_1',
          text: '完成后同步一份附件校验测试结果。',
          enqueuedAtMs: 1733390120000,
        ),
      ],
    },
    draftsByConv: <int, String>{},
    usageByConv: <int, ContextUsage>{
      101: ContextUsage(
        usedTokens: 42000,
        windowSize: 200000,
        ttftMs: 410,
        tokensPerSec: 68.5,
        lastTurnDurationMs: 2400,
        cacheHitRatio: 0.72,
      ),
      102: ContextUsage(
        usedTokens: 128000,
        windowSize: 1048576,
        ttftMs: 320,
        tokensPerSec: 92.0,
        lastTurnDurationMs: 1850,
        cacheHitRatio: 0.64,
      ),
    },
    compactionsByConv: <int, List<CompactionMarker>>{
      101: <CompactionMarker>[
        CompactionMarker(
          afterConvSeq: 1,
          summary: '已自动压缩更早轮次上下文，保留核心设计决策',
          savedTokens: 18400,
        ),
      ],
    },
  );
}

ClusterState buildInitialClusterState() {
  return const ClusterState(
    clusterEpoch: 7,
    primaryDeviceId: 'dev-mac-m4',
    nodes: <ClusterNode>[
      ClusterNode(
        deviceId: 'dev-mac-m4',
        displayName: 'MacBook-Pro (M4)',
        osLabel: 'macOS arm64',
        nodeTier: 20,
        formFactor: DeviceFormFactor.desktop,
        online: true,
        rttMs: 1,
        isPrimary: true,
        harnessCaps: <String, HarnessCapEntry>{
          'claude': HarnessCapEntry(enabled: true, version: 'v1.2.0'),
          'gemini': HarnessCapEntry(enabled: true, version: 'v0.9.4'),
          'agy': HarnessCapEntry(enabled: true, version: 'v2.1.0'),
        },
      ),
      ClusterNode(
        deviceId: 'dev-win-50',
        displayName: 'Win11-Workstation (.5)',
        osLabel: 'Windows x64',
        nodeTier: 20,
        formFactor: DeviceFormFactor.desktop,
        online: true,
        rttMs: 3,
        harnessCaps: <String, HarnessCapEntry>{
          'claude': HarnessCapEntry(enabled: true, version: 'v1.2.0'),
          'gemini': HarnessCapEntry(enabled: true, version: 'v0.9.4'),
        },
      ),
      ClusterNode(
        deviceId: 'dev-linux-srv',
        displayName: 'Linux-BuildSrv (无界面)',
        osLabel: 'Linux x64',
        nodeTier: 30,
        formFactor: DeviceFormFactor.desktop,
        online: true,
        rttMs: 18,
        headless: true,
        allowDesktopTakeover: false,
        harnessCaps: <String, HarnessCapEntry>{
          'claude': HarnessCapEntry(enabled: true, version: 'v1.2.0'),
          'codex': HarnessCapEntry(enabled: true, version: 'v0.6.2'),
        },
      ),
      ClusterNode(
        deviceId: 'dev-win-mini',
        displayName: 'Office-Win-Mini',
        osLabel: 'Windows x64',
        nodeTier: 10,
        formFactor: DeviceFormFactor.desktop,
        online: true,
        rttMs: 6,
        harnessCaps: <String, HarnessCapEntry>{},
      ),
      ClusterNode(
        deviceId: 'dev-iphone-ctrl',
        displayName: 'iPhone 16 Pro',
        osLabel: 'iOS',
        nodeTier: RoleTier.portableCtrl,
        formFactor: DeviceFormFactor.phone,
        online: true,
        rttMs: 8,
      ),
      ClusterNode(
        deviceId: 'dev-ipad-ctrl',
        displayName: 'iPad Pro 13"',
        osLabel: 'iPadOS',
        nodeTier: RoleTier.portableCtrl,
        formFactor: DeviceFormFactor.tablet,
        online: true,
        rttMs: 4,
      ),
    ],
    managedByBot: <int, Set<String>>{
      101: <String>{'dev-mac-m4', 'dev-win-50', 'dev-win-mini'},
      102: <String>{'dev-win-50', 'dev-mac-m4'},
      103: <String>{'dev-linux-srv'},
      201: <String>{'dev-mac-m4'},
    },
    auditEntries: <CrossDeviceAuditEntry>[
      CrossDeviceAuditEntry(
        id: 1,
        botId: 101,
        targetDeviceId: 'dev-win-50',
        actionSummary: 'dev.tool.exec · 校验远程目录状态',
        createdAtLabel: '2 分钟前',
      ),
      CrossDeviceAuditEntry(
        id: 2,
        botId: 101,
        targetDeviceId: 'dev-win-mini',
        actionSummary: 'dev.tool.exec · 收集构建日志（无 harness 纳管机）',
        createdAtLabel: '8 分钟前',
      ),
    ],
  );
}

TodosTasksState buildInitialTodosTasksState() {
  return const TodosTasksState(
    todos: <ApprovalTodoItem>[
      ApprovalTodoItem(
        todoId: 'todo-101',
        projId: 1,
        convId: 101,
        botName: '架构师 Bot',
        kind: 'tool_exec',
        title: '在 Win11-Workstation 运行单元测试',
        detail: '目标命令：flutter test（受工作区只读外沙箱约束）',
        createdAtLabel: '1 分钟前',
      ),
      ApprovalTodoItem(
        todoId: 'todo-102',
        projId: 1,
        convId: 101,
        botName: '客户端工程师 Bot',
        kind: 'takeover',
        title: '请求人工接管 Win11-Workstation 桌面完成登录确认',
        detail: '需人工处理弹窗验证，完成后点击「我完成了」立即急停并交还。',
        createdAtLabel: '刚刚',
        targetDeviceId: 'dev-win-50',
      ),
      ApprovalTodoItem(
        todoId: 'todo-103',
        projId: 1,
        convId: 101,
        botName: '质检门禁 Bot',
        kind: 'tool_exec',
        title: '清理过期构建缓存目录（高危命令）',
        detail: '命中高危规则，禁止「总是允许」，仅支持单次确认或拒绝。',
        createdAtLabel: '3 分钟前',
        isHighRisk: true,
      ),
    ],
    tasks: <PortableTaskItem>[
      PortableTaskItem(
        id: 1,
        projId: 1,
        title: '便携端双形态断点适配与单测验证',
        assigneeBot: '客户端工程师 Bot',
        status: PortableTaskStatus.inProgress,
      ),
      PortableTaskItem(
        id: 2,
        projId: 1,
        title: '等待 Win11 远控登录人工接管',
        assigneeBot: '架构师 Bot',
        status: PortableTaskStatus.blocked,
      ),
      PortableTaskItem(
        id: 3,
        projId: 1,
        title: '静态架构门禁 14 项全检',
        assigneeBot: '质检门禁 Bot',
        status: PortableTaskStatus.done,
      ),
    ],
    decisions: <PendingDecisionItem>[
      PendingDecisionItem(
        id: 'dec-1',
        projId: 1,
        title: '确认便携端毛绒头像烘焙尺寸档位',
        prompt: '低内存机型是否默认使用 160px 标准档，仅在捏脸预览启用 256px 高清档？',
        options: <String>['A. 双档自适应（推荐）', 'B. 全部 256px'],
        botName: '架构师 Bot',
      ),
    ],
    schedules: <PortableScheduleItem>[
      PortableScheduleItem(
        id: 1,
        name: '每日构建与架构巡检',
        cronExpr: '0 9 * * 1-5',
        botName: '质检门禁 Bot',
        enabled: true,
      ),
    ],
    vaultItems: <VaultMetadataItem>[
      VaultMetadataItem(
        id: 'v1',
        label: '内网 Gitea 发布令牌',
        scope: '全局项目',
        updatedAtLabel: '昨天',
      ),
    ],
    usageBuckets: <UsageBucketSummary>[
      UsageBucketSummary(
        vendorLabel: 'Claude Code',
        todayCostUsd: 2.85,
        dailyBudgetUsd: 20.0,
        inputTokens: 320000,
        outputTokens: 64000,
      ),
      UsageBucketSummary(
        vendorLabel: 'Gemini CLI',
        todayCostUsd: 0.72,
        dailyBudgetUsd: 15.0,
        inputTokens: 410000,
        outputTokens: 52000,
      ),
    ],
    usageTrendByRange: <String, List<UsageTrendPoint>>{
      '1d': <UsageTrendPoint>[
        UsageTrendPoint(label: '08:00', tokens: 120000, costUsd: 0.42),
        UsageTrendPoint(label: '12:00', tokens: 240000, costUsd: 0.96),
        UsageTrendPoint(label: '16:00', tokens: 310000, costUsd: 1.35),
        UsageTrendPoint(label: '20:00', tokens: 176000, costUsd: 0.84),
      ],
      '7d': <UsageTrendPoint>[
        UsageTrendPoint(label: '周一', tokens: 520000, costUsd: 1.85),
        UsageTrendPoint(label: '周二', tokens: 780000, costUsd: 2.90),
        UsageTrendPoint(label: '周三', tokens: 640000, costUsd: 2.20),
        UsageTrendPoint(label: '周四', tokens: 910000, costUsd: 3.40),
        UsageTrendPoint(label: '周五', tokens: 846000, costUsd: 3.57),
      ],
      '30d': <UsageTrendPoint>[
        UsageTrendPoint(label: 'W1', tokens: 3100000, costUsd: 11.4),
        UsageTrendPoint(label: 'W2', tokens: 4250000, costUsd: 15.2),
        UsageTrendPoint(label: 'W3', tokens: 3820000, costUsd: 13.8),
        UsageTrendPoint(label: 'W4', tokens: 4680000, costUsd: 16.9),
      ],
    },
  );
}

FilesState buildInitialFilesState() {
  return const FilesState(
    items: <LibraryAttachment>[
      LibraryAttachment(
        id: 'att-1',
        projId: 1,
        botId: 101,
        fileName: 'architecture-overview.png',
        mimeType: 'image/png',
        sizeBytes: 1843200,
        sha256Hex: 'a1b2c3d4e5f6',
        createdAtLabel: '10 分钟前',
        imageWidthPx: 3840,
      ),
      LibraryAttachment(
        id: 'att-2',
        projId: 1,
        botId: 102,
        fileName: 'portable-verification-log.md',
        mimeType: 'text/markdown',
        sizeBytes: 42800,
        sha256Hex: 'f6e5d4c3b2a1',
        createdAtLabel: '25 分钟前',
      ),
      LibraryAttachment(
        id: 'att-3',
        projId: 1,
        botId: 101,
        fileName: 'build-bundle-report.zip',
        mimeType: 'application/zip',
        sizeBytes: 12582912,
        sha256Hex: '998877665544',
        createdAtLabel: '1 小时前',
      ),
    ],
  );
}

AccountState buildInitialAccountState() {
  return const AccountState(
    accountName: 'demo_user',
    avatarJson:
        '{"kind":"plush","shape":"cloud","color":"#F97316","eyes":"smile"}',
    enrolled: true,
    primaryHost: '192.0.2.10',
    primaryPort: WireChannels.ctrlPort,
    lanPeers: <LanDiscoveredPeer>[
      LanDiscoveredPeer(
        deviceName: 'MacBook-Pro (M4)',
        host: '192.0.2.10',
        port: WireChannels.ctrlPort,
        accountHint: 'demo_user',
        spkiFingerprint: 'aa:bb:cc:dd:ee:ff',
      ),
      LanDiscoveredPeer(
        deviceName: 'Win11-Workstation (.5)',
        host: '192.0.2.5',
        port: WireChannels.ctrlPort,
        accountHint: 'demo_user',
        spkiFingerprint: '11:22:33:44:55:66',
      ),
    ],
    quotaBuckets: <QuotaBucketItem>[
      QuotaBucketItem(
        vendorId: 'claude',
        vendorLabel: 'Claude Code',
        windowLabel: '5h',
        usedRatio: 0.34,
        remainingLabel: '剩余 66%',
        resetLabel: '2:18 后重置',
      ),
      QuotaBucketItem(
        vendorId: 'gemini',
        vendorLabel: 'Gemini CLI',
        windowLabel: '7d',
        usedRatio: 0.18,
        remainingLabel: '剩余 82%',
        resetLabel: '周二 14:12 重置',
      ),
      QuotaBucketItem(
        vendorId: 'codex',
        vendorLabel: 'OpenAI Codex',
        windowLabel: '7d',
        usedRatio: 0.52,
        remainingLabel: '剩余 48%',
        resetLabel: '周五 09:00 重置',
      ),
    ],
  );
}

/// Pumps finite UI transition frames (routes, popovers, drawers, sheets) without
/// timing out on continuous working-state avatar animations (`busy` / `thinking`).
extension PortablePumpUiFramesX on WidgetTester {
  Future<void> pumpUiFrames() async {
    await pump();
    await pump(const Duration(milliseconds: 250));
    await pump(const Duration(milliseconds: 350));
  }
}
