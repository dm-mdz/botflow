// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_me_devices_tab.dart';
import 'package:botflow_portable/shared/proto/gen/wire.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_stream_models.dart';
import 'package:botflow_portable/shared/state/cluster_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/widgets/live_phase_status_line.dart';
import 'package:botflow_portable/shared/widgets/tool_step_classifier.dart';
import 'package:botflow_portable/shared/widgets/turn_timeline_view.dart';

class _ClusterMockRpc implements PortableRpcClient {
  _ClusterMockRpc({this.failNodes = false});

  bool failNodes;
  int nodeListCalls = 0;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    if (method == 'dev.cluster.status') {
      return <String, Object?>{
        'ok': true,
        'primary_device_id': 'dev_mac',
        'local_device_id': 'dev_mac',
        'role': 'PRIMARY',
        'cluster_epoch': 3,
      };
    }
    if (method == 'dev.node.list') {
      nodeListCalls += 1;
      if (failNodes) {
        return <String, Object?>{'ok': false, 'error_code': -1};
      }
      return <String, Object?>{
        'ok': true,
        'nodes': <Object?>[
          <String, Object?>{
            'device_id': 'dev_mac',
            'name': 'primary-mac-01',
            'os': 'macOS',
            'node_tier': 10,
            'device_form_factor': 'desktop',
            'online': true,
            'rtt_ms': 2,
          },
        ],
      };
    }
    if (method == 'chat.conv.list') {
      return <String, Object?>{
        'ok': true,
        'items': <Object?>[
          <String, Object?>{
            'id': 501,
            'proj_id': 8073,
            'title': '总监·yiwei',
            'kind': 'dm_human',
            'member_bot_ids': <int>[99],
          },
        ],
      };
    }
    return <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async =>
      <String, Object?>{'ok': true};
}

