import 'dart:io';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/widgets/chat_popovers_and_sheets.dart';
import 'package:botflow_portable/shared/widgets/chat_widgets.dart';

class _CapturingRpc implements PortableRpcClient {
  final List<({String method, Map<String, Object?> params})> calls =
      <({String method, Map<String, Object?> params})>[];

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
    int flags = 0,
  }) async {
    calls.add((method: method, params: Map<String, Object?>.from(params)));
    if (method == 'chat.conv.create') {
      return <String, Object?>{'ok': true, 'id': 980};
    }
    return <String, Object?>{'ok': true, 'msg_id': 7001, 'conv_seq': 1, 'queue_state': 'SENT'};
  }

  @override
  Future<Map<String, Object?>> callSensitive(int linkId, String method, Map<String, Object?> params) =>
      call(method, params, linkId: linkId, flags: 0x04);
}

BotItem _mkBot(int id, String name, {bool isManager = false}) => BotItem(
      id: id, projId: 1, groupId: 1, name: name, roleTitle: isManager ? '主控' : '研发',
      vendorId: 'claude', modelId: 'claude-sonnet-4-5', permMode: 'default',
      execDeviceId: 'dev-mac', bindEpoch: 1, accentColorValue: 0xFF2563EB, isManager: isManager,
    );

