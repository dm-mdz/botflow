import 'package:botflow_portable/layouts/phone/phone_muse_space.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';
import 'package:botflow_portable/shared/widgets/chat_composer_bar.dart';
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'support/test_fixtures.dart';

class _Bf486SpyRpc implements PortableRpcClient {
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
    int timeoutMs = 8000,
  }) async {
    calls.add(<String, Object?>{
      'method': method,
      'linkId': linkId,
      'params': Map<String, Object?>.from(params),
    });
    return <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) =>
      call(method, params, linkId: linkId);
}

BotItem _bot({required int id, required String vendorId}) {
  return BotItem(
    id: id,
    projId: 1,
    groupId: 10,
    name: 'Bot-$vendorId',
    roleTitle: 'Dev',
    vendorId: vendorId,
    modelId: vendorId == 'gemini' ? 'gemini-2.5-pro' : 'claude-sonnet-4-6',
    permMode: 'workspace',
    isManager: false,
    execDeviceId: 'dev-mac-1',
    bindEpoch: 1,
    accentColorValue: 0xFF3B82F6,
  );
}

void main() {
  group('BF-486 / BF-622: Zero fake queue dock, solid direct-send composer & minimal offline strip', () {
    testWidgets('busy composer renders direct send without fake queue buttons on 375x812 light & dark', (WidgetTester tester) async {
      final _Bf486SpyRpc rpc = _Bf486SpyRpc();
      final BotItem agyBot = _bot(id: 487, vendorId: 'agy');
      final BotItem geminiBot = _bot(id: 488, vendorId: 'gemini');
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(rpcClient: rpc),
      );
      addTearDown(container.dispose);

      container.read(presenceProvider.notifier).applyPushJson(<String, Object?>{
        'bot_id': 487,
        'state_name': 'STREAMING',
        'presence_seq': 1,
      });
      container.read(presenceProvider.notifier).applyPushJson(<String, Object?>{
        'bot_id': 488,
        'state_name': 'STREAMING',
        'presence_seq': 1,
      });

      tester.view.physicalSize = const Size(375, 812);
      tester.view.devicePixelRatio = 1.0;
      addTearDown(tester.view.reset);

      for (final (BotItem bot, int convId, bool dark) in <(BotItem, int, bool)>[
        (agyBot, 4870, false),
        (geminiBot, 4880, true),
      ]) {
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(dark ? Brightness.dark : Brightness.light),
              home: Scaffold(
                body: ChatComposerBar(bot: bot, convId: convId, v21MobileStyle: true),
              ),
            ),
          ),
        );
        await tester.enterText(
          find.byKey(Key('chat_composer_input_$convId')),
          '直接透传消息',
        );
        await tester.pumpAndSettle();
        expect(find.byKey(const Key('composer_send_btn')), findsOneWidget);
        expect(find.byKey(const Key('composer_queue_btn')), findsOneWidget);
        expect(find.text('排队'), findsNothing);
        expect(find.text('排队发送'), findsNothing);
        expect(tester.takeException(), isNull);
      }
    });

    testWidgets('PhoneFullscreenChatView shows minimal offline pending strip and withdraws via 5921', (WidgetTester tester) async {
      final _Bf486SpyRpc rpc = _Bf486SpyRpc();
      final BotItem bot = _bot(id: 486, vendorId: 'claude');
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(rpcClient: rpc),
      );
      addTearDown(container.dispose);

      container.read(chatProvider.notifier).applyMessagePush(<String, Object?>{
        'event': 'msg_created',
        'msg_id': 801,
        'conv_id': 4860,
        'conv_seq': 1,
        'sender_type': 'human',
        'client_msg_id': 'offline_801',
        'body_text': '离线待发消息',
        'queue_state': 'QUEUED',
        'created_ms': 2001,
      });

      tester.view.physicalSize = const Size(390, 844);
      tester.view.devicePixelRatio = 1.0;
      addTearDown(tester.view.reset);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            theme: buildBotFlowTheme(Brightness.light),
            home: PhoneFullscreenChatView(
              bot: bot,
              convId: 4860,
              onBack: () {},
              onTapBotSpace: () {},
              onSelectConversation: (_) {},
              onOpenStreamRemote: (_) {},
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();

      expect(find.byKey(const Key('phone_offline_pending_strip')), findsOneWidget);
      expect(find.textContaining('执行机离线 · 1 条待发消息'), findsOneWidget);

      await tester.tap(find.byKey(const Key('offline_pending_withdraw_btn')));
      await tester.pumpAndSettle();

      expect(
        rpc.calls.any(
          (Map<String, Object?> c) =>
              c['method'] == 'chat.msg.withdraw' &&
              c['linkId'] == BfRpcIds.chatMsgWithdraw,
        ),
        isTrue,
      );
      expect(find.byKey(const Key('phone_offline_pending_strip')), findsNothing);
    });
  });
}