void main() {
  test('BF-630-MOBILE: PowerShell & heredoc classify as terminal and suppress double-echo', () {
    const String psCmd = "Get-ChildItem -Path D:/repo | Select-String -Pattern 'dir'";
    expect(isTerminalCommandStep(psCmd), isTrue);
    expect(classifyToolStep(psCmd).category, equals(TurnToolCategory.terminal));
    expect(classifyToolStep(psCmd).badgeLabel, equals('终端'));

    const String heredocCmd = "pwsh -Command @'\nls -la\n'@";
    expect(isTerminalCommandStep(heredocCmd), isTrue);
    expect(classifyToolStep(heredocCmd).category, equals(TurnToolCategory.terminal));

    const TurnStreamSnapshot snap = TurnStreamSnapshot(
      convId: 1,
      botId: 1,
      turnId: 1,
      active: true,
      phase: 'tool_calling',
      startedAtMs: 1000,
      customPhaseLabel: "正在执行 Get-ChildItem -Path C:/work | dir",
    );
    final String phaseLabel = LivePhaseStatusLine.formatLabel(
      snapshot: snap,
      shownElapsedMs: 5000,
      hasContent: false,
      hasDetails: true,
    );
    expect(phaseLabel, equals('正在处理 · 5s · 执行终端命令'));

    const TurnToolStep dupStep = TurnToolStep(
      toolId: 't1',
      name: 'git status --short',
      status: 'done',
      detail: 'git status --short',
    );
    expect(dupStep.formattedLabel, equals('git status --short (done)'));
    expect(
      formatCompactToolStepLabel(dupStep, maxChars: 48),
      equals('[终端] git status --short (done)'),
    );
  });

  testWidgets('BF-630-MOBILE: TurnTimelineView deduplicates identical tool name and summary',
      (WidgetTester tester) async {
    await tester.pumpWidget(
      const MaterialApp(
        home: Scaffold(
          body: TurnTimelineView(
            blocks: <StreamTimelineBlock>[
              StreamTimelineBlock(
                seq: 1,
                kind: 'tool',
                name: 'git status',
                status: 'done',
                summary: 'git status',
              ),
            ],
          ),
        ),
      ),
    );
    expect(find.byType(TurnTimelineView), findsOneWidget);
  });

  test('BF-672: ClusterNotifier.refreshCluster never wipes nodes on ok=false error', () async {
    final _ClusterMockRpc rpc = _ClusterMockRpc(failNodes: false);
    final ClusterNotifier notifier = ClusterNotifier(const ClusterState.empty(), rpc: rpc);
    await notifier.refreshCluster();
    expect(notifier.state.nodes.length, equals(1));
    expect(notifier.state.lastRefreshError, isNull);

    rpc.failNodes = true;
    await notifier.refreshCluster();
    expect(notifier.state.nodes.length, equals(1));
    expect(notifier.state.nodes.first.deviceId, equals('dev_mac'));
    expect(notifier.state.lastRefreshError, isNotNull);
  });

  testWidgets('BF-672 & BF-673: PhoneMeDevicesTab auto-refreshes on mount and shows error retry banner',
      (WidgetTester tester) async {
    final _ClusterMockRpc rpc = _ClusterMockRpc(failNodes: true);
    const ClusterNode existing = ClusterNode(
      deviceId: 'dev_desktop_win_01',
      displayName: 'desktop-win-01',
      osLabel: 'Windows',
      nodeTier: 10,
      formFactor: DeviceFormFactor.desktop,
      online: true,
      rttMs: 5,
      isPrimary: true,
    );
    await tester.pumpWidget(
      ProviderScope(
        overrides: <Override>[
          clusterProvider.overrideWith(
            (Ref ref) => ClusterNotifier(
              const ClusterState(
                clusterEpoch: 1,
                primaryDeviceId: 'dev_desktop_win_01',
                nodes: <ClusterNode>[existing],
                managedByBot: <int, Set<String>>{},
                auditEntries: <CrossDeviceAuditEntry>[],
              ),
              rpc: rpc,
            ),
          ),
        ],
        child: MaterialApp(
          home: Scaffold(
            body: PhoneMeDevicesTab(
              onOpenSubpage: (String _, Widget __) {},
            ),
          ),
        ),
      ),
    );
    await tester.pumpAndSettle();
    expect(rpc.nodeListCalls, greaterThanOrEqualTo(1));
    expect(find.byKey(const Key('phone_devices_refresh_error_banner')), findsOneWidget);
    expect(find.byKey(const Key('phone_device_card_dev_desktop_win_01')), findsOneWidget);
  });

  test('BF-676-MOBILE: ConversationItem.isHumanDirect rejects dm_bot and multi-member convs; resolver calls 5906 self-heal',
      () async {
    const ConversationItem dmBot = ConversationItem(
      id: 99,
      projId: 8073,
      title: 'bot-to-bot',
      isGroup: false,
      kind: 'dm_bot',
      memberBotIds: <int>[99, 100],
    );
    expect(dmBot.isHumanDirect, isFalse);

    const BotItem yiweiMgr = BotItem(
      id: 99,
      projId: 8073,
      groupId: 1,
      name: '总监·yiwei',
      roleTitle: '总监',
      vendorId: 'agy',
      modelId: 'gemini',
      permMode: 'default',
      execDeviceId: 'dev_mac',
      bindEpoch: 1,
      accentColorValue: 0xFF007AFF,
      dmConvId: 99, // polluted pointing to dm_bot!
    );
    const WorkspaceState ws = WorkspaceState(
      projects: <ProjectItem>[],
      groups: <BotGroupItem>[],
      bots: <BotItem>[yiweiMgr],
      conversations: <ConversationItem>[dmBot],
      selectedProjectId: 8073,
      selectedBotId: 99,
    );
    expect(ws.findDirectConvIdForBot(yiweiMgr), isNull);
    expect(ws.resolveDirectConvId(yiweiMgr), equals(0));

    final _ClusterMockRpc rpc = _ClusterMockRpc();
    final WorkspaceNotifier notifier = WorkspaceNotifier(ws, rpc: rpc);
    final int healedConvId = await notifier.resolveOrEnsureDirectConvId(yiweiMgr);
    expect(healedConvId, equals(501));
  });
}
