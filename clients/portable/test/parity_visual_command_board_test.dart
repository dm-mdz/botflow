// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/plat/qr_scanner_channel.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/gen/wire.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/widgets/account_avatar.dart';
import 'package:botflow_portable/shared/widgets/command_board_cards.dart';
import 'package:botflow_portable/shared/widgets/drawer_subpages.dart';
import 'package:botflow_portable/shared/widgets/enroll_screen.dart';
import 'package:botflow_portable/shared/widgets/group_chat_widgets.dart';
import 'package:botflow_portable/shared/widgets/plush_avatar.dart';
import 'package:botflow_portable/shared/widgets/plush_compositor.dart';
import 'package:botflow_portable/shared/widgets/plush_editor_sheet.dart';
import 'package:botflow_portable/shared/widgets/remote_desktop_canvas.dart';

import 'support/test_fixtures.dart';

class _SpyParityRpc implements PortableRpcClient {
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];
  final List<Map<String, Object?>> sensitiveCalls = <Map<String, Object?>>[];

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    calls.add(<String, Object?>{
      'method': method,
      'params': params,
      'linkId': linkId,
    });
    if (method == 'chat.bot.create') {
      return <String, Object?>{'ok': true, 'bot_id': 555};
    }
    if (method == 'chat.conv.create') {
      return <String, Object?>{'ok': true, 'conv_id': 955};
    }
    if (method == 'task.create') {
      return <String, Object?>{'ok': true, 'task_id': 88};
    }
    if (method == 'task.schedule.upsert') {
      return <String, Object?>{'ok': true, 'schedule_id': 77};
    }
    return <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async {
    sensitiveCalls.add(<String, Object?>{
      'linkId': linkId,
      'method': method,
      'params': params,
      'flags': DmFrameFlags.dmFrameFSensitive,
    });
    return <String, Object?>{'ok': true, 'node_name': 'peer.ts.net', 'ip': '100.64.0.9'};
  }
}

