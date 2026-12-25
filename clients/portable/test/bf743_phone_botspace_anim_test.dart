// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_muse_space.dart';
import 'package:botflow_portable/layouts/phone/phone_shell.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';

import 'support/test_fixtures.dart';

void main() {
  group('BF-743: Portrait-phone BotSpace top-down spring drop & bottom-up collapse overlay', () {
    Future<({ProviderContainer container, BotItem bot, int convId})>
        mountFullscreenChat(WidgetTester tester) async {
      tester.view.physicalSize = const Size(390, 844);
      tester.view.devicePixelRatio = 1.0;
      addTearDown(tester.view.reset);

      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(),
      );
      addTearDown(container.dispose);

      final WorkspaceState ws = container.read(workspaceProvider);
      final BotItem bot = ws.bots.first;
      final int convId =
          ws.findDirectConvIdForBot(bot) ?? ws.conversations.first.id;
      container.read(phoneFullScreenConvIdProvider.notifier).state = convId;
      container.read(workspaceProvider.notifier).selectConversation(convId);
      container.read(chatProvider.notifier).selectConversation(convId);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            theme: buildBotFlowTheme(Brightness.dark),
            home: const PhoneShell(),
          ),
        ),
      );
      await tester.pumpAndSettle();
      return (container: container, bot: bot, convId: convId);
    }

    testWidgets(
      '1. Open drops from top (dy < 0 -> 0), close collapses upward and unmounts only after reverse completes, preserving underlying chat state & draft',
      (WidgetTester tester) async {
        final ({ProviderContainer container, BotItem bot, int convId}) ctx =
            await mountFullscreenChat(tester);

        final Element chatElementBefore =
            tester.element(find.byType(PhoneFullscreenChatView));
        final Finder composerInput = find.byType(TextField).first;
        await tester.enterText(composerInput, 'BF-743 draft kept alive');
        await tester.pump();
        expect(find.text('BF-743 draft kept alive'), findsOneWidget);

        // Open BotSpace from fullscreen chat header avatar.
        await tester.tap(find.byKey(const Key('chat_center_bot_avatar')));
        await tester.pump();
        await tester.pump(const Duration(milliseconds: 50));

        // Mid-open: overlay mounted & sliding down from above top edge (dy < 0).
        expect(find.byKey(const Key('phone_bot_space_overlay')), findsOneWidget);
        expect(
          find.byKey(ValueKey<String>('phone_space_${ctx.bot.id}')),
          findsOneWidget,
        );
        final Offset midOpenTop =
            tester.getTopLeft(find.byKey(const Key('phone_bot_space_screen')));
        expect(midOpenTop.dy, lessThan(0.0));

        // Underlying PhoneFullscreenChatView remains mounted in the tree.
        expect(find.byType(PhoneFullscreenChatView), findsOneWidget);
        expect(
          identical(
            chatElementBefore,
            tester.element(find.byType(PhoneFullscreenChatView)),
          ),
          isTrue,
        );

        // Settle open animation -> lands flush at dy == 0.
        await tester.pumpAndSettle();
        final Offset settledOpenTop =
            tester.getTopLeft(find.byKey(const Key('phone_bot_space_screen')));
        expect(settledOpenTop.dy, closeTo(0.0, 0.5));

        // Close BotSpace -> collapses upward (dy < 0 while still mounted mid-reverse).
        await tester.tap(find.byKey(const Key('muse_space_back_btn')));
        await tester.pump();
        await tester.pump(const Duration(milliseconds: 120));
        expect(find.byKey(const Key('phone_bot_space_overlay')), findsOneWidget);
        final Offset midCloseTop =
            tester.getTopLeft(find.byKey(const Key('phone_bot_space_screen')));
        expect(midCloseTop.dy, lessThan(0.0));

        // After reverse completes -> overlay cleanly unmounts; same chat element & draft intact.
        await tester.pumpAndSettle();
        expect(find.byKey(const Key('phone_bot_space_overlay')), findsNothing);
        expect(
          find.byKey(ValueKey<String>('phone_space_${ctx.bot.id}')),
          findsNothing,
        );
        expect(ctx.container.read(phoneFullScreenConvIdProvider), equals(ctx.convId));
        expect(
          identical(
            chatElementBefore,
            tester.element(find.byType(PhoneFullscreenChatView)),
          ),
          isTrue,
        );
        final TextField fieldAfter = tester.widget<TextField>(composerInput);
        expect(fieldAfter.controller?.text, equals('BF-743 draft kept alive'));
      },
    );

    testWidgets(
      '2. System Back collapses overlay safely and absorbs double-Back during collapse without popping fullscreen chat',
      (WidgetTester tester) async {
        final ({ProviderContainer container, BotItem bot, int convId}) ctx =
            await mountFullscreenChat(tester);

        await tester.tap(find.byKey(const Key('chat_center_bot_avatar')));
        await tester.pumpAndSettle();
        expect(find.byKey(const Key('phone_bot_space_overlay')), findsOneWidget);

        // First system back starts reverse collapse.
        await tester.binding.handlePopRoute();
        await tester.pump();
        await tester.pump(const Duration(milliseconds: 90));
        expect(find.byKey(const Key('phone_bot_space_overlay')), findsOneWidget);
        expect(
          ctx.container.read(chatVisibilityGateProvider).botSpaceOpen,
          isFalse,
        );

        // Second rapid system back during collapse MUST be absorbed (no chat double-pop).
        await tester.binding.handlePopRoute();
        await tester.pumpAndSettle();

        expect(find.byKey(const Key('phone_bot_space_overlay')), findsNothing);
        expect(
          ctx.container.read(phoneFullScreenConvIdProvider),
          equals(ctx.convId),
        );
        expect(find.byType(PhoneFullscreenChatView), findsOneWidget);
      },
    );

    testWidgets(
      '3. Rapid re-tap mid-collapse smoothly interrupts reverse and re-opens without stuck overlay',
      (WidgetTester tester) async {
        final ({ProviderContainer container, BotItem bot, int convId}) ctx =
            await mountFullscreenChat(tester);

        await tester.tap(find.byKey(const Key('chat_center_bot_avatar')));
        await tester.pumpAndSettle();

        // Start collapsing.
        await tester.tap(find.byKey(const Key('muse_space_back_btn')));
        await tester.pump();
        await tester.pump(const Duration(milliseconds: 110));
        expect(find.byKey(const Key('phone_bot_space_overlay')), findsOneWidget);

        // Rapid re-entry mid-collapse via Bot avatar callback interrupts reverse cleanly.
        tester.widget<PhoneFullscreenChatView>(find.byType(PhoneFullscreenChatView)).onTapBotSpace();
        await tester.pumpAndSettle();

        // Overlay stayed mounted, recovered cleanly to dy == 0, and botSpaceOpen == true.
        expect(find.byKey(const Key('phone_bot_space_overlay')), findsOneWidget);
        expect(
          ctx.container.read(chatVisibilityGateProvider).botSpaceOpen,
          isTrue,
        );
        final Offset reopenedTop =
            tester.getTopLeft(find.byKey(const Key('phone_bot_space_screen')));
        expect(reopenedTop.dy, closeTo(0.0, 0.5));

        // Subsequent close still collapses & unmounts cleanly.
        await tester.tap(find.byKey(const Key('muse_space_back_btn')));
        await tester.pumpAndSettle();
        expect(find.byKey(const Key('phone_bot_space_overlay')), findsNothing);
        expect(
          ctx.container.read(chatVisibilityGateProvider).botSpaceOpen,
          isFalse,
        );
      },
    );

    testWidgets(
      '4. P1.1: Double-tap Close at 60/100/150ms NEVER closes underlying chat (3/3 conv preserved)',
      (WidgetTester tester) async {
        final ({ProviderContainer container, BotItem bot, int convId}) ctx =
            await mountFullscreenChat(tester);

        for (final int delayMs in const <int>[60, 100, 150]) {
          await tester.tap(find.byKey(const Key('chat_center_bot_avatar')));
          await tester.pumpAndSettle();
          expect(find.byKey(const Key('phone_bot_space_overlay')), findsOneWidget);

          final Offset closeCenter =
              tester.getCenter(find.byKey(const Key('muse_space_back_btn')));
          await tester.tapAt(closeCenter);
          await tester.pump();
          await tester.pump(Duration(milliseconds: delayMs));
          // Second rapid tap at exact top-left Close/chat_back_btn coords during collapse.
          await tester.tapAt(closeCenter);
          // Even direct chat onBack during collapse MUST be blocked by _closeFullScreenChat guard.
          tester.widget<PhoneFullscreenChatView>(find.byType(PhoneFullscreenChatView)).onBack();
          await tester.pumpAndSettle();

          expect(find.byKey(const Key('phone_bot_space_overlay')), findsNothing);
          expect(
            ctx.container.read(phoneFullScreenConvIdProvider),
            equals(ctx.convId),
            reason: 'Double-tap Close at ${delayMs}ms must keep fullscreen chat open',
          );
          expect(find.byType(PhoneFullscreenChatView), findsOneWidget);
        }
      },
    );

    testWidgets(
      '5. P1.2: Landscape 844x390 & tablet-width 1024x768 bypass portrait drop overlay animation',
      (WidgetTester tester) async {
        for (final Size vp in const <Size>[Size(844, 390), Size(1024, 768)]) {
          tester.view.physicalSize = vp;
          tester.view.devicePixelRatio = 1.0;

          final ProviderContainer container = ProviderContainer(
            overrides: buildTestFixtureOverrides(),
          );
          final WorkspaceState ws = container.read(workspaceProvider);
          final BotItem bot = ws.bots.first;
          final int convId =
              ws.findDirectConvIdForBot(bot) ?? ws.conversations.first.id;
          container.read(phoneFullScreenConvIdProvider.notifier).state = convId;
          container.read(workspaceProvider.notifier).selectConversation(convId);
          container.read(chatProvider.notifier).selectConversation(convId);

          await tester.pumpWidget(
            UncontrolledProviderScope(
              container: container,
              child: MaterialApp(
                key: ValueKey<String>('vp_${vp.width.toInt()}x${vp.height.toInt()}'),
                theme: buildBotFlowTheme(Brightness.dark),
                home: const PhoneShell(),
              ),
            ),
          );
          await tester.pumpAndSettle();

          await tester.tap(find.byKey(const Key('chat_center_bot_avatar')));
          await tester.pump();
          expect(
            find.byKey(ValueKey<String>('phone_space_${bot.id}')),
            findsOneWidget,
          );
          expect(
            find.byKey(const Key('phone_bot_space_overlay')),
            findsNothing,
            reason: 'Non-portrait $vp must not mount portrait drop overlay',
          );
          expect(
            tester.getTopLeft(find.byKey(const Key('phone_bot_space_screen'))).dy,
            closeTo(0.0, 0.5),
          );

          await tester.tap(find.byKey(const Key('muse_space_back_btn')));
          await tester.pump();
          expect(
            find.byKey(ValueKey<String>('phone_space_${bot.id}')),
            findsNothing,
          );
          container.dispose();
        }
        addTearDown(tester.view.reset);
      },
    );

    testWidgets(
      '6. P2: Opening BotSpace unfocuses hidden composer & ExcludeFocus blocks edits while preserving draft',
      (WidgetTester tester) async {
        await mountFullscreenChat(tester);

        final Finder composerInput = find.byType(TextField).first;
        await tester.tap(composerInput);
        await tester.pump();
        await tester.enterText(composerInput, 'draft-before-space');
        await tester.pump();
        final FocusNode? composerFocus =
            tester.widget<TextField>(composerInput).focusNode ??
                FocusManager.instance.primaryFocus;
        expect(composerFocus?.hasFocus, isTrue);

        // Open BotSpace -> primary focus cleared immediately; ExcludeFocus active on covered chat.
        await tester.tap(find.byKey(const Key('chat_center_bot_avatar')));
        await tester.pumpAndSettle();
        expect(composerFocus?.hasFocus, isFalse);
        expect(
          tester.widgetList<ExcludeFocus>(find.byType(ExcludeFocus)).any(
                (ExcludeFocus ef) => ef.excluding,
              ),
          isTrue,
        );

        // Close BotSpace -> original draft text intact.
        await tester.tap(find.byKey(const Key('muse_space_back_btn')));
        await tester.pumpAndSettle();
        expect(
          tester.widget<TextField>(composerInput).controller?.text,
          equals('draft-before-space'),
        );
      },
    );
  });
}
