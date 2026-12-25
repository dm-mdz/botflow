import 'dart:async';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/proto/lan_discovery_service.dart';
import 'package:botflow_portable/shared/state/account_state.dart';
import 'package:botflow_portable/shared/state/chat_models.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_linear_icons.dart';
import 'package:botflow_portable/shared/widgets/chat_stream_and_process.dart';
import 'package:botflow_portable/shared/widgets/phone_chat_message_row.dart';

import 'support/test_fixtures.dart';

void main() {
  group('BF-391: iOS /24 :41689 concurrent HTTP dm.ping discovery', () {
    test('buildSubnetScanTargets filters RFC1918 private subnets and excludes self/loopback/tailscale IPs', () {
      expect(LanDiscoveryService.isPrivateLanIpv4('192.168.1.14'), isTrue);
      expect(LanDiscoveryService.isPrivateLanIpv4('10.0.1.9'), isTrue);
      expect(LanDiscoveryService.isPrivateLanIpv4('172.16.4.2'), isTrue);
      expect(LanDiscoveryService.isPrivateLanIpv4('127.0.0.1'), isFalse);
      expect(LanDiscoveryService.isPrivateLanIpv4('169.254.1.5'), isFalse);
      expect(LanDiscoveryService.isPrivateLanIpv4('100.64.0.10'), isFalse);

      final List<String> targets = LanDiscoveryService.buildSubnetScanTargets(
        const <String>[
          '127.0.0.1',
          '169.254.10.2',
          '100.64.0.10',
          '192.168.1.14',
        ],
      );
      expect(targets.length, equals(253));
      expect(targets, isNot(contains('192.168.1.14')));
      expect(targets, contains('192.168.1.3'));
      expect(targets, contains('192.168.1.5'));
    });

    test('parsePingDiscoveryResponse parses full C11 envelope, tolerates legacy core, and rejects non-pong/portable', () {
      final LanDiscoveredPeer? primary =
          LanDiscoveryService.parsePingDiscoveryResponse(
        const <String, Object?>{
          'id': 1,
          'ok': true,
          'result': <String, Object?>{
            'pong': true,
            'device_name': 'primary-mac-01',
            'device_id': 'dev-mac-mini',
            'role': 'primary',
            'role_tier': 30,
            'primary_device_id': 'dev-mac-mini',
            'cluster_epoch': 12,
            'account_hint': 'mdz',
            'spki_fingerprint': 'aa:bb:cc',
          },
        },
        host: '192.168.1.3',
      );
      expect(primary, isNotNull);
      expect(primary!.deviceName, equals('primary-mac-01'));
      expect(primary.isPrimary, isTrue);
      expect(primary.reachable, isTrue);
      expect(primary.accountHint, equals('mdz'));
      expect(primary.clusterEpoch, equals(12));

      // Legacy C11 core omitting role_tier / cluster fields still resolves cleanly.
      final LanDiscoveredPeer? legacy =
          LanDiscoveryService.parsePingDiscoveryResponse(
        const <String, Object?>{
          'id': 1,
          'ok': true,
          'result': <String, Object?>{'pong': true},
        },
        host: '192.168.1.8',
      );
      expect(legacy, isNotNull);
      expect(legacy!.host, equals('192.168.1.8'));
      expect(legacy.reachable, isTrue);

      // Non-pong or portable client role_tier < 10 is rejected.
      expect(
        LanDiscoveryService.parsePingDiscoveryResponse(
          const <String, Object?>{
            'ok': true,
            'result': <String, Object?>{'pong': false},
          },
          host: '192.168.1.9',
        ),
        isNull,
      );
      expect(
        LanDiscoveryService.parsePingDiscoveryResponse(
          const <String, Object?>{
            'ok': true,
            'result': <String, Object?>{'pong': true, 'role_tier': 1},
          },
          host: '192.168.1.10',
        ),
        isNull,
      );
    });

    test('concurrent /24 probe discovers multiple hosts, ranks primary first, and cancels cleanly on stop()', () async {
      final AccountNotifier acct = AccountNotifier(
        const AccountState.empty(),
        rpc: TestPortableRpcClient(),
      );
      final Completer<void> bothFound = Completer<void>();
      final Set<String> seenHosts = <String>{};

      final LanDiscoveryService svc = LanDiscoveryService(
        enableNetworkSocket: false,
        immediateSubnetScan: true,
        localIpv4Provider: () async => const <String>['192.168.1.99'],
        subnetMaxConcurrency: 32,
        subnetPingProber: (String ip, int port, Duration timeout) async {
          if (ip == '192.168.1.5') {
            return LanDiscoveryService.parsePingDiscoveryResponse(
              const <String, Object?>{
                'ok': true,
                'result': <String, Object?>{
                  'pong': true,
                  'device_name': 'linux-host-01',
                  'device_id': 'dev-linux-host-01',
                  'role': 'follower',
                  'role_tier': 20,
                  'primary_device_id': 'dev-mac-mini',
                  'cluster_epoch': 9,
                },
              },
              host: ip,
              port: port,
            );
          }
          if (ip == '192.168.1.3') {
            // Simulate primary responding slightly later than follower.
            await Future<void>.delayed(const Duration(milliseconds: 10));
            return LanDiscoveryService.parsePingDiscoveryResponse(
              const <String, Object?>{
                'ok': true,
                'result': <String, Object?>{
                  'pong': true,
                  'device_name': 'primary-mac-01',
                  'device_id': 'dev-mac-mini',
                  'role': 'primary',
                  'role_tier': 30,
                  'primary_device_id': 'dev-mac-mini',
                  'cluster_epoch': 9,
                  'account_hint': 'mdz',
                },
              },
              host: ip,
              port: port,
            );
          }
          return null;
        },
      );

      await svc.start((LanDiscoveredPeer peer) {
        acct.upsertLanPeer(peer);
        seenHosts.add(peer.host);
        if (seenHosts.length >= 2 && !bothFound.isCompleted) {
          bothFound.complete();
        }
      });

      await bothFound.future.timeout(const Duration(seconds: 2));
      expect(acct.state.lanPeers.length, equals(2));
      expect(acct.state.lanPeers.first.deviceName, equals('primary-mac-01'));
      expect(acct.state.lanPeers.first.isPrimary, isTrue);
      expect(acct.state.lanPeers.first.reachable, isTrue);

      await svc.stop();
      expect(svc.isRunning, isFalse);
    });
  });

  group('BF-392 & N-2: Desktop-aligned TurnProcessCollapsePanel and LiveTurnStreamBubble', () {
    testWidgets('TurnProcessCollapsePanel uses minimalist 用时 6s > style with zero psychology icon or card box', (WidgetTester tester) async {
      await tester.pumpWidget(
        const MaterialApp(
          home: Scaffold(
            body: TurnProcessCollapsePanel(
              summary: 'TCP establishes a three-way handshake before streaming.',
              steps: <String>['read_file: chat_stream_and_process.dart'],
              elapsedMs: 6200,
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();

      expect(find.byIcon(Icons.psychology_outlined), findsNothing);
      expect(find.text('用时 6s'), findsOneWidget);
      expect(find.textContaining('思考过程'), findsNothing);
      expect(
        find.byWidgetPredicate(
          (Widget w) => w is BfLinearIcon && w.kind == BfIconKind.chevronRight,
        ),
        findsOneWidget,
      );
      expect(find.byKey(const Key('turn_process_steps_body')), findsNothing);

      // Expand -> left-bordered thought prose & steps + chevronDown.
      await tester.tap(find.byKey(const Key('turn_process_toggle')));
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('turn_process_steps_body')), findsOneWidget);
      expect(
        find.text('TCP establishes a three-way handshake before streaming.'),
        findsOneWidget,
      );
      expect(
        find.byWidgetPredicate(
          (Widget w) => w is BfLinearIcon && w.kind == BfIconKind.chevronDown,
        ),
        findsOneWidget,
      );
    });

    testWidgets('LiveTurnStreamBubble aligns Desktop 正在思考/正在处理 · 用时 Xs with zero psychology icon', (WidgetTester tester) async {
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(),
      );
      addTearDown(container.dispose);

      final int startedAt = DateTime.now().millisecondsSinceEpoch - 5200;
      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: Scaffold(
              body: Column(
                children: <Widget>[
                  LiveTurnStreamBubble(
                    botName: '架构师 Bot',
                    snapshot: TurnStreamSnapshot(
                      convId: 101,
                      botId: 101,
                      turnId: 5,
                      active: true,
                      phase: 'thinking',
                      startedAtMs: startedAt,
                      thinkingText: '对比桌面端样式…',
                    ),
                  ),
                  LiveTurnStreamBubble(
                    botName: '架构师 Bot',
                    snapshot: TurnStreamSnapshot(
                      convId: 102,
                      botId: 101,
                      turnId: 6,
                      active: true,
                      phase: 'streaming',
                      startedAtMs: startedAt,
                      toolSteps: const <TurnToolStep>[
                        TurnToolStep(
                          toolId: 't1',
                          name: 'read_file',
                          status: 'running',
                          detail: 'TurnProcessPanel.svelte',
                        ),
                      ],
                    ),
                  ),
                ],
              ),
            ),
          ),
        ),
      );
      await tester.pump();

      expect(find.byIcon(Icons.psychology_outlined), findsNothing);
      expect(find.textContaining('思考中 · '), findsOneWidget);
      expect(find.textContaining('正在处理 · '), findsOneWidget);
      expect(find.textContaining('读取文件'), findsOneWidget);
    });

    testWidgets('PhoneChatMessageRow suppresses duplicate header elapsed pill when TurnProcessCollapsePanel displays 用时 Xs (N-2)', (WidgetTester tester) async {
      const BotItem bot = BotItem(
        id: 101,
        projId: 1,
        groupId: 1,
        name: '架构师 Bot',
        roleTitle: '架构',
        vendorId: 'claude',
        modelId: 'claude-sonnet-4-5',
        permMode: 'default',
        execDeviceId: 'dev-mac-m4',
        bindEpoch: 1,
        accentColorValue: 0xFF2563EB,
      );
      const ChatMessage msg = ChatMessage(
        convId: 101,
        convSeq: 2,
        msgId: 202,
        clientMsgId: 'srv_101_202',
        senderName: '架构师 Bot',
        isUser: false,
        content: '已完成协议校验。',
        createdAtMs: 1733390005000,
        elapsedMs: 6200,
        thinkingSummary: '先查桌面端模型再对齐移动端。',
      );

      await tester.pumpWidget(
        const MaterialApp(
          home: Scaffold(
            body: PhoneChatMessageRow(
              message: msg,
              senderBot: bot,
              account: AccountState.empty(),
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();

      expect(find.byIcon(Icons.psychology_outlined), findsNothing);
      expect(find.text('用时 6s'), findsOneWidget);
      expect(find.text('6.2s'), findsNothing);
    });
  });
}
