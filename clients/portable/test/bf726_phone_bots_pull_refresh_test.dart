import 'dart:async';

// ignore: deprecated_member_use
import 'package:flutter/cupertino.dart';
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_bots_tab.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/conv_unread_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';

import 'support/test_fixtures.dart';

class _ScriptedDirRpc implements PortableRpcClient {
  _ScriptedDirRpc(this.handler);

  final Future<Map<String, Object?>> Function(
    String method,
    Map<String, Object?> params,
    int? linkId,
  ) handler;

  final List<({String method, Map<String, Object?> params, int? linkId})> calls =
      <({String method, Map<String, Object?> params, int? linkId})>[];

  int countMethod(String method) =>
      calls.where((c) => c.method == method).length;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) {
    calls.add((
      method: method,
      params: Map<String, Object?>.from(params),
      linkId: linkId,
    ));
    return handler(method, params, linkId);
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) =>
      call(method, params, linkId: linkId);
}

WorkspaceState _seedTwoProjectWorkspace() {
  return const WorkspaceState(
    projects: <ProjectItem>[
      ProjectItem(id: 1, name: 'Alpha Proj', managerBotId: 11, stages: <ProjectStage>[]),
      ProjectItem(id: 2, name: 'Beta Proj', managerBotId: 21, stages: <ProjectStage>[]),
    ],
    groups: <BotGroupItem>[
      BotGroupItem(id: 10, projId: 1, name: 'Alpha Grp', sortOrder: 1),
      BotGroupItem(id: 20, projId: 2, name: 'Beta Grp', sortOrder: 1),
    ],
    bots: <BotItem>[
      BotItem(
        id: 11,
        projId: 1,
        groupId: 10,
        name: 'Alpha Bot Old',
        roleTitle: '一级项目管理',
        vendorId: 'claude',
        modelId: 'claude-sonnet-4',
        permMode: 'default',
        execDeviceId: 'mac-1',
        bindEpoch: 1,
        isManager: true,
        dmConvId: 101,
      ),
      BotItem(
        id: 21,
        projId: 2,
        groupId: 20,
        name: 'Beta Bot Cached',
        roleTitle: '一级项目管理',
        vendorId: 'claude',
        modelId: 'claude-sonnet-4',
        permMode: 'default',
        execDeviceId: 'mac-1',
        bindEpoch: 1,
        isManager: true,
        dmConvId: 201,
      ),
    ],
    conversations: <ConversationItem>[
      ConversationItem(
        id: 101,
        projId: 1,
        title: 'Alpha DM',
        isGroup: false,
        kind: 'dm_human',
        memberBotIds: <int>[11],
        lastSeq: 5,
      ),
      ConversationItem(
        id: 201,
        projId: 2,
        title: 'Beta DM',
        isGroup: false,
        kind: 'dm_human',
        memberBotIds: <int>[21],
        lastSeq: 8,
      ),
    ],
    selectedProjectId: 1,
    selectedBotId: 11,
    selectedConvId: 101,
    perspective: ChatPerspective.dialog,
  );
}

