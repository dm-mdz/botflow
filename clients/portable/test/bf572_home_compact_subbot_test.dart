import 'dart:io';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/widgets/home_compact_card.dart';

BotItem _mkBot(int id, String name, {bool isManager = false}) => BotItem(
      id: id, projId: 1, groupId: 1, name: name, roleTitle: isManager ? '主控' : '成员',
      vendorId: 'claude', modelId: 'claude-sonnet-4-5', permMode: 'default',
      execDeviceId: 'dev-mac', bindEpoch: 1, accentColorValue: 0xFF2563EB, isManager: isManager,
    );

void main() {
  group('TC-W6-572-L1-03: HomeCompactCard sub-Bot direct tap, status labels & +N expand', () {
    testWidgets('tapping a sub-Bot capsule opens that sub-Bot directly without triggering lead onTap, and +N expands in place', (WidgetTester tester) async {
      const ProjectItem proj = ProjectItem(
        id: 1,
        name: 'BotFlow W6',
        managerBotId: 10,
        stages: <ProjectStage>[
          ProjectStage(id: 's1', title: '施工', completed: false),
        ],
      );
      final BotItem lead = _mkBot(10, '总监Bot', isManager: true);
      final List<BotItem> subs = <BotItem>[
        _mkBot(11, '架构Bot'),
        _mkBot(12, '核心CBot'),
        _mkBot(13, '前端Bot'),
        _mkBot(14, '便携Bot'),
        _mkBot(15, '测试Bot'),
        _mkBot(16, '质检Bot'),
      ];

      int leadTapCount = 0;
      BotItem? tappedSub;

      await tester.pumpWidget(
        ProviderScope(
          overrides: <Override>[
            presenceProvider.overrideWith(
              (Ref ref) => PresenceNotifier(
                const PresenceState(
                  entries: <int, BotPresenceEntry>{
                    12: BotPresenceEntry(
                      botId: 12,
                      status: BotPresenceStatus.streaming,
                      presenceSeq: 1,
                      execDeviceId: 'dev-mac',
                    ),
                  },
                ),
              ),
            ),
          ],
          child: MaterialApp(
            home: Scaffold(
              body: SingleChildScrollView(
                child: HomeCompactCard(
                  proj: proj,
                  leadBot: lead,
                  subBots: subs,
                  onTap: () => leadTapCount += 1,
                  onTapSubBot: (BotItem b) => tappedSub = b,
                ),
              ),
            ),
          ),
        ),
      );

      // Displays Project Name as primary title, shows compact 5-avatar stack with +1 overflow,
      // and omits noisy sub-Bot name/status text clutter on the mobile board.
      expect(find.text('BotFlow W6'), findsOneWidget);
      expect(find.byKey(const Key('home_compact_roster_1')), findsOneWidget);
      expect(find.byKey(const Key('home_compact_sub_12')), findsOneWidget);
      expect(find.byKey(const Key('home_compact_sub_15')), findsOneWidget);
      expect(find.byKey(const Key('home_compact_sub_16')), findsNothing);
      expect(find.text('核心CBot'), findsNothing);
      expect(find.byKey(const Key('home_compact_more_1')), findsOneWidget);
      expect(find.text('+1'), findsOneWidget);

      // Tapping sub-Bot 12 directly opens sub-Bot 12 without firing lead onTap.
      await tester.tap(find.byKey(const Key('home_compact_sub_12')));
      await tester.pump();
      expect(tappedSub?.id, 12);
      expect(leadTapCount, 0);

      // Tapping +1 expands all 6 sub-Bots in place and toggles label to 收起.
      await tester.tap(find.byKey(const Key('home_compact_more_1')));
      await tester.pump();
      expect(find.byKey(const Key('home_compact_sub_16')), findsOneWidget);
      expect(find.text('收起'), findsOneWidget);
      expect(leadTapCount, 0);

      // Tapping newly expanded sub-Bot 16 opens sub-Bot 16.
      await tester.tap(find.byKey(const Key('home_compact_sub_16')));
      await tester.pump();
      expect(tappedSub?.id, 16);
      expect(leadTapCount, 0);
    });

    test('enforces line budget for home_compact_card.dart', () {
      final int lines = File('lib/shared/widgets/home_compact_card.dart').readAsLinesSync().length;
      expect(lines, lessThanOrEqualTo(435));
    });
  });
}