void main() {
  group('TC-W6-571-L1-06: Three perspectives, impersonation RPC & sidebar 0 dm_bot', () {
    test('aligns bubbles across dialog/bot/session and forwards impersonated sender_type/sender_bot_id', () async {
      final BotItem mgr = _mkBot(10, '总监Bot', isManager: true);
      final BotItem devA = _mkBot(11, '核心研发');
      final BotItem devB = _mkBot(12, '便携研发');
      const ConversationItem dmHuman = ConversationItem(id: 10, projId: 1, title: '总监Bot', isGroup: false, memberBotIds: <int>[10]);
      const ConversationItem dmBot = ConversationItem(id: 200, projId: 1, title: '总监Bot ↔ 核心研发', isGroup: false, memberBotIds: <int>[10, 11]);
      const ConversationItem group = ConversationItem(id: 300, projId: 1, title: 'W6 协作群', isGroup: true, memberBotIds: <int>[10, 11, 12]);

      const ChatMessage humanMsg = ChatMessage(
        convId: 10, convSeq: 1, msgId: 1, clientMsgId: 'h1', senderName: '我', isUser: true, content: '开工', createdAtMs: 1000,
      );
      const ChatMessage mgrReply = ChatMessage(
        convId: 10, convSeq: 2, msgId: 2, clientMsgId: 'b1', senderName: '总监Bot', isUser: false, senderBotId: 10, content: '收到', createdAtMs: 2000,
      );
      const ChatMessage devDmMsg = ChatMessage(
        convId: 200, convSeq: 1, msgId: 3, clientMsgId: 'b2', senderName: '核心研发', isUser: false, senderBotId: 11, content: '提审完成', createdAtMs: 3000,
      );

      // Alignment rules match Desktop bot-perspective.ts 1:1.
      expect(shouldAlignMessageRight(humanMsg, perspective: ChatPerspective.dialog, anchorBotId: 10, conv: dmHuman), isTrue);
      expect(shouldAlignMessageRight(mgrReply, perspective: ChatPerspective.dialog, anchorBotId: 10, conv: dmHuman), isFalse);
      expect(shouldAlignMessageRight(mgrReply, perspective: ChatPerspective.bot, anchorBotId: 10, conv: dmHuman), isTrue);
      expect(shouldAlignMessageRight(humanMsg, perspective: ChatPerspective.bot, anchorBotId: 10, conv: dmHuman), isFalse);
      expect(shouldAlignMessageRight(devDmMsg, perspective: ChatPerspective.session, anchorBotId: 10, conv: dmBot), isFalse);
      expect(shouldAlignMessageRight(mgrReply, perspective: ChatPerspective.session, anchorBotId: 10, conv: dmBot), isTrue);

      // Impersonation resolver & RPC payload never allow 'system'.
      final ({int? senderBotId, String? senderType}) impDm = resolveImpersonationSender(
        perspective: ChatPerspective.session, conv: dmBot, anchorBot: mgr,
      );
      expect(impDm.senderType, 'bot');
      expect(impDm.senderBotId, 10);
      final ({int? senderBotId, String? senderType}) impHuman = resolveImpersonationSender(
        perspective: ChatPerspective.dialog, conv: dmHuman, anchorBot: mgr,
      );
      expect(impHuman.senderType, isNull);

      final Map<String, Object?> forgedSystem = buildChatMsgSendParams(
        convId: 200, text: 'hi', clientMsgId: 'c1', deliveryMode: 'auto', senderType: 'system', senderBotId: 10,
      );
      expect(forgedSystem.containsKey('sender_type'), isFalse);

      // ChatNotifier.sendMessage forwards sender_type/sender_bot_id cleanly.
      final _CapturingRpc rpc = _CapturingRpc();
      final ChatNotifier chat = ChatNotifier(const ChatState.empty(), rpc: rpc);
      await chat.sendMessage(
        convId: 200, text: '以总监视角同步', senderType: impDm.senderType, senderBotId: impDm.senderBotId,
      );
      expect(rpc.calls, hasLength(1));
      expect(rpc.calls.first.method, 'chat.msg.send');
      expect(rpc.calls.first.params['sender_type'], 'bot');
      expect(rpc.calls.first.params['sender_bot_id'], 10);

      // listBotOwnedConvs scopes by anchorBot (excludes unrelated peer convs).
      final WorkspaceState ws = WorkspaceState(
        projects: const <ProjectItem>[], groups: const <BotGroupItem>[],
        bots: <BotItem>[mgr, devA, devB],
        conversations: const <ConversationItem>[
          dmHuman, dmBot, group,
          ConversationItem(id: 201, projId: 1, title: '核心研发 ↔ 便携研发', isGroup: false, memberBotIds: <int>[11, 12]),
        ],
        selectedProjectId: 1, selectedBotId: 10, selectedConvId: 10,
      );
      final List<ConversationItem> mgrConvs = listBotOwnedConvs(ws, 1, mgr.id);
      expect(mgrConvs.map((ConversationItem c) => c.id), containsAll(<int>[10, 200, 300]));
      expect(mgrConvs.map((ConversationItem c) => c.id), isNot(contains(201)));
    });

    testWidgets('ChatPerspectivePopover filters by anchorBot, creates peer dm_bot, and reflects perspective', (WidgetTester tester) async {
      final _CapturingRpc rpc = _CapturingRpc();
      final BotItem mgr = _mkBot(10, '总监Bot', isManager: true);
      final BotItem devA = _mkBot(11, '核心研发');
      final WorkspaceNotifier ws = WorkspaceNotifier(
        WorkspaceState(
          projects: const <ProjectItem>[], groups: const <BotGroupItem>[],
          bots: <BotItem>[mgr, devA],
          conversations: const <ConversationItem>[
            ConversationItem(id: 10, projId: 1, title: '总监Bot', isGroup: false, memberBotIds: <int>[10]),
          ],
          selectedProjectId: 1, selectedBotId: 10, selectedConvId: 10,
        ),
        rpc: rpc,
      );
      ConversationItem? selected;

      await tester.pumpWidget(
        ProviderScope(
          overrides: <Override>[workspaceProvider.overrideWith((Ref ref) => ws)],
          child: MaterialApp(
            home: Scaffold(
              body: Column(children: <Widget>[
                ChatHeaderBar(bot: mgr, convId: 10),
                Expanded(
                  child: ChatPerspectivePopover(
                    activeConvId: 10,
                    onSelectConversation: (ConversationItem c) => selected = c,
                  ),
                ),
              ]),
            ),
          ),
        ),
      );

      await tester.tap(
        find.descendant(
          of: find.byKey(const Key('perspective_segmented_btn')),
          matching: find.text('Bot'),
        ),
      );
      await tester.pump();
      expect(ws.snapshotState.perspective, ChatPerspective.bot);
      expect(find.byTooltip('视角与会话切换（Bot 视角）'), findsOneWidget);

      // Start peer dm_bot via `+ 发起单聊`.
      await tester.tap(find.byKey(const Key('popover_new_dm_btn')));
      await tester.pumpAndSettle();
      await tester.tap(find.byKey(const Key('popover_peer_dm_11')));
      await tester.pumpAndSettle();

      expect(selected, isNotNull);
      expect(selected!.id, 980);
      expect(isBotToBotConv(selected), isTrue);
      expect(ws.snapshotState.perspective, ChatPerspective.session);
    });

    test('enforces sidebar 0 dm_bot invariant and P1-4 line budgets', () {
      final String phoneSidebar = File('lib/layouts/phone/phone_bots_tab.dart').readAsStringSync();
      expect(phoneSidebar.contains('c.isGroup && !c.dissolved'), isTrue);
      expect(phoneSidebar.contains('dm_bot'), isFalse);

      final int chatStateLines = File('lib/shared/state/chat_state.dart').readAsLinesSync().length;
      final int helperLines = File('lib/shared/state/bot_perspective_helper.dart').readAsLinesSync().length;
      expect(chatStateLines, lessThanOrEqualTo(800));
      expect(helperLines, lessThanOrEqualTo(800));
    });
  });
}
