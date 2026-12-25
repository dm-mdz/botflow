// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/adaptive_shell.dart';
import 'package:botflow_portable/layouts/phone/phone_shell.dart';
import 'package:botflow_portable/main.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/widgets/approval_library_widgets.dart';

import 'support/test_fixtures.dart';

void main() {
  test('portableContractSummary reports portable tier=1', () {
    final String summary = portableContractSummary();
    expect(summary, contains('tier=1'));
    expect(summary, contains('proto=3'));
  });

  testWidgets(
    'AdaptiveShell renders PhoneShell Option A across viewport resizes while preserving chat draft',
    (WidgetTester tester) async {
      tester.view.physicalSize = const Size(1024, 900);
      tester.view.devicePixelRatio = 1.0;
      addTearDown(tester.view.reset);

      final ValueNotifier<double> widthNotifier = ValueNotifier<double>(390.0);
      addTearDown(widthNotifier.dispose);

      await tester.pumpWidget(
        ProviderScope(
          overrides: buildTestFixtureOverrides(
            extra: <Override>[
              phoneTabIndexProvider.overrideWith((Ref ref) => 2),
            ],
          ),
          child: MaterialApp(
            home: ValueListenableBuilder<double>(
              valueListenable: widthNotifier,
              builder: (BuildContext context, double width, Widget? _) {
                return Center(
                  child: SizedBox(
                    width: width,
                    height: 800,
                    child: const AdaptiveShell(),
                  ),
                );
              },
            ),
          ),
        ),
      );

      // 1. Starts at Tab 2 PhoneMasterStage (pure Compact Mode) -> tapping project card opens manager chat (convId = 101).
      expect(find.byType(PhoneShell), findsOneWidget);
      expect(find.byKey(const Key('master_stage_hero_card')), findsNothing);
      expect(
        find.byKey(const Key('home_compact_card_101')),
        findsOneWidget,
      );
      await tester.tap(
        find.byKey(const Key('home_compact_card_101')),
      );
      await tester.pumpAndSettle();

      const String draftText = '视口缩放草稿不可丢失_2026';
      final Finder composerFinder =
          find.byKey(const Key('chat_composer_input_101'));
      expect(composerFinder, findsOneWidget);
      await tester.enterText(composerFinder, draftText);
      await tester.pump();

      // 2. Resize viewport -> stays in PhoneShell with exact draft preserved.
      widthNotifier.value = 520.0;
      await tester.pumpAndSettle();

      expect(find.byType(PhoneShell), findsOneWidget);
      final TextField resizedInput = tester.widget<TextField>(
        find.byKey(const Key('chat_composer_input_101')),
      );
      expect(resizedInput.controller?.text, equals(draftText));
    },
  );

  testWidgets('VaultSubView clears secret TextField immediately after submit',
      (WidgetTester tester) async {
    await tester.pumpWidget(
      ProviderScope(
        overrides: buildTestFixtureOverrides(),
        child: const MaterialApp(
          home: Scaffold(body: VaultSubView()),
        ),
      ),
    );

    await tester.enterText(find.byKey(const Key('vault_label_input')), '测试密钥');
    await tester.enterText(
      find.byKey(const Key('vault_secret_input')),
      'top-secret-passphrase-value',
    );
    await tester.tap(find.byKey(const Key('vault_submit_btn')));
    await tester.pumpAndSettle();

    final TextField secretField =
        tester.widget<TextField>(find.byKey(const Key('vault_secret_input')));
    expect(secretField.controller?.text, isEmpty);
    expect(find.text('测试密钥'), findsOneWidget);
  });
}
