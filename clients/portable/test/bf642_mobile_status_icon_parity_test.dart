// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_bottom_dock.dart';
import 'package:botflow_portable/layouts/phone/phone_bots_row_widgets.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';
import 'package:botflow_portable/shared/widgets/command_board_cards.dart';
import 'package:botflow_portable/shared/widgets/home_compact_card.dart';
import 'package:botflow_portable/shared/widgets/plush_avatar.dart';
import 'package:botflow_portable/shared/widgets/plush_status_badge.dart';

import 'support/test_fixtures.dart';

BotItem _makeBot(int id, String name, {String vendorId = 'codex'}) => BotItem(
      id: id,
      projId: 1,
      groupId: 10,
      name: name,
      roleTitle: '研发',
      vendorId: vendorId,
      modelId: 'gpt-5-codex',
      permMode: 'default',
      isManager: false,
      execDeviceId: 'dev-mac-1',
      bindEpoch: 1,
      accentColorValue: 0xFF5B8AF5,
    );

void main() {
  group('BF-642: 11-state Desktop status mapping, waitKind & errorSummary', () {
    test('all 11 BotPresenceCode states map 1:1 with Desktop bot-status.ts', () {
      const Map<BotPresenceCode, (BotDisplayStatus, String)> cases =
          <BotPresenceCode, (BotDisplayStatus, String)>{
        BotPresenceCode.queued: (BotDisplayStatus.thinking, '已排队'),
        BotPresenceCode.starting: (BotDisplayStatus.thinking, '启动中'),
        BotPresenceCode.thinking: (BotDisplayStatus.thinking, '思考中'),
        BotPresenceCode.toolCalling: (BotDisplayStatus.busy, '调用工具中'),
        BotPresenceCode.cancelling: (BotDisplayStatus.busy, '取消中'),
        BotPresenceCode.streaming: (BotDisplayStatus.busy, '忙碌'),
        BotPresenceCode.waitingUser: (BotDisplayStatus.waiting, '待确认'),
        BotPresenceCode.paused: (BotDisplayStatus.paused, '已暂停'),
        BotPresenceCode.error: (BotDisplayStatus.error, '异常'),
        BotPresenceCode.offline: (BotDisplayStatus.offline, '离线'),
        BotPresenceCode.idle: (BotDisplayStatus.idle, '就绪在线'),
      };
      for (final MapEntry<BotPresenceCode, (BotDisplayStatus, String)> e
          in cases.entries) {
        final BotStatusDisplay res = resolveBotStatusFromParts(
          presenceCode: e.key,
        );
        expect(res.status, equals(e.value.$1), reason: 'code=${e.key}');
        expect(res.title, equals(e.value.$2), reason: 'code=${e.key}');
      }
      expect(BotPresenceCode.thinking.isBusy, isTrue);
      expect(BotPresenceCode.toolCalling.isBusy, isTrue);
      expect(BotPresenceCode.waitingUser.isBusy, isTrue);
      expect(BotPresenceCode.paused.isBusy, isFalse);
      expect(BotPresenceCode.idle.isBusy, isFalse);
    });

    test('waitKind and errorSummary match Desktop titles 1:1', () {
      const Map<String, String> waitCases = <String, String>{
        'approval': '待审批',
        'decision': '待拍板',
        'question': '待回答',
        'elicitation': '待回答',
        'credential': '待录凭据',
        'secure_input': '待录凭据',
        'takeover': '待接管',
        '': '待确认',
      };
      for (final MapEntry<String, String> e in waitCases.entries) {
        final BotStatusDisplay res = resolveBotStatusFromParts(
          presenceCode: BotPresenceCode.waitingUser,
          waitKind: e.key,
        );
        expect(res.status, equals(BotDisplayStatus.waiting));
        expect(res.title, equals(e.value), reason: 'waitKind=${e.key}');
      }

      final BotStatusDisplay errRes = resolveBotStatusFromParts(
        presenceCode: BotPresenceCode.error,
        errorSummary: 'API 超时',
      );
      expect(errRes.status, equals(BotDisplayStatus.error));
      expect(errRes.title, equals('异常：API 超时'));
    });

    test('applyPushJson preserves granular presenceCode, waitKind and errorSummary', () {
      final PresenceNotifier notifier =
          PresenceNotifier(const PresenceState.empty());
      expect(
        notifier.applyPushJson(<String, Object?>{
          'bot_id': 77,
          'state': 6,
          'state_name': 'TOOL_CALLING',
          'presence_seq': 1,
          'boot_epoch': 99,
          'turn_uid': 'turn-77',
        }),
        isTrue,
      );
      expect(
        notifier.state.forBot(77)?.effectivePresenceCode,
        equals(BotPresenceCode.toolCalling),
      );
      expect(notifier.state.forBot(77)?.bootEpoch, equals(99));
      expect(notifier.state.forBot(77)?.activeTurnUid, equals('turn-77'));

      expect(
        notifier.applyPushJson(<String, Object?>{
          'bot_id': 77,
          'state': 7,
          'state_name': 'WAITING_USER',
          'wait_kind': 'decision',
          'presence_seq': 2,
        }),
        isTrue,
      );
      expect(notifier.state.forBot(77)?.waitKind, equals('decision'));

      expect(
        notifier.applyPushJson(<String, Object?>{
          'bot_id': 77,
          'state': 9,
          'state_name': 'ERROR',
          'error_summary': '凭证失效',
          'presence_seq': 3,
        }),
        isTrue,
      );
      expect(notifier.state.forBot(77)?.errorSummary, equals('凭证失效'));
    });

    test('plushStatusColor and BfPalette.statusDot match Desktop color tokens', () {
      for (final bool isDark in const <bool>[false, true]) {
        expect(plushStatusColor(BotDisplayStatus.idle, isDark), BfPalette.emeraldBright);
        expect(plushStatusColor(BotDisplayStatus.busy, isDark), BfPalette.sky);
        expect(plushStatusColor(BotDisplayStatus.thinking, isDark), BfPalette.sky);
        expect(plushStatusColor(BotDisplayStatus.waiting, isDark), BfPalette.amber);
        expect(
          plushStatusColor(BotDisplayStatus.unauthenticated, isDark),
          BfPalette.amber,
        );
        expect(plushStatusColor(BotDisplayStatus.error, isDark), BfPalette.rose);
        expect(
          plushStatusColor(BotDisplayStatus.paused, isDark),
          BfPalette.textMuted(isDark),
        );
        expect(
          plushStatusColor(BotDisplayStatus.offline, isDark),
          BfPalette.textMuted(isDark),
        );
        expect(
          plushStatusColor(BotDisplayStatus.uninstalled, isDark),
          BfPalette.textMuted(isDark),
        );
        expect(
          plushStatusColor(BotDisplayStatus.probing, isDark),
          BfPalette.textMuted(isDark),
        );

        expect(
          BfPalette.statusDot(isBusy: true, isDark: isDark),
          equals(BfPalette.sky),
        );
        expect(
          BfPalette.statusDot(isBusy: false, isPaused: true, isDark: isDark),
          equals(BfPalette.textMuted(isDark)),
        );
        expect(
          BfPalette.statusDot(isBusy: false, isDark: isDark),
          equals(BfPalette.emeraldBright),
        );
      }
    });
  });

  group('BF-642: PlushAvatar, PlushStatusMicroProp & BotActivityGrid visual parity', () {
    testWidgets(
      'PlushAvatar 1:1 Desktop parity: card-bg+sky thinking pill, bottom-left busy laptop, working-only anim & 0 idle tickers',
      (WidgetTester tester) async {
        final BotItem bot = _makeBot(201, '移动研发');
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: Scaffold(
                body: Center(
                  child: PlushAvatar(
                    accentColor: Color(bot.accentColorValue),
                    label: bot.name,
                    bot: bot,
                    size: 40,
                  ),
                ),
              ),
            ),
          ),
        );
        await tester.pumpAndSettle();

        // Idle state: strictly 0 active animation tickers and no working bob
        expect(tester.binding.transientCallbackCount, equals(0));
        expect(find.byKey(const Key('plush_working_bob')), findsNothing);

        // Transition to busy (STREAMING) -> bottom-left sky laptop + active working anim, 0 green ring, 0 shrink
        container.read(presenceProvider.notifier).applyPushJson(<String, Object?>{
          'bot_id': 201,
          'state_name': 'STREAMING',
          'presence_seq': 10,
        });
        await tester.pump();
        expect(tester.binding.transientCallbackCount, greaterThan(0));
        expect(find.byKey(const Key('plush_working_bob')), findsOneWidget);
        expect(find.byKey(const Key('plush_prop_laptop')), findsOneWidget);
        final Container laptopBox =
            tester.widget<Container>(find.byKey(const Key('plush_prop_laptop')));
        final BoxDecoration laptopDec = laptopBox.decoration! as BoxDecoration;
        expect(laptopDec.color, equals(BfPalette.card(false)));
        expect(
          (laptopDec.border! as Border).top.color,
          equals(BfPalette.sky),
        );

        // Laptop must be placed at bottom-left matching Desktop (left < avatar center, bottom >= avatar center)
        final Rect avatarRect = tester.getRect(find.byType(PlushAvatar));
        final Rect laptopRect =
            tester.getRect(find.byKey(const Key('plush_prop_laptop')));
        expect(laptopRect.center.dx, lessThan(avatarRect.center.dx));
        expect(laptopRect.center.dy, greaterThan(avatarRect.center.dy));

        // Status dot must always be last (topmost) child in PlushStatusOverlay Stack
        final Stack overlayStack = tester.widget<Stack>(
          find.descendant(
            of: find.byType(PlushStatusOverlay),
            matching: find.byType(Stack),
          ),
        );
        final Positioned lastChild = overlayStack.children.last as Positioned;
        expect(lastChild.right, equals(-1));
        expect(lastChild.bottom, equals(-1));

        // Verify zero legacy green ring DecoratedBox (Color(0xFF16A34A))
        final Iterable<DecoratedBox> allDecorated =
            tester.widgetList<DecoratedBox>(find.byType(DecoratedBox));
        for (final DecoratedBox box in allDecorated) {
          final Decoration dec = box.decoration;
          if (dec is BoxDecoration && dec.border is Border) {
            expect(
              (dec.border! as Border).top.color,
              isNot(equals(const Color(0xFF16A34A))),
            );
          }
        }

        // Transition to thinking -> 1:1 Desktop card-bg + border + shadow + 3 BfPalette.sky animated wave dots
        container.read(presenceProvider.notifier).applyPushJson(<String, Object?>{
          'bot_id': 201,
          'state_name': 'THINKING',
          'presence_seq': 11,
        });
        await tester.pump(const Duration(milliseconds: 180));
        expect(tester.binding.transientCallbackCount, greaterThan(0));
        expect(find.byKey(const Key('plush_working_bob')), findsOneWidget);
        expect(find.byKey(const Key('plush_prop_think')), findsOneWidget);
        final Container thinkBox =
            tester.widget<Container>(find.byKey(const Key('plush_prop_think')));
        final BoxDecoration thinkDec = thinkBox.decoration! as BoxDecoration;
        expect(thinkDec.color, equals(BfPalette.card(false)));
        expect(thinkDec.color, isNot(equals(BfPalette.sky)));
        expect(
          (thinkDec.border! as Border).top.color,
          equals(BfPalette.border(false)),
        );
        expect(thinkDec.boxShadow, isNotEmpty);

        // Thinking bubble sits at top-right (when no manager star)
        final Rect thinkRect =
            tester.getRect(find.byKey(const Key('plush_prop_think')));
        expect(thinkRect.center.dx, greaterThan(avatarRect.center.dx));
        expect(thinkRect.center.dy, lessThan(avatarRect.center.dy));

        for (int i = 0; i < 3; i += 1) {
          final Finder dotFinder = find.byKey(Key('plush_prop_think_dot_$i'));
          expect(dotFinder, findsOneWidget);
          final Container dotBox = tester.widget<Container>(dotFinder);
          expect((dotBox.decoration! as BoxDecoration).color, equals(BfPalette.sky));
        }
        expect(find.text('...'), findsNothing);

        // Steady / non-working states MUST immediately stop & dispose all tickers (0 idle burn)
        for (final (String stateName, int seq) in const <(String, int)>[
          ('WAITING_USER', 12),
          ('PAUSED', 13),
          ('OFFLINE', 14),
          ('ERROR', 15),
          ('IDLE', 16),
        ]) {
          container.read(presenceProvider.notifier).applyPushJson(<String, Object?>{
            'bot_id': 201,
            'state_name': stateName,
            'presence_seq': seq,
          });
          await tester.pump();
          expect(
            tester.binding.transientCallbackCount,
            equals(0),
            reason: 'state=$stateName must have 0 active tickers',
          );
          expect(
            find.byKey(const Key('plush_working_bob')),
            findsNothing,
            reason: 'state=$stateName must not bob',
          );
        }

        // Re-entering busy/thinking after idle must allocate a fresh ticker cleanly (no SingleTickerProvider crash)
        container.read(presenceProvider.notifier).applyPushJson(<String, Object?>{
          'bot_id': 201,
          'state_name': 'THINKING',
          'presence_seq': 17,
        });
        await tester.pump(const Duration(milliseconds: 120));
        expect(tester.binding.transientCallbackCount, greaterThan(0));
        expect(find.byKey(const Key('plush_working_bob')), findsOneWidget);
        expect(find.byKey(const Key('plush_prop_think')), findsOneWidget);
      },
    );

    testWidgets(
      'HomeCompactCard sub-Bots & center dock Manager Bot render unclipped working micro-props when busy/thinking',
      (WidgetTester tester) async {
        const ProjectItem proj = ProjectItem(
          id: 1,
          name: '移动项目',
          managerBotId: 10,
          stages: <ProjectStage>[],
        );
        const BotItem lead = BotItem(
          id: 10,
          projId: 1,
          groupId: 10,
          name: '主控Bot',
          roleTitle: '主控',
          vendorId: 'codex',
          modelId: 'gpt-5-codex',
          permMode: 'default',
          isManager: true,
          execDeviceId: 'dev-mac-1',
          bindEpoch: 1,
          accentColorValue: 0xFF5B8AF5,
        );
        final BotItem busySub = _makeBot(11, '忙碌研发');
        final BotItem idleSub = _makeBot(12, '空闲研发');
        final ProviderContainer container = ProviderContainer(
          overrides: <Override>[
            ...buildTestFixtureOverrides(),
            workspaceProvider.overrideWith(
              (Ref ref) => WorkspaceNotifier(
                WorkspaceState(
                  projects: const <ProjectItem>[proj],
                  groups: const <BotGroupItem>[],
                  bots: <BotItem>[lead, busySub, idleSub],
                  selectedProjectId: 1,
                  selectedBotId: 10,
                ),
              ),
            ),
          ],
        );
        addTearDown(container.dispose);

        container.read(presenceProvider.notifier).applyPushJson(<String, Object?>{
          'bot_id': 10,
          'state_name': 'THINKING',
          'presence_seq': 1,
        });
        container.read(presenceProvider.notifier).applyPushJson(<String, Object?>{
          'bot_id': 11,
          'state_name': 'STREAMING',
          'presence_seq': 2,
        });

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: Scaffold(
                body: Column(
                  children: <Widget>[
                    HomeCompactCard(
                      proj: proj,
                      leadBot: lead,
                      subBots: <BotItem>[busySub, idleSub],
                      onTap: () {},
                    ),
                    const Spacer(),
                    PhoneFloatingBottomDock(
                      selectedIndex: 2,
                      onSelectTab: (_) {},
                      todoCount: 0,
                    ),
                  ],
                ),
              ),
            ),
          ),
        );
        await tester.pump(const Duration(milliseconds: 120));

        // Lead thinking bubble appears on both HomeCompactCard and center dock Manager Bot
        expect(find.byKey(const Key('plush_prop_think')), findsNWidgets(2));
        // Busy sub-Bot on HomeCompactCard renders bottom-left laptop prop
        expect(
          find.descendant(
            of: find.byKey(const Key('home_compact_sub_11')),
            matching: find.byKey(const Key('plush_prop_laptop')),
          ),
          findsOneWidget,
        );
        // Resting center dock BlackholePortalWidget uses Clip.none so props are not horizontally clipped
        final ClipRect portalClip = tester.widget<ClipRect>(
          find.byKey(const Key('blackhole_portal_hclip')),
        );
        expect(portalClip.clipBehavior, equals(Clip.none));
      },
    );

    testWidgets('BotActivityGrid unifies on botStatusDisplayProvider and sky accent', (WidgetTester tester) async {
      final BotItem bot = _makeBot(202, '态势测试');
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(),
      );
      addTearDown(container.dispose);

      container.read(presenceProvider.notifier).applyPushJson(<String, Object?>{
        'bot_id': 202,
        'state_name': 'TOOL_CALLING',
        'presence_seq': 5,
      });

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            theme: buildBotFlowTheme(Brightness.light),
            home: Scaffold(
              body: BotActivityGrid(
                bots: <BotItem>[bot],
                onTapBot: (_) {},
              ),
            ),
          ),
        ),
      );
      await tester.pump(const Duration(milliseconds: 120));

      final Container dot =
          tester.widget<Container>(find.byKey(const Key('bot_grid_status_dot_202')));
      expect((dot.decoration! as BoxDecoration).color, equals(BfPalette.sky));
      expect(find.byKey(const Key('plush_prop_laptop')), findsOneWidget);
    });
  });

  group('W3-A Mobile Jank Isolation (J1/J2/J3)', () {
    testWidgets(
      '20 TOPIC_TURN_STREAM deltas for Bot A cause 0 rebuilds on Bot B status provider & row',
      (WidgetTester tester) async {
        final BotItem botA = _makeBot(301, '流式BotA');
        final BotItem botB = _makeBot(302, '空闲BotB');
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);

        int botBProviderReads = 0;
        container.listen<BotStatusDisplay>(
          botStatusDisplayProvider(botB.id),
          (BotStatusDisplay? prev, BotStatusDisplay next) {
            botBProviderReads += 1;
          },
        );

        int botBRowBuilds = 0;
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: Scaffold(
                body: Column(
                  children: <Widget>[
                    PhoneBotDirectoryRow(
                      bot: botA,
                      convId: 9001,
                      onTap: () {},
                      onMore: (_) {},
                    ),
                    Consumer(
                      builder: (BuildContext ctx, WidgetRef ref, Widget? _) {
                        botBRowBuilds += 1;
                        ref.watch(botStatusDisplayProvider(botB.id));
                        return PhoneBotDirectoryRow(
                          bot: botB,
                          convId: 9002,
                          onTap: () {},
                          onMore: (_) {},
                        );
                      },
                    ),
                  ],
                ),
              ),
            ),
          ),
        );
        await tester.pumpAndSettle();
        final int baselineBuilds = botBRowBuilds;

        for (int i = 1; i <= 20; i += 1) {
          container.read(chatProvider.notifier).applyTurnStreamPush(<String, Object?>{
            'conv_id': 9001,
            'bot_id': 301,
            'turn_id': 501,
            'event': 'delta',
            'phase': 'streaming',
            'delta': 'chunk-$i ',
          });
          await tester.pump();
        }

        expect(botBProviderReads, equals(0));
        expect(botBRowBuilds, equals(baselineBuilds));
      },
    );
  });
}
