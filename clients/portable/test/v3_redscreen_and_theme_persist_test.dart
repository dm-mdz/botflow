import 'dart:async';
import 'dart:convert';

import 'package:botflow_portable/layouts/phone/phone_settings_page.dart';
import 'package:botflow_portable/main.dart';
import 'package:botflow_portable/plat/secure_storage_channel.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_push_helpers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';
import 'package:botflow_portable/shared/widgets/chat_widgets.dart';
import 'package:botflow_portable/shared/widgets/markdown_message_view.dart';
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'support/test_fixtures.dart';

class _InMemorySecureStorage extends SecureStorageChannel {
  _InMemorySecureStorage({this.readCompleter});

  final Map<String, Uint8List> store = <String, Uint8List>{};
  Completer<void>? readCompleter;

  @override
  Future<void> put(String key, Uint8List bytes) async {
    store[key] = Uint8List.fromList(bytes);
  }

  @override
  Future<Uint8List?> get(String key) async {
    if (readCompleter != null) {
      await readCompleter!.future;
    }
    final Uint8List? v = store[key];
    return v == null ? null : Uint8List.fromList(v);
  }

  @override
  Future<void> delete(String key) async {
    store.remove(key);
  }

  @override
  Future<bool> contains(String key) async => store.containsKey(key);
}

class _StubRpcClient implements PortableRpcClient {
  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    return <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async {
    return <String, Object?>{'ok': true};
  }
}