void main() {
  testWidgets(
    'PlushLook parses avatarJson, PlushAvatar pokes with transient bubble & zero idle timers, PlushEditorSheet calls chat.bot.create(5899)',
    (WidgetTester tester) async {
      // Only 2 eye styles ('sparkle' default & 'smile'); legacy 'classic'/'round' normalize to 'sparkle'.
      expect(PlushLook.allEyes, equals(const <String>['sparkle', 'smile']));
      expect(const PlushLook(shape: 'cloud', color: '#4D8DFF').eyes, equals('sparkle'));
      for (final PlushLook preset in PlushLook.rolePresets.values) {
        expect(PlushLook.allEyes, contains(preset.eyes));
      }
      final PlushLook? legacyClassic = PlushLook.tryParseAvatarJson(
        '{"shape":"cloud","color":"#4D8DFF","eyes":"classic"}',
      );
      final PlushLook? legacyRound = PlushLook.tryParseAvatarJson(
        '{"shape":"soft_triangle","color":"#E7B416","eyes":"round"}',
      );
      final PlushLook? missingEyes = PlushLook.tryParseAvatarJson(
        '{"shape":"drop","color":"#12B5A5"}',
      );
      expect(legacyClassic?.eyes, equals('sparkle'));
      expect(legacyRound?.eyes, equals('sparkle'));
      expect(missingEyes?.eyes, equals('sparkle'));
      expect(
        PlushLook.resolve(
          seed: 'legacy-bot',
          avatarJson: '{"shape":"cloud","color":"#4D8DFF","eyes":"classic"}',
        ).eyes,
        equals('sparkle'),
      );

      const PlushLook custom = PlushLook(
        shape: 'flower6',
        color: '#EC4899',
        eyes: 'sparkle',
        eyewear: 'round',
        accessories: <String>['beret', 'scarf'],
      );
      final String encoded = custom.toAvatarJson();
      final PlushLook? parsed = PlushLook.tryParseAvatarJson(encoded);
      expect(parsed, isNotNull);
      expect(parsed!.shape, equals('flower6'));
      expect(parsed.eyes, equals('sparkle'));
      expect(parsed.eyewear, equals('round'));
      expect(parsed.accessories, containsAll(<String>['beret', 'scarf']));

      String? pokedLine;
      await tester.pumpWidget(
        MaterialApp(
          home: Scaffold(
            body: Center(
              child: PlushAvatar(
                accentColor: custom.bodyColor,
                label: '视觉设计师',
                avatarJson: encoded,
                size: 64,
                interactive: true,
                onPoke: (String line) => pokedLine = line,
              ),
            ),
          ),
        ),
      );

      await tester.tap(find.byKey(const Key('plush_poke_target_视觉设计师')));
      await tester.pump();
      expect(find.byKey(const Key('plush_poke_bubble')), findsOneWidget);
      expect(pokedLine, isNotNull);

      // Transient poke bubble auto-clears after 1.8s (zero idle animation frames).
      await tester.pump(const Duration(milliseconds: 1900));
      expect(find.byKey(const Key('plush_poke_bubble')), findsNothing);

      final _SpyParityRpc rpc = _SpyParityRpc();
      await tester.pumpWidget(
        ProviderScope(
          overrides: buildTestFixtureOverrides(rpcClient: rpc),
          child: const MaterialApp(
            home: Scaffold(body: PlushEditorSheet()),
          ),
        ),
      );
      await tester.pumpAndSettle();

      expect(find.byKey(const Key('plush_eyes_sparkle')), findsOneWidget);
      expect(find.byKey(const Key('plush_eyes_smile')), findsOneWidget);
      expect(find.byKey(const Key('plush_eyes_classic')), findsNothing);
      expect(find.byKey(const Key('plush_eyes_round')), findsNothing);

      await tester.enterText(
        find.byKey(const Key('plush_editor_name_input')),
        '音频制作 Bot',
      );
      await tester.tap(find.byKey(const Key('plush_shape_drop')));
      await tester.tap(find.byKey(const Key('plush_eyes_smile')));
      await tester.tap(find.byKey(const Key('plush_editor_save_btn')));
      await tester.pumpAndSettle();

      final Map<String, Object?> createCall = rpc.calls.firstWhere(
        (Map<String, Object?> c) => c['method'] == 'chat.bot.create',
      );
      expect(createCall['linkId'], equals(BfRpcIds.chatBotCreate));
      final Map<String, Object?> params =
          createCall['params']! as Map<String, Object?>;
      expect(params['name'], equals('音频制作 Bot'));
      expect(params['avatar_json'].toString(), contains('"shape":"drop"'));
      expect(params['avatar_json'].toString(), contains('"eyes":"smile"'));
    },
  );

  testWidgets(
    'Group chat creation (5907), GroupAvatar mosaic, and dissolve (5909) work cleanly',
    (WidgetTester tester) async {
      final _SpyParityRpc rpc = _SpyParityRpc();
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(rpcClient: rpc),
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(
            home: Scaffold(body: CreateGroupConvSheet()),
          ),
        ),
      );

      await tester.enterText(
        find.byKey(const Key('group_conv_title_input')),
        '发版冲刺群',
      );
      await tester.tap(find.byKey(const Key('group_member_cb_101')));
      await tester.tap(find.byKey(const Key('group_member_cb_102')));
      await tester.tap(find.byKey(const Key('group_conv_submit_btn')));
      await tester.pumpAndSettle();

      expect(
        rpc.calls.any(
          (Map<String, Object?> c) =>
              c['method'] == 'chat.conv.create' &&
              c['linkId'] == BfRpcIds.chatConvCreate,
        ),
        isTrue,
      );
      expect(
        container.read(workspaceProvider).conversationById(955)?.isGroup,
        isTrue,
      );

      // Verify GroupAvatar & GroupMembersSheet dissolve (5909).
      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(
            home: Scaffold(body: GroupMembersSheet(convId: 955)),
          ),
        ),
      );
      expect(find.byKey(const Key('group_avatar_mosaic')), findsOneWidget);
      await tester.tap(find.byKey(const Key('group_dissolve_btn')));
      await tester.pumpAndSettle();
      expect(
        rpc.calls.any(
          (Map<String, Object?> c) =>
              c['method'] == 'chat.conv.dissolve' &&
              c['linkId'] == BfRpcIds.chatConvDissolve,
        ),
        isTrue,
      );
      expect(
        container.read(workspaceProvider).conversationById(955)?.dissolved,
        isTrue,
      );
    },
  );

  testWidgets(
    'EnrollScreen calls real 0x04 dev.cluster.enroll(6421) for QR and manual passphrase (wiping input), AccountAvatarEditorSheet calls 6424',
    (WidgetTester tester) async {
      final _SpyParityRpc rpc = _SpyParityRpc();
      final int nowSec = DateTime.now().millisecondsSinceEpoch ~/ 1000;
      final String validQr =
          'botflow://account-pair?host=192.0.2.10&port=41688&acct=demo_user&spki=aabbcc&ts=$nowSec&token=tok1&sig=ok_sig';

      await tester.pumpWidget(
        ProviderScope(
          overrides: buildTestFixtureOverrides(
            rpcClient: rpc,
            extra: <Override>[
              qrSignatureVerifierProvider.overrideWithValue(
                (String canonical, String sig) => sig == 'ok_sig',
              ),
              qrScannerChannelProvider.overrideWithValue(
                _StubQrScannerChannel(validQr),
              ),
            ],
          ),
          child: const MaterialApp(home: Scaffold(body: EnrollScreen())),
        ),
      );

      // 1. Tap camera QR scan button -> real 0x04 dev.cluster.enroll(6421) (zero paste box).
      expect(find.byKey(const Key('enroll_pair_id_toggle')), findsNothing);
      expect(find.byKey(const Key('enroll_qr_uri_input')), findsNothing);
      final Finder scanBtn = find.byKey(const Key('enroll_scan_camera_btn'));
      await tester.ensureVisible(scanBtn);
      await tester.tap(scanBtn);
      await tester.pumpAndSettle();

      expect(rpc.sensitiveCalls.length, equals(1));
      expect(rpc.sensitiveCalls.first['linkId'], equals(BfRpcIds.devClusterEnroll));
      expect(
        rpc.sensitiveCalls.first['flags'],
        equals(DmFrameFlags.dmFrameFSensitive),
      );

      // 2. Manual passphrase enroll clears TextField immediately and sends 0x04 sensitive RPC.
      final Finder passInput = find.byKey(const Key('enroll_passphrase_input'));
      await tester.ensureVisible(passInput);
      await tester.pumpAndSettle();
      await tester.enterText(
        passInput,
        'my-cluster-secret-2026',
      );
      final Finder manualBtn = find.byKey(const Key('enroll_manual_submit_btn'));
      await tester.ensureVisible(manualBtn);
      await tester.pumpAndSettle();
      await tester.tap(manualBtn);
      await tester.pumpAndSettle();

      expect(rpc.sensitiveCalls.length, equals(2));
      final TextField passField = tester.widget<TextField>(
        find.byKey(const Key('enroll_passphrase_input')),
      );
      expect(passField.controller?.text, isEmpty);

      // 3. AccountAvatarEditorSheet syncs avatar via dev.account.avatar_set(6424).
      await tester.pumpWidget(
        ProviderScope(
          key: const ValueKey<String>('scope_avatar_editor'),
          overrides: buildTestFixtureOverrides(rpcClient: rpc),
          child: const MaterialApp(
            home: Scaffold(body: AccountAvatarEditorSheet()),
          ),
        ),
      );
      await tester.tap(find.byKey(const Key('account_avatar_save_btn')));
      await tester.pumpAndSettle();
      expect(
        rpc.calls.any(
          (Map<String, Object?> c) =>
              c['method'] == 'dev.account.avatar_set' &&
              c['linkId'] == BfRpcIds.devAccountAvatarSet,
        ),
        isTrue,
      );

      // 4. SchedulesSubView creates (6157) and deletes (6158), ProjectEditDialog creates (5890).
      await tester.pumpWidget(
        ProviderScope(
          key: const ValueKey<String>('scope_schedules'),
          overrides: buildTestFixtureOverrides(rpcClient: rpc),
          child: const MaterialApp(
            home: Scaffold(body: SchedulesSubView()),
          ),
        ),
      );
      await tester.tap(find.byKey(const Key('add_schedule_btn')));
      await tester.pumpAndSettle();
      await tester.enterText(
        find.byKey(const Key('schedule_name_input')),
        '晚间巡检',
      );
      await tester.tap(find.byKey(const Key('schedule_save_btn')));
      await tester.pumpAndSettle();
      expect(
        rpc.calls.any(
          (Map<String, Object?> c) =>
              c['method'] == 'task.schedule.upsert' &&
              c['linkId'] == BfRpcIds.taskScheduleUpsert,
        ),
        isTrue,
      );
      await tester.tap(find.byKey(const Key('delete_schedule_77')));
      await tester.pumpAndSettle();
      expect(
        rpc.calls.any(
          (Map<String, Object?> c) =>
              c['method'] == 'task.schedule.delete' &&
              c['linkId'] == BfRpcIds.taskScheduleDelete,
        ),
        isTrue,
      );

      // ProjectEditDialog create project (5890).
      await tester.pumpWidget(
        ProviderScope(
          key: const ValueKey<String>('scope_project_dialog'),
          overrides: buildTestFixtureOverrides(rpcClient: rpc),
          child: const MaterialApp(home: Scaffold(body: ProjectEditDialog())),
        ),
      );
      await tester.enterText(
        find.byKey(const Key('project_name_input')),
        '新业务线项目',
      );
      await tester.tap(find.byKey(const Key('project_save_btn')));
      await tester.pumpAndSettle();
      expect(
        rpc.calls.any(
          (Map<String, Object?> c) =>
              c['method'] == 'chat.proj.create' &&
              c['linkId'] == BfRpcIds.chatProjCreate,
        ),
        isTrue,
      );

      // Ensure QrScannerChannel parseAndValidate remains fail-closed.
      expect(
        QrScannerChannel.parseAndValidate(
          validQr,
          verifySignature: (_, __) => false,
        ).isOk,
        isFalse,
      );
    },
  );

  testWidgets(
    'BF-315 & BF-311: avatar editor bottom save stays visible on small height & updates live; remote desktop auto-connects, uses 结束, and offers 重新连接',
    (WidgetTester tester) async {
      tester.view.physicalSize = const Size(375, 520);
      tester.view.devicePixelRatio = 1.0;
      addTearDown(tester.view.reset);

      final _SpyParityRpc rpc = _SpyParityRpc();
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(rpcClient: rpc),
      );
      addTearDown(container.dispose);

      // BF-315: AccountAvatarEditorSheet pinned bottom save visible within 520px viewport & live updates state.
      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(
            home: Scaffold(body: AccountAvatarEditorSheet()),
          ),
        ),
      );
      await tester.pumpAndSettle();
      final Finder saveBtn = find.byKey(const Key('account_avatar_save_btn'));
      expect(find.byKey(const Key('account_avatar_bottom_bar')), findsOneWidget);
      expect(saveBtn, findsOneWidget);
      final Rect saveRect = tester.getRect(saveBtn);
      expect(saveRect.bottom, lessThanOrEqualTo(520.0));
      expect(saveRect.top, greaterThanOrEqualTo(0.0));

      await tester.tap(find.text('水滴'));
      await tester.pump();
      await tester.tap(saveBtn);
      await tester.pumpAndSettle();
      expect(
        container.read(accountProvider).avatarJson,
        contains('"shape":"drop"'),
      );

      // BF-311: RemoteDesktopCanvas shows concise 结束 and triggers disconnect callback cleanly.
      bool disconnected = false;
      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: StatefulBuilder(
              builder: (BuildContext context, StateSetter setHostState) {
                return Scaffold(
                  body: disconnected
                      ? Center(
                          key: const Key('remote_disconnected_view'),
                          child: FilledButton(
                            key: const Key('remote_reconnect_btn'),
                            onPressed: () =>
                                setHostState(() => disconnected = false),
                            child: const Text('重新连接'),
                          ),
                        )
                      : RemoteDesktopCanvas(
                          deviceName: 'Mac Studio 主控',
                          onDisconnectComplete: () =>
                              setHostState(() => disconnected = true),
                        ),
                );
              },
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();
      expect(find.byType(RemoteDesktopCanvas), findsOneWidget);
      expect(find.text('结束'), findsOneWidget);
      expect(find.text('断开远程控制'), findsNothing);

      await tester.tap(find.byKey(const Key('remote_emergency_disconnect_btn')));
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('remote_disconnected_view')), findsOneWidget);
      expect(find.byKey(const Key('remote_reconnect_btn')), findsOneWidget);
      expect(find.text('重新连接'), findsOneWidget);

      await tester.tap(find.byKey(const Key('remote_reconnect_btn')));
      await tester.pumpAndSettle();
      expect(find.byType(RemoteDesktopCanvas), findsOneWidget);
    },
  );
}

class _StubQrScannerChannel extends QrScannerChannel {
  _StubQrScannerChannel(this.payload);

  final String payload;

  @override
  Future<String?> scanQrCode() async => payload;
}