Map<String, Object?> _healthyResponseFor(
  String method,
  Map<String, Object?> params, {
  String alphaName = 'Alpha Bot Fresh',
  String betaName = 'Beta Bot Fresh',
  int alphaLastSeq = 12,
  int betaLastSeq = 15,
  String alphaPresence = 'STREAMING',
  String betaPresence = 'IDLE',
}) {
  switch (method) {
    case 'chat.proj.list':
      return const <String, Object?>{
        'ok': true,
        'items': <Object?>[
          <String, Object?>{'id': 1, 'name': 'Alpha Proj', 'manager_bot_id': 11},
          <String, Object?>{'id': 2, 'name': 'Beta Proj', 'manager_bot_id': 21},
        ],
      };
    case 'chat.snapshot':
      return <String, Object?>{
        'ok': true,
        'presences': <Object?>[
          <String, Object?>{
            'bot_id': 11,
            'state_name': alphaPresence,
            'presence_seq': 50,
            'active_conv_id': 101,
            'active_turn_id': 901,
          },
          <String, Object?>{
            'bot_id': 21,
            'state_name': betaPresence,
            'presence_seq': 50,
          },
        ],
      };
    case 'chat.bot.list':
      final int pid = (params['proj_id'] as num?)?.toInt() ?? 0;
      if (pid == 1) {
        return <String, Object?>{
          'ok': true,
          'items': <Object?>[
            <String, Object?>{
              'id': 11,
              'proj_id': 1,
              'group_id': 10,
              'name': alphaName,
              'vendor': 'claude',
              'model': 'claude-sonnet-4',
              'dm_conv_id': 101,
            },
          ],
        };
      }
      return <String, Object?>{
        'ok': true,
        'items': <Object?>[
          <String, Object?>{
            'id': 21,
            'proj_id': 2,
            'group_id': 20,
            'name': betaName,
            'vendor': 'claude',
            'model': 'claude-sonnet-4',
            'dm_conv_id': 201,
          },
        ],
      };
    case 'chat.conv.list':
      final int pid = (params['proj_id'] as num?)?.toInt() ?? 0;
      if (pid == 1) {
        return <String, Object?>{
          'ok': true,
          'items': <Object?>[
            <String, Object?>{
              'id': 101,
              'proj_id': 1,
              'title': 'Alpha DM',
              'kind': 'dm_human',
              'member_bot_ids': <int>[11],
              'last_seq': alphaLastSeq,
            },
          ],
        };
      }
      return <String, Object?>{
        'ok': true,
        'items': <Object?>[
          <String, Object?>{
            'id': 201,
            'proj_id': 2,
            'title': 'Beta DM',
            'kind': 'dm_human',
            'member_bot_ids': <int>[21],
            'last_seq': betaLastSeq,
          },
        ],
      };
    case 'chat.group.list':
      final int pid = (params['proj_id'] as num?)?.toInt() ?? 0;
      return <String, Object?>{
        'ok': true,
        'items': <Object?>[
          <String, Object?>{
            'id': pid == 1 ? 10 : 20,
            'proj_id': pid,
            'name': pid == 1 ? 'Alpha Grp' : 'Beta Grp',
            'sort_order': 1,
          },
        ],
      };
    default:
      return const <String, Object?>{'ok': true};
  }
}

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('TC-BF726-M01: PhoneBotsTab iOS & Android pull-to-refresh + real RPCs', () {
    for (final TargetPlatform platform in <TargetPlatform>[
      TargetPlatform.iOS,
      TargetPlatform.android,
    ]) {
      testWidgets('pull-to-refresh on $platform fires focused RPCs, haptic & updates bot/presence/unread', (WidgetTester tester) async {
        final List<MethodCall> platformCalls = <MethodCall>[];
        TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
            .setMockMethodCallHandler(SystemChannels.platform, (MethodCall call) async {
          platformCalls.add(call);
          return null;
        });
        addTearDown(() {
          TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
              .setMockMethodCallHandler(SystemChannels.platform, null);
        });

        final _ScriptedDirRpc rpc = _ScriptedDirRpc(
          (String method, Map<String, Object?> params, int? linkId) async =>
              _healthyResponseFor(method, params),
        );
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: rpc,
            extra: <Override>[
              workspaceProvider.overrideWith(
                (Ref ref) => WorkspaceNotifier(_seedTwoProjectWorkspace(), rpc: rpc),
              ),
              presenceProvider.overrideWith(
                (Ref ref) => PresenceNotifier(const PresenceState.empty()),
              ),
            ],
          ),
        );
        addTearDown(container.dispose);

        // Seed unread baseline: conv 101 read up to seq 5, conv 201 read up to seq 8.
        container.read(convUnreadProvider.notifier).syncConversations(
              container.read(workspaceProvider).conversations,
            );
        container.read(convUnreadProvider.notifier).markRead(101, 5);
        container.read(convUnreadProvider.notifier).markRead(201, 8);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: ThemeData(platform: platform),
              home: Scaffold(
                body: PhoneBotsTab(
                  onOpenBotChat: (_) {},
                  onOpenGroupChat: (_) {},
                  onOpenBotSpace: (_) {},
                ),
              ),
            ),
          ),
        );
        await tester.pumpAndSettle();

        expect(find.byKey(const Key('bots_tab_list')), findsOneWidget);
        if (platform == TargetPlatform.iOS) {
          expect(
            find.byKey(
              const Key('phone_bots_cupertino_refresh'),
              skipOffstage: false,
            ),
            findsOneWidget,
          );
          expect(
            find.byType(CupertinoSliverRefreshControl, skipOffstage: false),
            findsOneWidget,
          );
        } else {
          expect(find.byKey(const Key('phone_bots_material_refresh')), findsOneWidget);
          expect(find.byType(RefreshIndicator), findsOneWidget);
        }
        expect(find.text('Alpha Bot Old'), findsOneWidget);

        // Pull downward on Key('bots_tab_list') past refresh threshold.
        await tester.drag(find.byKey(const Key('bots_tab_list')), const Offset(0, 260));
        await tester.pump();
        await tester.pump(const Duration(milliseconds: 250));
        await tester.pump(const Duration(milliseconds: 400));

        // HapticFeedback.mediumImpact triggered.
        expect(
          platformCalls.any(
            (MethodCall c) =>
                c.method == 'HapticFeedback.vibrate' &&
                c.arguments == 'HapticFeedbackType.mediumImpact',
          ),
          isTrue,
        );

        // Real focused RPCs fired (and 0 redundant heavy RPCs).
        expect(rpc.countMethod('chat.proj.list'), equals(1));
        expect(rpc.countMethod('chat.snapshot'), equals(1));
        expect(
          rpc.calls
              .firstWhere((c) => c.method == 'chat.snapshot')
              .params['reason'],
          equals('manual_refresh'),
        );
        expect(rpc.countMethod('chat.bot.list'), equals(2));
        expect(rpc.countMethod('chat.conv.list'), equals(2));
        expect(rpc.countMethod('chat.group.list'), equals(2));
        for (final String heavy in const <String>[
          'sec.vault.list',
          'acct.usage.query',
          'acct.quota.get',
          'tool.file.attach.list',
          'catalog.list',
          'voice.asr.config.get',
        ]) {
          expect(rpc.countMethod(heavy), equals(0), reason: 'must not call $heavy');
        }

        // UI & stores updated cleanly: bot name, presence, unread badge, preserved selection.
        expect(find.text('Alpha Bot Fresh'), findsOneWidget);
        expect(find.text('Beta Bot Fresh'), findsOneWidget);
        expect(container.read(presenceProvider).isBotBusy(11), isTrue);
        expect(
          container.read(convUnreadProvider).hasUnreadForConv(
                container.read(workspaceProvider).conversationById(101),
              ),
          isTrue,
        );
        expect(container.read(workspaceProvider).selectedProjectId, equals(1));
        expect(container.read(workspaceProvider).selectedBotId, equals(11));
        expect(container.read(workspaceProvider).selectedConvId, equals(101));
        expect(
          container.read(workspaceProvider).perspective,
          equals(ChatPerspective.dialog),
        );
      });
    }
  });

  group('TC-BF726-M02: Single-flight coalescing', () {
    test('concurrent refreshBotDirectory() calls coalesce into 1 RPC wave then clear in finally', () async {
      final Completer<void> gate = Completer<void>();
      final _ScriptedDirRpc rpc = _ScriptedDirRpc(
        (String method, Map<String, Object?> params, int? linkId) async {
          if (method == 'chat.proj.list' && !gate.isCompleted) {
            await gate.future;
          }
          return _healthyResponseFor(method, params);
        },
      );
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: rpc,
          extra: <Override>[
            workspaceProvider.overrideWith(
              (Ref ref) => WorkspaceNotifier(_seedTwoProjectWorkspace(), rpc: rpc),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      final ctrl = container.read(primarySessionControllerProvider);
      final Future<bool> f1 = ctrl.refreshBotDirectory();
      final Future<bool> f2 = ctrl.refreshBotDirectory();
      expect(identical(f1, f2), isTrue);
      gate.complete();
      final List<bool> res = await Future.wait<bool>(<Future<bool>>[f1, f2]);
      expect(res, equals(<bool>[true, true]));
      expect(rpc.countMethod('chat.proj.list'), equals(1));

      // Next pull fires wave #2 cleanly.
      final bool wave2 = await ctrl.refreshBotDirectory();
      expect(wave2, isTrue);
      expect(rpc.countMethod('chat.proj.list'), equals(2));
    });
  });

  group('TC-BF726-M03a..e: Per-slice partial-failure retention, valid-empty & >=3x recovery', () {
    test('M03a total outage (proj.list + snapshot fail) retains 100% cache & returns false', () async {
      final _ScriptedDirRpc rpc = _ScriptedDirRpc(
        (String method, Map<String, Object?> params, int? linkId) async {
          if (method == 'chat.proj.list') {
            throw StateError('network down');
          }
          return const <String, Object?>{'ok': false, 'error': 'offline'};
        },
      );
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: rpc,
          extra: <Override>[
            workspaceProvider.overrideWith(
              (Ref ref) => WorkspaceNotifier(_seedTwoProjectWorkspace(), rpc: rpc),
            ),
            presenceProvider.overrideWith((Ref ref) {
              final PresenceNotifier pn = PresenceNotifier(const PresenceState.empty());
              pn.applyPushJson(<String, Object?>{
                'bot_id': 11,
                'state_name': 'THINKING',
                'presence_seq': 10,
              });
              return pn;
            }),
          ],
        ),
      );
      addTearDown(container.dispose);

      final bool ok = await container.read(primarySessionControllerProvider).refreshBotDirectory();
      expect(ok, isFalse);
      final WorkspaceState ws = container.read(workspaceProvider);
      expect(ws.projects.length, equals(2));
      expect(ws.bots.map((BotItem b) => b.name), containsAll(<String>['Alpha Bot Old', 'Beta Bot Cached']));
      expect(ws.conversations.length, equals(2));
      expect(ws.groups.length, equals(2));
      expect(container.read(presenceProvider).isBotBusy(11), isTrue);
    });

    test('M03b single-RPC chat.proj.list fail w/ chat.snapshot OK retains projects & updates presence, returns false', () async {
      final _ScriptedDirRpc rpc = _ScriptedDirRpc(
        (String method, Map<String, Object?> params, int? linkId) async {
          if (method == 'chat.proj.list') {
            return const <String, Object?>{'ok': false, 'error': 'timeout'};
          }
          return _healthyResponseFor(method, params, alphaPresence: 'STREAMING');
        },
      );
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: rpc,
          extra: <Override>[
            workspaceProvider.overrideWith(
              (Ref ref) => WorkspaceNotifier(_seedTwoProjectWorkspace(), rpc: rpc),
            ),
            presenceProvider.overrideWith(
              (Ref ref) => PresenceNotifier(const PresenceState.empty()),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      final bool ok = await container.read(primarySessionControllerProvider).refreshBotDirectory();
      expect(ok, isFalse);
      final WorkspaceState ws = container.read(workspaceProvider);
      expect(ws.projects.map((ProjectItem p) => p.id), equals(<int>[1, 2]));
      expect(ws.bots.length, equals(2));
      expect(container.read(presenceProvider).isBotBusy(11), isTrue);
    });

    test('M03c partial per-project child failure (bot.list / conv.list / group.list on P2) updates P1 & retains P2 cache', () async {
      for (final String failMethod in const <String>[
        'chat.bot.list',
        'chat.conv.list',
        'chat.group.list',
      ]) {
        final _ScriptedDirRpc rpc = _ScriptedDirRpc(
          (String method, Map<String, Object?> params, int? linkId) async {
            final int pid = (params['proj_id'] as num?)?.toInt() ?? 0;
            if (pid == 2 && method == failMethod) {
              return const <String, Object?>{'ok': false, 'error': 'partial_fail'};
            }
            return _healthyResponseFor(method, params);
          },
        );
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: rpc,
            extra: <Override>[
              workspaceProvider.overrideWith(
                (Ref ref) => WorkspaceNotifier(_seedTwoProjectWorkspace(), rpc: rpc),
              ),
            ],
          ),
        );
        addTearDown(container.dispose);

        // Seed unread badge on conv 201 before failure: read baseline=3, then cached lastSeq=8.
        final WorkspaceState seeded = _seedTwoProjectWorkspace();
        container.read(workspaceProvider.notifier).replaceState(
          seeded.copyWith(
            conversations: seeded.conversations
                .map((c) => c.id == 201 ? c.copyWith(lastSeq: 3) : c)
                .toList(),
          ),
        );
        // Trigger initial baseline observation (lastRead[201] = 3), then advance cached lastSeq to 8.
        expect(container.read(convUnreadProvider).lastReadSeqByConvId[201], equals(3));
        container.read(workspaceProvider.notifier).replaceState(seeded);
        expect(
          container.read(convUnreadProvider).hasUnreadForConv(
                container.read(workspaceProvider).conversationById(201),
              ),
          isTrue,
        );

        final bool ok = await container.read(primarySessionControllerProvider).refreshBotDirectory();
        expect(ok, isFalse, reason: 'failed $failMethod on P2 must return false');

        final WorkspaceState ws = container.read(workspaceProvider);
        // P1 updated with fresh server data!
        expect(ws.botById(11)?.name, equals('Alpha Bot Fresh'));
        expect(ws.conversationById(101)?.lastSeq, equals(12));
        // P2 retained its cached slice (0 wipe!) + unread badge intact!
        expect(ws.botById(21), isNotNull, reason: 'P2 bot must not be wiped on $failMethod');
        if (failMethod == 'chat.bot.list') {
          expect(ws.botById(21)!.name, equals('Beta Bot Cached'));
        }
        expect(ws.conversationById(201), isNotNull, reason: 'P2 conv must not be wiped on $failMethod');
        if (failMethod == 'chat.conv.list') {
          expect(ws.conversationById(201)!.lastSeq, equals(8));
        }
        expect(
          container.read(convUnreadProvider).hasUnreadForConv(ws.conversationById(201)),
          isTrue,
        );
        expect(
          ws.groups.any((BotGroupItem g) => g.projId == 2 && g.id == 20),
          isTrue,
          reason: 'P2 group must not be wiped on $failMethod',
        );
      }
    });

    test('M03d valid empty {ok:true, items:[]} legitimately empties slice and returns true', () async {
      bool emptyAllProjects = false;
      final _ScriptedDirRpc rpc = _ScriptedDirRpc(
        (String method, Map<String, Object?> params, int? linkId) async {
          if (emptyAllProjects && method == 'chat.proj.list') {
            return const <String, Object?>{'ok': true, 'items': <Object?>[]};
          }
          if (method == 'chat.bot.list' && params['proj_id'] == 2) {
            return const <String, Object?>{'ok': true, 'items': <Object?>[]};
          }
          return _healthyResponseFor(method, params);
        },
      );
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: rpc,
          extra: <Override>[
            workspaceProvider.overrideWith(
              (Ref ref) => WorkspaceNotifier(_seedTwoProjectWorkspace(), rpc: rpc),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      // Sub-case 1: P2 returns valid empty bots list -> P2 bots legitimately cleared, returns true.
      final bool ok1 = await container.read(primarySessionControllerProvider).refreshBotDirectory();
      expect(ok1, isTrue);
      expect(container.read(workspaceProvider).bots.where((b) => b.projId == 2), isEmpty);
      expect(container.read(workspaceProvider).bots.where((b) => b.projId == 1).length, equals(1));

      // Sub-case 2: chat.proj.list returns valid empty projects list -> projects legitimately cleared, returns true.
      emptyAllProjects = true;
      final bool ok2 = await container.read(primarySessionControllerProvider).refreshBotDirectory();
      expect(ok2, isTrue);
      expect(container.read(workspaceProvider).projects, isEmpty);
    });

    test('M03e >=3x consecutive partial-failure -> healthy recovery cycles settle cleanly', () async {
      bool failP2 = true;
      int cycle = 0;
      final _ScriptedDirRpc rpc = _ScriptedDirRpc(
        (String method, Map<String, Object?> params, int? linkId) async {
          final int pid = (params['proj_id'] as num?)?.toInt() ?? 0;
          if (failP2 && pid == 2 && method == 'chat.bot.list') {
            return const <String, Object?>{'ok': false, 'error': 'transient'};
          }
          return _healthyResponseFor(
            method,
            params,
            betaName: 'Beta Cycle $cycle',
            betaLastSeq: 20 + cycle,
          );
        },
      );
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: rpc,
          extra: <Override>[
            workspaceProvider.overrideWith(
              (Ref ref) => WorkspaceNotifier(_seedTwoProjectWorkspace(), rpc: rpc),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      final ctrl = container.read(primarySessionControllerProvider);
      for (int i = 1; i <= 3; i += 1) {
        cycle = i;
        failP2 = true;
        expect(await ctrl.refreshBotDirectory(), isFalse);
        expect(container.read(workspaceProvider).botById(21), isNotNull);

        failP2 = false;
        expect(await ctrl.refreshBotDirectory(), isTrue);
        expect(container.read(workspaceProvider).botById(21)?.name, equals('Beta Cycle $i'));
        expect(container.read(workspaceProvider).conversationById(201)?.lastSeq, equals(20 + i));
      }
    });
  });

  group('TC-BF726-M04: Short-list AlwaysScrollableScrollPhysics & legacy parity', () {
    testWidgets('short 1-project 1-bot list pulls cleanly via AlwaysScrollableScrollPhysics', (WidgetTester tester) async {
      final _ScriptedDirRpc rpc = _ScriptedDirRpc(
        (String method, Map<String, Object?> params, int? linkId) async {
          if (method == 'chat.proj.list') {
            return const <String, Object?>{
              'ok': true,
              'items': <Object?>[
                <String, Object?>{'id': 1, 'name': 'Solo Proj', 'manager_bot_id': 11},
              ],
            };
          }
          return _healthyResponseFor(method, params, alphaName: 'Solo Fresh');
        },
      );
      const WorkspaceState soloWs = WorkspaceState(
        projects: <ProjectItem>[
          ProjectItem(id: 1, name: 'Solo Proj', managerBotId: 11, stages: <ProjectStage>[]),
        ],
        groups: <BotGroupItem>[],
        bots: <BotItem>[
          BotItem(
            id: 11,
            projId: 1,
            groupId: 0,
            name: 'Solo Initial',
            roleTitle: '一级项目管理',
            vendorId: 'claude',
            modelId: 'claude-sonnet-4',
            permMode: 'default',
            execDeviceId: 'mac-1',
            bindEpoch: 1,
            isManager: true,
            dmConvId: 101,
          ),
        ],
        conversations: <ConversationItem>[
          ConversationItem(
            id: 101,
            projId: 1,
            title: 'Solo DM',
            isGroup: false,
            kind: 'dm_human',
            memberBotIds: <int>[11],
            lastSeq: 1,
          ),
        ],
        selectedProjectId: 1,
        selectedBotId: 11,
        selectedConvId: 101,
      );
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: rpc,
          extra: <Override>[
            workspaceProvider.overrideWith(
              (Ref ref) => WorkspaceNotifier(soloWs, rpc: rpc),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            theme: ThemeData(platform: TargetPlatform.iOS),
            home: Scaffold(
              body: PhoneBotsTab(
                onOpenBotChat: (_) {},
                onOpenGroupChat: (_) {},
                onOpenBotSpace: (_) {},
              ),
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();

      final CustomScrollView csv =
          tester.widget<CustomScrollView>(find.byKey(const Key('bots_tab_list')));
      expect(csv.physics, isA<AlwaysScrollableScrollPhysics>());
      expect(
        (csv.physics! as AlwaysScrollableScrollPhysics).parent,
        isA<BouncingScrollPhysics>(),
      );

      await tester.drag(find.byKey(const Key('bots_tab_list')), const Offset(0, 260));
      await tester.pump();
      await tester.pump(const Duration(milliseconds: 250));
      await tester.pump(const Duration(milliseconds: 400));

      expect(rpc.countMethod('chat.proj.list'), equals(1));
      expect(find.text('Solo Fresh'), findsOneWidget);
    });
  });
}
