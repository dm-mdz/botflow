// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_fullscreen_chat_view.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/gen/wire.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/proto/primary_connector_helpers.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/cluster_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';
import 'package:botflow_portable/shared/widgets/chat_composer_bar.dart';
import 'package:botflow_portable/shared/widgets/phone_composer_chrome.dart';

class _QueueTrioMockRpc implements PortableRpcClient {
  _QueueTrioMockRpc();

  Map<String, Object?>? promoteResp;
  Map<String, Object?>? sendResp;
  List<Map<String, Object?>>? convListItems;
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    calls.add(<String, Object?>{'method': method, 'params': params, 'linkId': linkId});
    if (method == 'chat.msg.promote') {
      return promoteResp ??
          <String, Object?>{
            'ok': true,
            'conv_id': params['conv_id'],
            'msg_id': params['msg_id'],
            'action': 'steered',
            'turn_id': 77,
            'queue_state': 'DISPATCHED',
          };
    }
    if (method == 'chat.msg.send') {
      return sendResp ??
          <String, Object?>{
            'ok': true,
            'msg_id': 500,
            'conv_seq': 15,
            'actual_delivery_mode': 'interrupted',
            'turn_id': 88,
          };
    }
    if (method == 'chat.conv.list') {
      return <String, Object?>{
        'ok': true,
        'items': convListItems ?? <Object?>[],
      };
    }
    if (method == 'chat.msg.history') {
      return <String, Object?>{'ok': true, 'has_more': false, 'items': <Object?>[]};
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
  test('BF-661: messagesFor & BotTimeline exclude QUEUED; msg_requeued rolls DISPATCHED back to QUEUED', () {
    final ChatNotifier notifier = ChatNotifier(const ChatState.empty());
    notifier.upsertMessage(
      const ChatMessage(
        convId: 10,
        convSeq: 1,
        msgId: 101,
        clientMsgId: 'c1',
        senderName: '我',
        isUser: true,
        content: '排队消息A',
        createdAtMs: 1000,
        queueState: 'QUEUED',
      ),
    );
    expect(notifier.state.messagesFor(10), isEmpty);
    expect(notifier.state.queuedFor(10).length, equals(1));
    expect(
      buildUnifiedBotTimelineFromMap(notifier.state.messagesByConv),
      isEmpty,
    );

    // Server dispatches msg 101 -> appears in timeline, removed from pending bar.
    notifier.applyMessagePush(<String, Object?>{
      'event': 'msg_dispatched',
      'conv_id': 10,
      'fed_msg_ids': <int>[101],
      'fed_turn_id': 42,
      'fed_turn_uid': 'turn_42',
    });
    expect(notifier.state.messagesFor(10).length, equals(1));
    expect(notifier.state.queuedFor(10), isEmpty);

    // Server rolls back via msg_requeued -> bypasses monotonic lock, restores QUEUED!
    notifier.applyMessagePush(<String, Object?>{
      'event': 'msg_requeued',
      'conv_id': 10,
      'msg_ids': <int>[101],
      'queue_state': 'QUEUED',
    });
    expect(notifier.state.messagesFor(10), isEmpty);
    expect(notifier.state.queuedFor(10).length, equals(1));
    expect(notifier.state.queuedFor(10).first.msgId, equals(101));
  });

  test('BF-674 & BF-675: resolveDeliveryMode supports interrupt/queue, primary_connector maps 5937, promote handles -207011 & -207003',
      () async {
    expect(resolveDeliveryMode(requestedMode: 'interrupt'), equals('interrupt'));
    expect(resolveDeliveryMode(requestedMode: 'queue'), equals('queue'));
    expect(resolvePrimaryRpcLinkId('chat.msg.promote'), equals(5937));

    final _QueueTrioMockRpc rpc = _QueueTrioMockRpc();
    final ChatNotifier chat = ChatNotifier(const ChatState.empty(), rpc: rpc);
    chat.upsertMessage(
      const ChatMessage(
        convId: 28,
        convSeq: 5,
        msgId: 1042,
        clientMsgId: 'q1',
        senderName: '我',
        isUser: true,
        content: '加急插队消息',
        createdAtMs: 2000,
        queueState: 'QUEUED',
      ),
    );
    final resOk = await chat.promoteQueuedMessage(convId: 28, msgId: 1042);
    expect(resOk.ok, isTrue);
    expect(resOk.action, equals('steered'));
    expect(chat.state.queuedFor(28), isEmpty);
    expect(chat.state.messagesFor(28).length, equals(1));

    // -207011 already_dispatched -> exact Chinese copy + silent history sync.
    rpc.promoteResp = <String, Object?>{
      'ok': false,
      'error_code': BfErrors.bfChatEAlreadyDispatched,
    };
    final resAlready = await chat.promoteQueuedMessage(convId: 28, msgId: 1043);
    expect(resAlready.ok, isFalse);
    expect(resAlready.alreadyDispatched, isTrue);
    expect(resAlready.message, equals('AI 已开始处理'));
    expect(rpc.calls.any((c) => c['method'] == 'chat.msg.history'), isTrue);

    // -207003 offline -> exact Chinese copy.
    rpc.promoteResp = <String, Object?>{
      'ok': false,
      'error_code': BfErrors.bfChatEExecOffline,
    };
    final resOff = await chat.promoteQueuedMessage(convId: 28, msgId: 1044);
    expect(resOff.ok, isFalse);
    expect(resOff.message, equals('执行设备已离线，暂不支持插队'));
  });

  testWidgets('BF-674 Opt A Redline: ChatComposerActionButtons renders dual pure-icon cornerDownLeft + arrowUp with ZERO text',
      (WidgetTester tester) async {
    int queueTaps = 0;
    int interruptTaps = 0;
    await tester.pumpWidget(
      MaterialApp(
        home: Scaffold(
          body: ChatComposerActionButtons(
            isBusy: true,
            isCrossConvBusy: true,
            hasDraftInput: true,
            supportsSteer: true,
            isDark: false,
            compactMobile: true,
            onStopTurn: () {},
            onSubmitPrimary: () {},
            onSubmitQueue: () => queueTaps += 1,
            onSubmitInterrupt: () => interruptTaps += 1,
          ),
        ),
      ),
    );
    expect(find.byKey(const Key('composer_queue_btn')), findsOneWidget);
    expect(find.byKey(const Key('composer_send_btn')), findsOneWidget);
    // Iron Rule #0: ZERO Text widgets inside ChatComposerActionButtons.
    expect(
      find.descendant(
        of: find.byType(ChatComposerActionButtons),
        matching: find.byType(Text),
      ),
      findsNothing,
    );
    await tester.tap(find.byKey(const Key('composer_queue_btn')));
    await tester.tap(find.byKey(const Key('composer_send_btn')));
    expect(queueTaps, equals(1));
    expect(interruptTaps, equals(1));
  });

  testWidgets('Addendum #40207: current-conv busy + draft renders BOTH cornerDownLeft (queue) & arrowUp (steer), cross-conv busy renders BOTH, busy + empty renders red stop',
      (WidgetTester tester) async {
    // 1. Current conv busy (isBusy=true, isCrossConvBusy=false, hasDraftInput=true):
    int curQueueTaps = 0;
    int curPrimaryTaps = 0;
    int curInterruptTaps = 0;
    await tester.pumpWidget(
      MaterialApp(
        home: Scaffold(
          body: ChatComposerActionButtons(
            isBusy: true,
            isCrossConvBusy: false,
            hasDraftInput: true,
            supportsSteer: true,
            isDark: false,
            compactMobile: true,
            onStopTurn: () {},
            onSubmitPrimary: () => curPrimaryTaps += 1,
            onSubmitQueue: () => curQueueTaps += 1,
            onSubmitInterrupt: () => curInterruptTaps += 1,
          ),
        ),
      ),
    );
    final Finder queueBtn = find.byKey(const Key('composer_queue_btn'));
    final Finder sendBtn = find.byKey(const Key('composer_send_btn'));
    expect(queueBtn, findsOneWidget);
    expect(sendBtn, findsOneWidget);
    expect(find.byKey(const Key('composer_stop_btn')), findsNothing);
    expect(
      find.descendant(
        of: find.byType(ChatComposerActionButtons),
        matching: find.byType(Text),
      ),
      findsNothing,
    );
    expect(
      tester.widget<BfLinearIcon>(find.descendant(of: queueBtn, matching: find.byType(BfLinearIcon))).kind,
      equals(BfIconKind.cornerDownLeft),
    );
    expect(
      tester.widget<BfLinearIcon>(find.descendant(of: sendBtn, matching: find.byType(BfLinearIcon))).kind,
      equals(BfIconKind.arrowUp),
    );
    expect(
      tester.widget<Tooltip>(find.ancestor(of: queueBtn, matching: find.byType(Tooltip))).message,
      equals('本轮后排队'),
    );
    expect(
      tester.widget<Tooltip>(find.ancestor(of: sendBtn, matching: find.byType(Tooltip))).message,
      equals('立即插队发送'),
    );
    await tester.tap(queueBtn);
    await tester.tap(sendBtn);
    expect(curQueueTaps, equals(1));
    expect(curPrimaryTaps, equals(1));
    expect(curInterruptTaps, equals(0));

    // 2. Cross-conv busy only (isBusy=false, isCrossConvBusy=true, hasDraftInput=true):
    int crossQueueTaps = 0;
    int crossInterruptTaps = 0;
    await tester.pumpWidget(
      MaterialApp(
        home: Scaffold(
          body: ChatComposerActionButtons(
            isBusy: false,
            isCrossConvBusy: true,
            hasDraftInput: true,
            supportsSteer: true,
            isDark: false,
            compactMobile: true,
            onStopTurn: () {},
            onSubmitPrimary: () {},
            onSubmitQueue: () => crossQueueTaps += 1,
            onSubmitInterrupt: () => crossInterruptTaps += 1,
          ),
        ),
      ),
    );
    expect(queueBtn, findsOneWidget);
    expect(sendBtn, findsOneWidget);
    expect(find.byKey(const Key('composer_stop_btn')), findsNothing);
    await tester.tap(queueBtn);
    await tester.tap(sendBtn);
    expect(crossQueueTaps, equals(1));
    expect(crossInterruptTaps, equals(1));

    // 3. Current conv busy + empty draft (isBusy=true, hasDraftInput=false): red stop button intact.
    int stopTaps = 0;
    await tester.pumpWidget(
      MaterialApp(
        home: Scaffold(
          body: ChatComposerActionButtons(
            isBusy: true,
            isCrossConvBusy: false,
            hasDraftInput: false,
            supportsSteer: true,
            isDark: false,
            compactMobile: true,
            onStopTurn: () => stopTaps += 1,
            onSubmitPrimary: () {},
            onSubmitQueue: () {},
          ),
        ),
      ),
    );
    expect(find.byKey(const Key('composer_stop_btn')), findsOneWidget);
    expect(queueBtn, findsNothing);
    expect(sendBtn, findsNothing);
    await tester.tap(find.byKey(const Key('composer_stop_btn')));
    expect(stopTaps, equals(1));
  });

  testWidgets('Addendum #40207 E2E wiring: ChatComposerBar in current-conv busy sends delivery_mode=queue on cornerDownLeft and delivery_mode=steer on arrowUp',
      (WidgetTester tester) async {
    final _QueueTrioMockRpc rpc = _QueueTrioMockRpc();
    const BotItem bot = BotItem(
      id: 7,
      projId: 1,
      groupId: 1,
      name: '便携研发',
      roleTitle: 'Worker',
      vendorId: 'agy',
      modelId: 'gemini-4-neon-high',
      permMode: 'default',
      execDeviceId: 'dev_mac',
      bindEpoch: 1,
      accentColorValue: 0xFF007AFF,
    );
    final ProviderContainer container = ProviderContainer(
      overrides: <Override>[
        primaryConnectorProvider.overrideWithValue(rpc),
        workspaceProvider.overrideWith(
          (Ref ref) => WorkspaceNotifier(
            const WorkspaceState(
              selectedProjectId: 1,
              selectedBotId: 7,
              selectedConvId: 28,
              projects: <ProjectItem>[ProjectItem(id: 1, name: 'P', managerBotId: 7, stages: <ProjectStage>[])],
              groups: <BotGroupItem>[],
              conversations: <ConversationItem>[],
              bots: <BotItem>[bot],
            ),
            rpc: rpc,
          ),
        ),
        presenceProvider.overrideWith(
          (Ref ref) => PresenceNotifier(
            const PresenceState(
              entries: <int, BotPresenceEntry>{
                7: BotPresenceEntry(
                  botId: 7,
                  status: BotPresenceStatus.streaming,
                  presenceSeq: 1,
                  execDeviceId: 'dev_mac',
                  activeConvId: 28,
                  canStop: true,
                ),
              },
            ),
          ),
        ),
        chatProvider.overrideWith(
          (Ref ref) => ChatNotifier(const ChatState.empty(), rpc: rpc),
        ),
      ],
    );
    addTearDown(container.dispose);

    await tester.pumpWidget(
      UncontrolledProviderScope(
        container: container,
        child: const MaterialApp(
          home: Scaffold(body: ChatComposerBar(bot: bot, convId: 28, v21MobileStyle: true)),
        ),
      ),
    );
    await tester.pump();
    expect(find.byKey(const Key('composer_stop_btn')), findsOneWidget);

    await tester.enterText(find.byKey(const Key('chat_composer_input_28')), '本轮后排队测试');
    await tester.pump();
    expect(find.byKey(const Key('composer_queue_btn')), findsOneWidget);
    expect(find.byKey(const Key('composer_send_btn')), findsOneWidget);
    expect(find.byKey(const Key('composer_stop_btn')), findsNothing);

    await tester.tap(find.byKey(const Key('composer_queue_btn')));
    await tester.pumpAndSettle();
    final Map<String, Object?> queueCall = rpc.calls.lastWhere((c) => c['method'] == 'chat.msg.send');
    expect((queueCall['params']! as Map<String, Object?>)['delivery_mode'], equals('queue'));

    await tester.enterText(find.byKey(const Key('chat_composer_input_28')), '立即插队测试');
    await tester.pump();
    await tester.tap(find.byKey(const Key('composer_send_btn')));
    await tester.pumpAndSettle();
    final Map<String, Object?> steerCall = rpc.calls.lastWhere((c) => c['method'] == 'chat.msg.send');
    expect((steerCall['params']! as Map<String, Object?>)['delivery_mode'], equals('steer'));
  });

  testWidgets('BF-675: PhoneFullscreenChatView shows 插队 beside 撤回 when online, hides 插队 when exec offline',
      (WidgetTester tester) async {
    final _QueueTrioMockRpc rpc = _QueueTrioMockRpc();
    const BotItem bot = BotItem(
      id: 7,
      projId: 1,
      groupId: 1,
      name: '前端研发',
      roleTitle: 'Worker',
      vendorId: 'agy',
      modelId: 'gemini',
      permMode: 'default',
      execDeviceId: 'dev_desktop_win_01',
      bindEpoch: 1,
      accentColorValue: 0xFF007AFF,
    );
    const ConversationItem conv = ConversationItem(
      id: 28,
      projId: 1,
      title: '前端研发',
      isGroup: false,
      kind: 'dm_human',
      memberBotIds: <int>[7],
    );
    ChatState makeQueuedState() => const ChatState.empty().copyWith(
          queuedByConv: <int, List<QueuedMessage>>{
            28: const <QueuedMessage>[
              QueuedMessage(
                queueId: 'msg_1042',
                convId: 28,
                clientMsgId: 'c1',
                text: '等下看这个',
                enqueuedAtMs: 1000,
                msgId: 1042,
                convSeq: 5,
              ),
            ],
          },
        );

    Widget buildView({required bool online}) => ProviderScope(
          key: ValueKey<bool>(online),
          overrides: <Override>[
            workspaceProvider.overrideWith(
              (Ref ref) => WorkspaceNotifier(
                const WorkspaceState(
                  projects: <ProjectItem>[],
                  groups: <BotGroupItem>[],
                  bots: <BotItem>[bot],
                  conversations: <ConversationItem>[conv],
                  selectedProjectId: 1,
                  selectedBotId: 7,
                  selectedConvId: 28,
                ),
                rpc: rpc,
              ),
            ),
            clusterProvider.overrideWith(
              (Ref ref) => ClusterNotifier(
                ClusterState(
                  clusterEpoch: 1,
                  primaryDeviceId: 'dev_desktop_win_01',
                  nodes: <ClusterNode>[
                    ClusterNode(
                      deviceId: 'dev_desktop_win_01',
                      displayName: 'desktop-win-01',
                      osLabel: 'Windows',
                      nodeTier: 10,
                      formFactor: DeviceFormFactor.desktop,
                      online: online,
                      rttMs: 2,
                    ),
                  ],
                  managedByBot: const <int, Set<String>>{},
                  auditEntries: const <CrossDeviceAuditEntry>[],
                ),
                rpc: rpc,
              ),
            ),
            chatProvider.overrideWith(
              (Ref ref) => ChatNotifier(makeQueuedState(), rpc: rpc),
            ),
            presenceProvider.overrideWith(
              (Ref ref) => PresenceNotifier(const PresenceState.empty()),
            ),
          ],
          child: MaterialApp(
            home: PhoneFullscreenChatView(
              bot: bot,
              convId: 28,
              conversation: conv,
              onBack: () {},
              onTapBotSpace: () {},
              onSelectConversation: (_) {},
              onOpenStreamRemote: (_) {},
            ),
          ),
        );

    await tester.pumpWidget(buildView(online: true));
    await tester.pumpAndSettle();
    expect(find.byKey(const Key('queued_promote_btn_1042')), findsOneWidget);
    expect(find.byKey(const Key('queued_withdraw_btn_1042')), findsOneWidget);

    await tester.pumpWidget(buildView(online: false));
    await tester.pumpAndSettle();
    expect(find.byKey(const Key('queued_promote_btn_1042')), findsNothing);
    expect(find.byKey(const Key('queued_withdraw_btn_1042')), findsOneWidget);
  });

  testWidgets(
      'BF-676-MOBILE P1-1: sending on dm_bot returning DM_PERM (-100008) redirects to healed dm_human conv',
      (WidgetTester tester) async {
    final _QueueTrioMockRpc rpc = _QueueTrioMockRpc()
      ..sendResp = <String, Object?>{
        'ok': false,
        'error_code': -100008,
        'error_name': 'DM_PERM',
      }
      ..convListItems = <Map<String, Object?>>[
        <String, Object?>{
          'id': 28,
          'proj_id': 1,
          'title': '前端研发',
          'kind': 'dm_human',
          'member_bot_ids': <int>[7],
          'last_seq': 1,
        },
      ];
    const BotItem bot = BotItem(
      id: 7,
      projId: 1,
      groupId: 1,
      name: '前端研发',
      roleTitle: 'Worker',
      vendorId: 'agy',
      modelId: 'gemini',
      permMode: 'default',
      execDeviceId: 'dev_desktop_win_01',
      bindEpoch: 1,
      accentColorValue: 0xFF007AFF,
      dmConvId: 99,
    );
    const ConversationItem pollutedDmBot = ConversationItem(
      id: 99,
      projId: 1,
      title: 'Bot互聊',
      isGroup: false,
      kind: 'dm_bot',
      memberBotIds: <int>[7, 8],
    );
    ConversationItem? redirectedTo;

    await tester.pumpWidget(
      ProviderScope(
        overrides: <Override>[
          workspaceProvider.overrideWith(
            (Ref ref) => WorkspaceNotifier(
              const WorkspaceState(
                projects: <ProjectItem>[],
                groups: <BotGroupItem>[],
                bots: <BotItem>[bot],
                conversations: <ConversationItem>[pollutedDmBot],
                selectedProjectId: 1,
                selectedBotId: 7,
                selectedConvId: 99,
              ),
              rpc: rpc,
            ),
          ),
          clusterProvider.overrideWith(
            (Ref ref) => ClusterNotifier(
              const ClusterState(
                clusterEpoch: 1,
                primaryDeviceId: 'dev_desktop_win_01',
                nodes: <ClusterNode>[],
                managedByBot: <int, Set<String>>{},
                auditEntries: <CrossDeviceAuditEntry>[],
              ),
              rpc: rpc,
            ),
          ),
          chatProvider.overrideWith(
            (Ref ref) => ChatNotifier(
              const ChatState.empty().copyWith(
                draftsByConv: const <int, String>{99: 'hello dm_bot'},
              ),
              rpc: rpc,
            ),
          ),
          presenceProvider.overrideWith(
            (Ref ref) => PresenceNotifier(const PresenceState.empty()),
          ),
        ],
        child: MaterialApp(
          home: PhoneFullscreenChatView(
            bot: bot,
            convId: 99,
            conversation: pollutedDmBot,
            onBack: () {},
            onTapBotSpace: () {},
            onSelectConversation: (ConversationItem next) => redirectedTo = next,
            onOpenStreamRemote: (_) {},
          ),
        ),
      ),
    );
    await tester.pumpAndSettle();

    await tester.tap(find.byKey(const Key('composer_send_btn')));
    await tester.pumpAndSettle();

    expect(redirectedTo, isNotNull);
    expect(redirectedTo!.id, equals(28));
    expect(redirectedTo!.isHumanDirect, isTrue);
  });
}