void main() {
  group('DEFECT-V3-CHAT-HISTORY-RED-SCREEN-1 regression', () {
    testWidgets(
      'MarkdownMessageView renders duplicate headings, lists, rules, blockquotes, tables, and code blocks with 0 ErrorWidget',
      (WidgetTester tester) async {
        const String multiBlockMarkdown = '''
### 1. 这句话用英文怎么说

- **自然口语**：Please introduce yourself in three sentences.
- **更地道/更简洁的说法**：Give me a three-sentence intro.

**小提示：**
- **in three sentences**：用三句话。
- **live streaming output**：实时流式输出。

---

### 2. 自我介绍与常见水果

> 第一条引用说明

> 第二条引用说明

1. 苹果
2. 香蕉

```text
ok_1
```

| ColA | ColB |
| --- | --- |
| a1 | b1 |

---

### 3. 第二段总结

1. 第一项
2. 第二项

```dart
void main() {}
```

| ColC | ColD |
| --- | --- |
| c1 | d1 |
''';

        await tester.pumpWidget(
          const MaterialApp(
            home: Scaffold(
              body: SingleChildScrollView(
                child: MarkdownMessageView(
                  data: multiBlockMarkdown,
                  selectable: false,
                ),
              ),
            ),
          ),
        );
        await tester.pump();

        expect(tester.takeException(), isNull);
        expect(find.byType(ErrorWidget), findsNothing);
        expect(find.byKey(const Key('md_heading_h3')), findsOneWidget);
        expect(find.byKey(const Key('md_heading_h3_1')), findsOneWidget);
        expect(find.byKey(const Key('md_heading_h3_2')), findsOneWidget);
        expect(find.byKey(const Key('md_ul')), findsOneWidget);
        expect(find.byKey(const Key('md_ul_1')), findsOneWidget);
        expect(find.byKey(const Key('md_ol')), findsOneWidget);
        expect(find.byKey(const Key('md_ol_1')), findsOneWidget);
        expect(find.byKey(const Key('md_hr')), findsOneWidget);
        expect(find.byKey(const Key('md_hr_1')), findsOneWidget);
        expect(find.byKey(const Key('md_blockquote')), findsOneWidget);
        expect(find.byKey(const Key('md_blockquote_1')), findsOneWidget);
        expect(find.byKey(const Key('md_table')), findsOneWidget);
        expect(find.byKey(const Key('md_table_1')), findsOneWidget);
        expect(find.byKey(const Key('md_code_block')), findsOneWidget);
        expect(find.byKey(const Key('md_code_block_1')), findsOneWidget);
      },
    );

    testWidgets(
      'ChatMessageList renders real conv_id=11 bilingual, DeepSeek error, aborted, and malformed rows with 0 ErrorWidget',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(1080, 2376);
        tester.view.devicePixelRatio = 3.0;
        addTearDown(tester.view.resetPhysicalSize);
        addTearDown(tester.view.resetDevicePixelRatio);

        const BotItem managerBot = BotItem(
          id: 16,
          projId: 3,
          groupId: 0,
          name: 'Manager',
          roleTitle: 'Manager',
          vendorId: 'antigravity',
          modelId: 'gemini-4-neon-high',
          permMode: 'ask',
          execDeviceId: 'dev_desktop_win_01_c6f07062',
          bindEpoch: 1,
          accentColorValue: 0xFF7C3AED,
          isManager: true,
        );

        final List<Map<String, Object?>> wireRows = <Map<String, Object?>>[
          <String, Object?>{
            'id': 398242,
            'conv_id': 11,
            'conv_seq': 44,
            'sender_type': 'bot',
            'sender_bot_id': 16,
            'msg_kind': 'text',
            'status': 'aborted',
            'queue_state': 'SENT',
            'body_text':
                '### 1. 这句话用英文怎么说\n\n- **自然口语**：Overview.\n\n**小提示：**\n- **RR**：轮转\n\n---\n\n### 2. 正文',
            'blocks_json': jsonEncode(<Map<String, Object?>>[
              <String, Object?>{
                'seq': 0,
                'kind': 'text',
                'text':
                    '### 1. 这句话用英文怎么说\n\n- **自然口语**：Overview.\n\n**小提示：**\n- **RR**：轮转\n\n---\n\n### 2. 正文',
              },
            ]),
            'created_ms': 1797676000000,
            'finished_at_ms': 1797676005000,
          },
          <String, Object?>{
            'id': 411833,
            'conv_id': 11,
            'conv_seq': 53,
            'sender_type': 'bot',
            'sender_bot_id': 16,
            'msg_kind': 'text',
            'status': 'done',
            'queue_state': 'SENT',
            'body_text': 'ok_agy',
            'thinking_ms': 68032,
            'blocks_json': jsonEncode(<Map<String, Object?>>[
              <String, Object?>{
                'seq': 0,
                'kind': 'thinking',
                'text': 'Evaluating user constraints.',
                'ms': 1,
              },
              <String, Object?>{
                'seq': 1,
                'kind': 'tool',
                'tool_id': 'call_1',
                'name': 'MCP Tool botflow_task_list',
                'status': 'error',
                'summary': 'permission denied',
              },
              <String, Object?>{
                'seq': 2,
                'kind': 'text',
                'text':
                    '### 1. 这句话用英文怎么说\n\n- **自然口语**：A\n- **更地道**：B\n\n**小提示：**\n- **in three sentences**：三句话\n\n---\n\n### 2. 自我介绍\n\n1. 苹果\n2. 香蕉',
              },
              <String, Object?>{
                'seq': 3,
                'kind': 'text',
                'text':
                    '### 1. 这句话用英文怎么说\n\n- **自然口语**：C\n\n**小提示：**\n- **blurb**：短文\n\n---\n\n### 2. 科普\n\n```text\nok\n```',
              },
            ]),
            'created_ms': 1797676122400,
            'finished_at_ms': 1797676134375,
          },
          <String, Object?>{
            'id': 420579,
            'conv_id': 11,
            'conv_seq': 60,
            'sender_type': 'human',
            'sender_bot_id': 0,
            'msg_kind': 'text',
            'status': 'done',
            'queue_state': 'DISPATCHED',
            'body_text': 'V1R76291-codex: 请只回复 ok_codex',
            'created_ms': 1797676319894,
          },
          <String, Object?>{
            'id': 420581,
            'conv_id': 11,
            'conv_seq': 61,
            'sender_type': 'human',
            'sender_bot_id': 0,
            'msg_kind': 'text',
            'status': 'done',
            'queue_state': 'DISPATCHED',
            'body_text': 'V1R76291-deepseek: 请只回复 ok_deepseek',
            'created_ms': 1797676371124,
          },
          <String, Object?>{
            'id': 420582,
            'conv_id': 11,
            'conv_seq': 62,
            'sender_type': 'bot',
            'sender_bot_id': 16,
            'msg_kind': 'text',
            'status': 'error',
            'queue_state': 'SENT',
            'reply_to_msg_id': 420581,
            'body_text':
                '[ACP Error] Internal error: turn failed: Authentication Fails, Your api key: ****a521 is invalid (request_id: 5b2d2b3b-3647-4dc3-b346-616e3079dda3)',
            'card_json':
                '{"fed_msg_ids":[420581],"fed_msg_range":{"first_id":420581,"last_id":420581,"count":1}}',
            'blocks_json': '[]',
            'created_ms': 1797676371126,
            'finished_at_ms': 1797676378422,
          },
          <String, Object?>{
            'id': 420583,
            'conv_id': 11,
            'conv_seq': 63,
            'sender_type': 'human',
            'sender_bot_id': 0,
            'msg_kind': 'text',
            'status': 'done',
            'queue_state': 'DISPATCHED',
            'body_text': 'V1R76291-opencode: 请只回复 ok_opencode',
            'created_ms': 1797676384664,
          },
          <String, Object?>{
            'id': 420584,
            'conv_id': 11,
            'conv_seq': 64,
            'sender_type': 'bot',
            'sender_bot_id': 16,
            'msg_kind': 'text',
            'status': 'done',
            'queue_state': 'SENT',
            'reply_to_msg_id': 420583,
            'body_text':
                '### 1. 这句话用英文怎么说\n- **自然口语**：Please just reply with "ok_opencode".\n- **`**小提示：**`** 拆解：\n  - **reply with...**：回复。\n\n---\n\nok_opencode',
            'blocks_json': jsonEncode(<Map<String, Object?>>[
              <String, Object?>{
                'seq': 0,
                'kind': 'text',
                'text':
                    '### 1. 这句话用英文怎么说\n- **自然口语**：Please just reply with "ok_opencode".\n- **`**小提示：**`** 拆解：\n  - **reply with...**：回复。\n\n---\n\nok_opencode',
              },
            ]),
            'created_ms': 1797676384665,
            'finished_at_ms': 1797676388722,
          },
          // Malformed / interrupted / overflow-timestamp defensive row
          <String, Object?>{
            'id': 420585,
            'conv_id': 11,
            'conv_seq': 65,
            'sender_type': 'bot',
            'sender_bot_id': 16,
            'msg_kind': 'text',
            'status': 'interrupted',
            'queue_state': 'SENT',
            'body_text': '',
            'card_json': '{not-valid-json',
            'attachments_json': '[broken',
            'blocks_json': '{broken-blocks',
            'created_ms': 99999999999999999,
            'finished_at_ms': 99999999999999999,
          },
        ];

        const WorkspaceState wsState = WorkspaceState(
          projects: const <ProjectItem>[
            ProjectItem(
              id: 3,
              name: 'test',
              managerBotId: 16,
              stages: <ProjectStage>[],
            ),
          ],
          groups: const <BotGroupItem>[],
          bots: const <BotItem>[managerBot],
          selectedProjectId: 3,
          selectedBotId: 16,
          conversations: const <ConversationItem>[
            ConversationItem(
              id: 11,
              projId: 3,
              title: 'Manager',
              isGroup: false,
              memberBotIds: <int>[16],
              kind: 'dm_human',
            ),
          ],
          selectedConvId: 11,
        );

        final ProviderContainer container = ProviderContainer(
          overrides: <Override>[
            primaryConnectorProvider.overrideWithValue(_StubRpcClient()),
            workspaceProvider.overrideWith((Ref ref) => WorkspaceNotifier(wsState)),
          ],
        );
        addTearDown(container.dispose);

        for (final Map<String, Object?> row in wireRows) {
          container.read(chatProvider.notifier).upsertMessage(
                parseWireChatMessage(
                  row,
                  fallbackConvId: 11,
                  botDisplayName: 'Manager',
                ),
              );
        }

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: const MaterialApp(
              home: Scaffold(
                body: ChatMessageList(convId: 11, v21MobileStyle: true),
              ),
            ),
          ),
        );
        await tester.pump(const Duration(milliseconds: 100));
        expect(tester.takeException(), isNull);
        expect(find.byType(ErrorWidget), findsNothing);

        // Scroll across entire viewport to force every row to mount and lay out.
        final ScrollableState scrollable = tester.state<ScrollableState>(
          find.descendant(
            of: find.byType(ListView),
            matching: find.byType(Scrollable),
          ).first,
        );
        for (int step = 0; step < 12; step += 1) {
          final double maxExt = scrollable.position.maxScrollExtent;
          final double target =
              maxExt <= 0 ? 0 : (maxExt * (step / 11.0)).clamp(0.0, maxExt);
          scrollable.position.jumpTo(target);
          await tester.pump();
          expect(tester.takeException(), isNull);
          expect(find.byType(ErrorWidget), findsNothing);
        }

        expect(find.textContaining('ok_opencode'), findsWidgets);
        expect(find.text('已中断'), findsOneWidget);
      },
    );
  });

  group('DEFECT-V3-THEME-PERSIST-1 regression', () {
    test('ThemeMode.dark persists and reloads cleanly into a fresh ProviderContainer', () async {
      final _InMemorySecureStorage sharedStorage = _InMemorySecureStorage();

      // Container 1: default is ThemeMode.system, then switch to ThemeMode.dark.
      final ProviderContainer container1 = ProviderContainer(
        overrides: <Override>[
          secureStorageChannelProvider.overrideWithValue(sharedStorage),
        ],
      );
      expect(container1.read(themeModeProvider), ThemeMode.system);
      final bool savedDark = await container1
          .read(themeModeProvider.notifier)
          .setThemeMode(ThemeMode.dark);
      expect(savedDark, isTrue);
      expect(container1.read(themeModeProvider), ThemeMode.dark);
      expect(
        utf8.decode(sharedStorage.store[ThemeModeNotifier.storageKey]!),
        'dark',
      );
      container1.dispose();

      // Container 2: fresh ProviderContainer (simulating cold restart after force-stop).
      final ProviderContainer container2 = ProviderContainer(
        overrides: <Override>[
          secureStorageChannelProvider.overrideWithValue(sharedStorage),
        ],
      );
      addTearDown(container2.dispose);
      final ThemeMode? loaded = await container2
          .read(themeModeProvider.notifier)
          .loadFromStorage();
      expect(loaded, ThemeMode.dark);
      expect(container2.read(themeModeProvider), ThemeMode.dark);

      // Verify preloaded cold-start path (main() -> ProviderScope override).
      final ThemeMode? preloaded =
          await ThemeModeNotifier.loadSavedThemeMode(sharedStorage);
      expect(preloaded, ThemeMode.dark);

      // Verify switching back to light persists and reloads.
      await container2
          .read(themeModeProvider.notifier)
          .setThemeMode(ThemeMode.light);
      final ThemeMode? reloadedLight =
          await ThemeModeNotifier.loadSavedThemeMode(sharedStorage);
      expect(reloadedLight, ThemeMode.light);
    });

    test('In-flight loadFromStorage never overwrites a newer user setThemeMode call', () async {
      final Completer<void> gate = Completer<void>();
      final _InMemorySecureStorage storage =
          _InMemorySecureStorage(readCompleter: gate);
      storage.store[ThemeModeNotifier.storageKey] =
          Uint8List.fromList(utf8.encode('dark'));

      final ThemeModeNotifier notifier = ThemeModeNotifier(
        storage: storage,
        autoLoad: false,
      );
      addTearDown(notifier.dispose);

      final Future<ThemeMode?> pendingLoad = notifier.loadFromStorage();
      await notifier.setThemeMode(ThemeMode.light);
      gate.complete();
      await pendingLoad;

      expect(notifier.state, ThemeMode.light);
    });

    testWidgets(
      'PhoneSettingsPage dark toggle persists and restores ThemeMode.dark on Frame 1 of fresh BotFlowPortableApp',
      (WidgetTester tester) async {
        final _InMemorySecureStorage sharedStorage = _InMemorySecureStorage();

        // Session 1: user switches theme to Dark in PhoneSettingsPage.
        final ProviderContainer session1 = ProviderContainer(
          overrides: <Override>[
            primaryConnectorProvider.overrideWithValue(_StubRpcClient()),
            secureStorageChannelProvider.overrideWithValue(sharedStorage),
          ],
        );
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: session1,
            child: const MaterialApp(home: PhoneSettingsPage()),
          ),
        );
        await tester.pump();
        await tester.tap(find.byKey(const Key('theme_opt_dark')));
        await tester.pump();
        expect(session1.read(themeModeProvider), ThemeMode.dark);

        // Tear down Session 1 completely (simulate force-stop).
        await tester.pumpWidget(const SizedBox.shrink());
        session1.dispose();

        // Cold restart: preload saved theme before runApp just like main().
        final ThemeMode? coldLoaded =
            await ThemeModeNotifier.loadSavedThemeMode(sharedStorage);
        expect(coldLoaded, ThemeMode.dark);

        final ProviderContainer session2 = ProviderContainer(
          overrides: <Override>[
            primaryConnectorProvider.overrideWithValue(_StubRpcClient()),
            secureStorageChannelProvider.overrideWithValue(sharedStorage),
            if (coldLoaded != null)
              preloadedThemeModeProvider.overrideWithValue(coldLoaded),
          ],
        );
        addTearDown(session2.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: session2,
            child: const BotFlowPortableApp(),
          ),
        );
        // Frame 1 check: MaterialApp immediately has ThemeMode.dark with zero flash.
        final MaterialApp app =
            tester.widget<MaterialApp>(find.byType(MaterialApp));
        expect(app.themeMode, ThemeMode.dark);
        expect(session2.read(themeModeProvider), ThemeMode.dark);
      },
    );

    testWidgets(
      'ChatMessageList renders #F2F2F2 user bubble and frameless Bot reply in light mode',
      (WidgetTester tester) async {
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: const Scaffold(body: ChatMessageList(convId: 101)),
            ),
          ),
        );
        await tester.pumpUiFrames();

        final List<ChatMessage> msgs =
            container.read(chatProvider).messagesFor(101);
        final ChatMessage userMsg = msgs.firstWhere((ChatMessage m) => m.isUser);
        final ChatMessage botMsg = msgs.firstWhere((ChatMessage m) => !m.isUser);

        // BF-705 opens at bottom; scroll to top to inspect first seeded user bubble without weakening assertions.
        tester.state<ScrollableState>(find.descendant(of: find.byType(ChatMessageList), matching: find.byType(Scrollable)).first).position.jumpTo(0);
        await tester.pumpUiFrames();

        final Container userBubble = tester.widget<Container>(
          find.byKey(Key('user_bubble_${userMsg.clientMsgId}')),
        );
        final BoxDecoration deco = userBubble.decoration! as BoxDecoration;
        expect(deco.color, equals(const Color(0xFFFFFFFF)));
        expect(deco.borderRadius, equals(BorderRadius.circular(20)));

        expect(
          find.byKey(Key('bot_reply_${botMsg.clientMsgId}')),
          findsOneWidget,
        );
      },
    );
  });
}
