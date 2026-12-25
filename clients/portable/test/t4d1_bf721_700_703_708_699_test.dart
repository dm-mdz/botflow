import 'dart:async';
import 'dart:convert';
import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_bots_tab.dart';
import 'package:botflow_portable/layouts/phone/phone_fullscreen_chat_view.dart';
import 'package:botflow_portable/layouts/phone/phone_settings_page.dart';
import 'package:botflow_portable/plat/audio_record_channel.dart';
import 'package:botflow_portable/plat/secure_storage_channel.dart';
import 'package:botflow_portable/shared/proto/gen/wire.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_push_wire_parser.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/cluster_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_linear_icons.dart';
import 'package:botflow_portable/shared/widgets/chat_offline_pending_strip.dart';
import 'package:botflow_portable/shared/widgets/chat_widgets.dart';
import 'package:botflow_portable/shared/widgets/composer_model_popover_footer.dart';
import 'package:botflow_portable/shared/widgets/composer_perm_popover.dart';
import 'package:botflow_portable/shared/widgets/phone_composer_chrome.dart';
import 'package:botflow_portable/shared/widgets/plush_avatar.dart';
import 'package:botflow_portable/shared/widgets/system_notice_card.dart';
import 'package:botflow_portable/shared/widgets/voice_capsule_glow_painter.dart';
import 'package:botflow_portable/shared/widgets/voice_record_button.dart';
import 'package:botflow_portable/shared/widgets/voice_wave_painter.dart';

import 'support/test_fixtures.dart';

class _MemStorage extends SecureStorageChannel {
  _MemStorage() : super(channel: const MethodChannel('bf.test/t4d1_mem'));

  final Map<String, Uint8List> store = <String, Uint8List>{};

  @override
  Future<void> put(String key, Uint8List value) async {
    store[key] = Uint8List.fromList(value);
  }

  @override
  Future<Uint8List?> get(String key) async {
    final Uint8List? raw = store[key];
    return raw == null ? null : Uint8List.fromList(raw);
  }
}

class _StubRpc implements PortableRpcClient {
  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    if (method == 'voice.asr.config.get') {
      return const <String, Object?>{'ok': true, 'enabled': true};
    }
    return const <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async =>
      const <String, Object?>{'ok': true};
}

/// Minimal spy [Canvas] recording `drawPath` & `drawRRect` calls (`M37` & `BF-699`).
class _RecordingCanvas implements Canvas {
  final List<({Path path, PaintingStyle style})> drawnPaths =
      <({Path path, PaintingStyle style})>[];
  final List<({RRect rrect, Paint paint})> drawnRRects =
      <({RRect rrect, Paint paint})>[];

  @override
  void drawPath(Path path, Paint paint) {
    drawnPaths.add((path: path, style: paint.style));
  }

  @override
  void drawRRect(RRect rrect, Paint paint) {
    drawnRRects.add((rrect: rrect, paint: paint));
  }

  @override
  dynamic noSuchMethod(Invocation invocation) => null;
}

class _ControllableAudioBridge implements AudioRecordBridge {
  final StreamController<AudioPcmChunk> _ctrl =
      StreamController<AudioPcmChunk>.broadcast();
  int startCount = 0;
  int stopCount = 0;

  void emitPcmLevel(double amplitude0to1) {
    final Int16List samples = Int16List(320);
    final int val = (amplitude0to1.clamp(0.0, 1.0) * 32000).round();
    for (int i = 0; i < samples.length; i += 1) {
      samples[i] = i.isEven ? val : -val;
    }
    _ctrl.add(
      AudioPcmChunk(
        bytes: samples.buffer.asUint8List(),
        sampleRate: 16000,
        rms: amplitude0to1.clamp(0.0, 1.0),
      ),
    );
  }

  void emitSilenceSeconds(int seconds) {
    final Uint8List silent1s = Uint8List(32000);
    for (int i = 0; i < seconds; i += 1) {
      _ctrl.add(
        AudioPcmChunk(
          bytes: silent1s,
          sampleRate: 16000,
          rms: 0.0,
        ),
      );
    }
  }

  @override
  Future<bool> hasPermission() async => true;

  @override
  Future<bool> requestPermission() async => true;

  @override
  Future<void> start({int sampleRate = AudioRecordChannel.defaultSampleRate}) async {
    startCount += 1;
  }

  @override
  Future<void> stop() async {
    stopCount += 1;
  }

  @override
  Stream<AudioPcmChunk> get pcmStream => _ctrl.stream;

  Future<void> dispose() => _ctrl.close();
}

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('[BF-721] System notice display mode (expand / collapse / hide) & M35 breaker wire parity', () {
    test('M35: REAL live push & 5911 history payloads preserve card_json.reason=boot_resume_breaker and stay critical', () {
      // Exact live push wire shape (`bf_biz_chat_resume.c:234-236,287-291` & `msg_pipe.c:572-595`):
      // queue_state='SENT', no synthetic msg_status field.
      final Map<String, Object?> liveBreakerPush = <String, Object?>{
        'msg_id': 9101,
        'conv_id': 101,
        'conv_seq': 50,
        'sender_type': 'system',
        'sender_bot_id': 0,
        'msg_kind': 'system',
        'body_text': '上次自动续跑仍被中断，为防死循环已暂停自动恢复，请核查后点击继续',
        'card_json': '{"reason":"boot_resume_breaker"}',
        'attachments_json': '[]',
        'queue_state': 'SENT',
        'created_ms': 1766500000000,
      };
      // Exact cold 5911 history wire shape (`bf_rpc_proxy_chat.c:1033-1044`):
      // numeric queue_state=0 (BF_QSTATE_SENT), status='done'.
      final Map<String, Object?> cold5911Breaker = <String, Object?>{
        'msg_id': 9102,
        'conv_id': 101,
        'conv_seq': 51,
        'sender_type': 'system',
        'sender_bot_id': 0,
        'msg_kind': 'system',
        'body_text': '上次自动续跑仍被中断，为防死循环已暂停自动恢复，请核查后点击继续',
        'card_json': '{"reason":"boot_resume_breaker"}',
        'attachments_json': '[]',
        'queue_state': 0,
        'status': 'done',
        'created_ms': 1766500001000,
      };
      final Map<String, Object?> ordinaryBatchNotice = <String, Object?>{
        'msg_id': 9103,
        'conv_id': 101,
        'conv_seq': 52,
        'sender_type': 'system',
        'sender_bot_id': 0,
        'msg_kind': 'system',
        'body_text': '[批次提审汇总 #12] 进度 2/2\n- #40572 [bot=86894] Portable UX (REVIEW): done',
        'card_json': '{}',
        'queue_state': 0,
        'status': 'done',
        'created_ms': 1766500002000,
      };

      final ChatMessage liveMsg = parseWireChatMessage(liveBreakerPush, fallbackConvId: 101);
      final ChatMessage coldMsg = parseWireChatMessage(cold5911Breaker, fallbackConvId: 101);
      final ChatMessage ordMsg = parseWireChatMessage(ordinaryBatchNotice, fallbackConvId: 101);

      expect(liveMsg.cardReason, equals('boot_resume_breaker'));
      expect(liveMsg.isSystemMessage, isTrue);
      expect(isCriticalSystemNotice(liveMsg), isTrue);
      expect(isHideableOrdinarySystemNotice(liveMsg), isFalse);

      expect(coldMsg.cardReason, equals('boot_resume_breaker'));
      expect(coldMsg.isSystemMessage, isTrue);
      expect(isCriticalSystemNotice(coldMsg), isTrue);
      expect(isHideableOrdinarySystemNotice(coldMsg), isFalse);

      expect(ordMsg.isSystemMessage, isTrue);
      expect(isCriticalSystemNotice(ordMsg), isFalse);
      expect(isHideableOrdinarySystemNotice(ordMsg), isTrue);

      // B1 Dart parity: ALL 7 protected card_json.kind values preserved & protected
      // across BOTH live push (queue_state:'SENT') AND cold 5911 history (numeric queue_state:0, status:'done')
      // even when body_text has ZERO critical keywords!
      const List<String> protectedKinds = <String>[
        'approval',
        'decision',
        'task_decision',
        'takeover',
        'breaker',
        'error',
        'auth_required',
      ];
      int seq = 60;
      for (final String kind in protectedKinds) {
        final ChatMessage liveKind = parseWireChatMessage(
          <String, Object?>{
            'msg_id': 9200 + seq,
            'conv_id': 101,
            'conv_seq': seq++,
            'sender_type': 'system',
            'sender_bot_id': 0,
            'msg_kind': 'system',
            'body_text': '常规中性提示文案',
            'card_json': '{"kind":"$kind"}',
            'attachments_json': '[]',
            'queue_state': 'SENT',
            'created_ms': 1766500010000 + seq,
          },
          fallbackConvId: 101,
        );
        final ChatMessage coldKind = parseWireChatMessage(
          <String, Object?>{
            'msg_id': 9200 + seq,
            'conv_id': 101,
            'conv_seq': seq++,
            'sender_type': 'system',
            'sender_bot_id': 0,
            'msg_kind': 'system',
            'body_text': '常规中性提示文案',
            'card_json': '{"kind":"$kind"}',
            'attachments_json': '[]',
            'queue_state': 0,
            'status': 'done',
            'created_ms': 1766500010000 + seq,
          },
          fallbackConvId: 101,
        );
        expect(liveKind.cardKind, equals(kind));
        expect(liveKind.isSystemMessage, isTrue);
        expect(isCriticalSystemNotice(liveKind), isTrue, reason: 'live $kind must be critical');
        expect(isHideableOrdinarySystemNotice(liveKind), isFalse);

        expect(coldKind.cardKind, equals(kind));
        expect(coldKind.isSystemMessage, isTrue);
        expect(isCriticalSystemNotice(coldKind), isTrue, reason: '5911 $kind must be critical');
        expect(isHideableOrdinarySystemNotice(coldKind), isFalse);
      }
    });

    testWidgets('ChatMessageList hide mode hides ordinary notice while keeping live & 5911 breaker SystemNoticeCards visible; collapse mode toggles in-place',
        (WidgetTester tester) async {
      final _MemStorage storage = _MemStorage();
      const ChatMessage ordinary = ChatMessage(
        convId: 101,
        convSeq: 1,
        msgId: 1,
        clientMsgId: 'ord_sys_1',
        senderName: 'BotFlow 系统',
        isUser: false,
        isSystem: true,
        msgKind: 'system',
        content: '[批次提审汇总 #8] 进度 1/2\n- #101 [bot=10] Task A (REVIEW): ok',
        createdAtMs: 1766500000000,
      );
      final ChatMessage liveBreaker = parseWireChatMessage(
        const <String, Object?>{
          'msg_id': 2,
          'conv_id': 101,
          'conv_seq': 2,
          'sender_type': 'system',
          'msg_kind': 'system',
          'body_text': '上次自动续跑仍被中断，为防死循环已暂停自动恢复，请核查后点击继续',
          'card_json': '{"reason":"boot_resume_breaker"}',
          'queue_state': 'SENT',
          'created_ms': 1766500001000,
        },
        fallbackConvId: 101,
      );
      final ChatMessage coldBreaker = parseWireChatMessage(
        const <String, Object?>{
          'msg_id': 3,
          'conv_id': 101,
          'conv_seq': 3,
          'sender_type': 'system',
          'msg_kind': 'system',
          'body_text': '自定义熔断提示文本',
          'card_json': '{"reason":"boot_resume_breaker"}',
          'queue_state': 0,
          'status': 'done',
          'created_ms': 1766500002000,
        },
        fallbackConvId: 101,
      );

      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: _StubRpc(),
          extra: <Override>[
            secureStorageChannelProvider.overrideWithValue(storage),
            chatProvider.overrideWith(
              (Ref ref) => ChatNotifier(
                const ChatState.empty().copyWith(
                  activeConvId: 101,
                  messagesByConv: <int, List<ChatMessage>>{
                    101: <ChatMessage>[ordinary, liveBreaker, coldBreaker],
                  },
                ),
                rpc: _StubRpc(),
              ),
            ),
            systemNoticeModeProvider.overrideWith(
              (Ref ref) => SystemNoticeModeNotifier(
                storage: storage,
                preloadedMode: SystemNoticeDisplayMode.collapse,
                autoLoad: false,
              ),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(
            home: Scaffold(body: ChatMessageList(convId: 101, v21MobileStyle: true)),
          ),
        ),
      );
      await tester.pump();

      // Collapse mode: ordinary collapses to 1-line bar; critical breakers stay expanded.
      expect(find.byKey(const Key('system_notice_collapsed_ord_sys_1')), findsOneWidget);
      expect(find.byKey(Key('system_notice_card_${liveBreaker.clientMsgId}')), findsOneWidget);
      expect(find.byKey(Key('system_notice_card_${coldBreaker.clientMsgId}')), findsOneWidget);

      // Tap collapsed ordinary notice -> expands in-place + shows 收起; global pref stays collapse.
      await tester.tap(find.byKey(const Key('system_notice_collapsed_ord_sys_1')));
      await tester.pump();
      expect(find.byKey(const Key('system_notice_card_ord_sys_1')), findsOneWidget);
      expect(find.byKey(const Key('system_notice_collapse_btn_ord_sys_1')), findsOneWidget);
      expect(container.read(systemNoticeModeProvider), equals(SystemNoticeDisplayMode.collapse));

      await tester.tap(find.byKey(const Key('system_notice_collapse_btn_ord_sys_1')));
      await tester.pump();
      expect(find.byKey(const Key('system_notice_collapsed_ord_sys_1')), findsOneWidget);

      // Hide mode: ordinary disappears completely; BOTH live & 5911 breaker SystemNoticeCards stay visible!
      await container.read(systemNoticeModeProvider.notifier).setMode(SystemNoticeDisplayMode.hide);
      await tester.pump();
      expect(find.byKey(const Key('system_notice_card_ord_sys_1')), findsNothing);
      expect(find.byKey(const Key('system_notice_collapsed_ord_sys_1')), findsNothing);
      expect(find.byKey(Key('system_notice_card_${liveBreaker.clientMsgId}')), findsOneWidget);
      expect(find.byKey(Key('system_notice_card_${coldBreaker.clientMsgId}')), findsOneWidget);
    });

    testWidgets('PhoneSettingsPage renders settings_system_notice_mode and persists across cold restart',
        (WidgetTester tester) async {
      final _MemStorage storage = _MemStorage();
      final ProviderContainer c1 = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: _StubRpc(),
          extra: <Override>[
            secureStorageChannelProvider.overrideWithValue(storage),
            systemNoticeModeProvider.overrideWith(
              (Ref ref) => SystemNoticeModeNotifier(storage: storage, autoLoad: false),
            ),
          ],
        ),
      );
      addTearDown(c1.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: c1,
          child: const MaterialApp(home: PhoneSettingsPage()),
        ),
      );
      await tester.pumpAndSettle();

      expect(find.byKey(const Key('settings_system_notice_mode')), findsOneWidget);
      await tester.tap(find.byKey(const Key('sys_notice_opt_hide')));
      await tester.pumpAndSettle();
      expect(c1.read(systemNoticeModeProvider), equals(SystemNoticeDisplayMode.hide));
      expect(utf8.decode(storage.store[SystemNoticeModeNotifier.storageKey]!), equals('hide'));

      // Cold restart reload via loadSavedMode
      final SystemNoticeDisplayMode? reloaded =
          await SystemNoticeModeNotifier.loadSavedMode(storage);
      expect(reloaded, equals(SystemNoticeDisplayMode.hide));
    });
  });

  group('[BF-700] Queued pending strip tap-to-expand + B2 post-Scaffold real ChatComposerBar IME=320dp (360dp & 320dp)', () {
    testWidgets('B2: real Scaffold + real ChatComposerBar at 360dp AND 320dp with 320dp open IME: 0 overflow, strip<=cap, composer hit-tested, all 6 actions tapped',
        (WidgetTester tester) async {
      const BotItem bot = BotItem(
        id: 10,
        projId: 1,
        groupId: 0,
        name: 'CodexBot',
        roleTitle: '研发',
        vendorId: 'codex',
        modelId: 'gpt-5.4',
        permMode: 'default',
        execDeviceId: 'dev-1',
        bindEpoch: 1,
        accentColorValue: 0xFF5B8AF5,
      );

      for (final Size viewport in const <Size>[Size(360, 780), Size(320, 640)]) {
        await tester.binding.setSurfaceSize(viewport);
        final List<int> promoted = <int>[];
        final List<String> withdrawn = <String>[];
        final List<QueuedMessage> items = List<QueuedMessage>.generate(
          3,
          (int i) => QueuedMessage(
            queueId: 'q_${i + 1}',
            convId: 101,
            msgId: 500 + i,
            clientMsgId: 'cli_${i + 1}',
            text: '第 ${i + 1} 条超长排队消息\n第二行详细执行说明：验证软键盘弹出 320dp 时同时展开多条消息与多附件不会溢出裁切输入框\n第三行补充细节',
            enqueuedAtMs: DateTime.now().millisecondsSinceEpoch - (i * 15000),
            attachments: <ChatAttachmentRef>[
              ChatAttachmentRef(
                attachmentId: 'a_${i}_1',
                fileName: 'report_long_filename_${i + 1}.pdf',
                mimeType: 'application/pdf',
                sizeBytes: 24576,
              ),
              ChatAttachmentRef(
                attachmentId: 'a_${i}_2',
                fileName: 'screenshot_dark_${i + 1}.png',
                mimeType: 'image/png',
                sizeBytes: 1048576,
              ),
            ],
          ),
        );

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: _StubRpc(),
            extra: <Override>[
              chatProvider.overrideWith(
                (Ref ref) => ChatNotifier(
                  const ChatState.empty().copyWith(activeConvId: 101),
                  rpc: _StubRpc(),
                ),
              ),
            ],
          ),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            key: ValueKey<String>('b2_real_scaffold_${viewport.width.toInt()}'),
            container: container,
            child: MaterialApp(
              home: MediaQuery(
                data: MediaQueryData(
                  size: viewport,
                  viewInsets: const EdgeInsets.only(bottom: 320),
                ),
                child: Scaffold(
                  body: SafeArea(
                    child: LayoutBuilder(
                      builder: (BuildContext _, BoxConstraints bodyConstraints) => Column(
                        children: <Widget>[
                          const Expanded(child: SizedBox.shrink()),
                          ChatOfflinePendingStrip(
                            items: items,
                            execOnline: true,
                            availableHeight: bodyConstraints.maxHeight,
                            onPromoteItem: (QueuedMessage q) => promoted.add(q.msgId),
                            onWithdrawItem: (QueuedMessage q) => withdrawn.add(q.queueId),
                            onWithdrawAll: () {},
                          ),
                          const ChatComposerBar(
                            bot: bot,
                            convId: 101,
                            v21MobileStyle: true,
                          ),
                        ],
                      ),
                    ),
                  ),
                ),
              ),
            ),
          ),
        );
        await tester.pump();

        // Default compact: no expanded detail rendered yet.
        expect(find.byKey(const Key('queued_pending_detail_m_500')), findsNothing);

        // Expand ALL 3 simultaneously while IME (320dp) is open!
        for (int i = 0; i < 3; i += 1) {
          final Finder toggle = find.byKey(Key('queued_pending_toggle_m_${500 + i}'));
          await tester.ensureVisible(toggle);
          await tester.tap(toggle);
          await tester.pumpAndSettle();
        }

        // Zero RenderFlex overflow exceptions!
        final Object? fsErr = tester.takeException();
      expect(fsErr, isNull, reason: fsErr is FlutterError ? fsErr.toStringDeep() : '$fsErr');
        final Finder scrollFinder = find.byKey(const Key('offline_pending_scroll_view'));
        expect(scrollFinder, findsOneWidget);

        // Verify post-Scaffold total strip height cap strictly enforced (<= clamp(postImeH * 0.30, 96, 220)).
        final double postImeH = viewport.height - 320.0;
        final double expectedCap = (postImeH * 0.30).clamp(96.0, 220.0);
        final double measuredStripH =
            tester.getSize(find.byKey(const Key('phone_offline_pending_strip'))).height;
        expect(measuredStripH, lessThanOrEqualTo(expectedCap + 0.5));

        expect(find.byKey(const Key('queued_pending_detail_m_500')), findsOneWidget);
        expect(find.byKey(const Key('queued_pending_atts_m_500')), findsOneWidget);
        expect(find.textContaining('24.0 KB'), findsWidgets);
        expect(find.textContaining('排队于 '), findsWidgets);

        // Hit-test REAL ChatComposerBar capsule & input field!
        final Finder composerCapsule = find.byKey(const Key('chat_composer_capsule'));
        final Finder composerInput = find.byKey(const Key('chat_composer_input_101'));
        expect(composerCapsule, findsOneWidget);
        expect(composerInput, findsOneWidget);
        await tester.tap(composerInput);
        await tester.enterText(composerInput, 'real composer ok');
        await tester.pump();
        expect(container.read(chatProvider).draftFor(101), equals('real composer ok'));

        // Tap ALL 6 actions (3 expanded rows x Promote + Withdraw)!
        for (int i = 0; i < 3; i += 1) {
          final Finder promoteBtn = find.byKey(Key('queued_promote_btn_${500 + i}'));
          await tester.ensureVisible(promoteBtn);
          await tester.tap(promoteBtn);
          await tester.pump();

          final Finder withdrawBtn = find.byKey(Key('queued_withdraw_btn_${500 + i}'));
          await tester.ensureVisible(withdrawBtn);
          await tester.tap(withdrawBtn);
          await tester.pump();
        }
        expect(promoted, equals(<int>[500, 501, 502]));
        expect(withdrawn, equals(<String>['q_1', 'q_2', 'q_3']));

        // Collapse first item cleanly.
        await tester.ensureVisible(find.byKey(const Key('queued_pending_toggle_m_500')));
        await tester.tap(find.byKey(const Key('queued_pending_toggle_m_500')));
        await tester.pumpAndSettle();
        expect(find.byKey(const Key('queued_pending_detail_m_500')), findsNothing);
      }

      // Also verify PhoneFullscreenChatView passes post-Scaffold LayoutBuilder height end-to-end.
      await tester.binding.setSurfaceSize(const Size(320, 640));
      addTearDown(() => tester.binding.setSurfaceSize(null));
      final ProviderContainer fsContainer = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: _StubRpc(),
          extra: <Override>[
            workspaceProvider.overrideWith(
              (Ref ref) => WorkspaceNotifier(
                const WorkspaceState(
                  projects: <ProjectItem>[
                    ProjectItem(id: 1, name: 'BotFlow', managerBotId: 10, stages: <ProjectStage>[]),
                  ],
                  selectedProjectId: 1,
                  selectedBotId: 10,
                  bots: <BotItem>[bot],
                  groups: <BotGroupItem>[],
                  conversations: <ConversationItem>[],
                ),
                rpc: _StubRpc(),
              ),
            ),
            clusterProvider.overrideWith(
              (Ref ref) => ClusterNotifier(
                const ClusterState.empty().copyWith(
                  clusterEpoch: 1,
                  primaryDeviceId: 'dev-1',
                  nodes: const <ClusterNode>[
                    ClusterNode(
                      deviceId: 'dev-1',
                      displayName: 'Mac',
                      osLabel: 'macOS',
                      nodeTier: 1,
                      formFactor: DeviceFormFactor.desktop,
                      isPrimary: true,
                      online: true,
                      rttMs: 4,
                    ),
                  ],
                ),
                rpc: _StubRpc(),
              ),
            ),
            chatProvider.overrideWith(
              (Ref ref) => ChatNotifier(
                const ChatState.empty().copyWith(
                  activeConvId: 101,
                  messagesByConv: const <int, List<ChatMessage>>{
                    101: <ChatMessage>[
                      ChatMessage(
                        convId: 101,
                        convSeq: 1,
                        msgId: 1,
                        clientMsgId: 'fs_m1',
                        senderName: '我',
                        isUser: true,
                        content: '上一条消息',
                        createdAtMs: 1766500000000,
                      ),
                    ],
                  },
                  queuedByConv: <int, List<QueuedMessage>>{
                    101: <QueuedMessage>[
                      QueuedMessage(
                        queueId: 'fs_q1',
                        convId: 101,
                        msgId: 601,
                        clientMsgId: 'fs_c1',
                        text: '全屏真实视图排队消息\n验证 PhoneFullscreenChatView LayoutBuilder post-Scaffold 高度传递',
                        enqueuedAtMs: DateTime.now().millisecondsSinceEpoch,
                      ),
                    ],
                  },
                ),
                rpc: _StubRpc(),
              ),
            ),
          ],
        ),
      );
      addTearDown(fsContainer.dispose);
      await tester.pumpWidget(
        UncontrolledProviderScope(
          key: const ValueKey<String>('b2_fullscreen_chat_320'),
          container: fsContainer,
          child: MaterialApp(
            home: MediaQuery(
              data: const MediaQueryData(
                size: Size(320, 640),
                viewInsets: EdgeInsets.only(bottom: 320),
              ),
              child: PhoneFullscreenChatView(
                bot: bot,
                convId: 101,
                onBack: () {},
                onTapBotSpace: () {},
                onSelectConversation: (_) {},
                onOpenStreamRemote: (_) {},
              ),
            ),
          ),
        ),
      );
      await tester.pump();
      await tester.tap(find.byKey(const Key('queued_pending_toggle_m_601')));
      await tester.pumpAndSettle();
      final Object? fsErr = tester.takeException();
      expect(fsErr, isNull, reason: fsErr is FlutterError ? fsErr.toStringDeep() : '$fsErr');
      expect(find.byKey(const Key('chat_composer_input_101')), findsOneWidget);
    });
  });

  group('[BF-703] Flex linear leaf icon (M37 exact 2 stroked paths) & compact bar badge', () {
    testWidgets('M37: BfLinearIcon(BfIconKind.leaf) paints EXACTLY 2 stroked paths through main switch',
        (WidgetTester tester) async {
      await tester.pumpWidget(
        const MaterialApp(
          home: Scaffold(
            body: BfLinearIcon(BfIconKind.leaf, size: 24, color: Colors.green),
          ),
        ),
      );
      final Finder cpFinder = find.descendant(
        of: find.byType(BfLinearIcon),
        matching: find.byType(CustomPaint),
      );
      expect(cpFinder, findsOneWidget);
      final CustomPainter? painter = tester.widget<CustomPaint>(cpFinder).painter;
      expect(painter, isNotNull);

      final _RecordingCanvas rec = _RecordingCanvas();
      painter!.paint(rec, const Size(24, 24));
      expect(rec.drawnPaths, hasLength(2));
      expect(
        rec.drawnPaths.every((({Path path, PaintingStyle style}) e) => e.style == PaintingStyle.stroke),
        isTrue,
      );
    });

    testWidgets('ComposerModelPopoverFooter Flex button & PhoneComposerChrome compact [leaf] badge',
        (WidgetTester tester) async {
      // Non-breaking contract: formattedText untouched, baseAndTierText omits suffix.
      const ComposerModelPillData pill = ComposerModelPillData(
        modelLabel: 'GPT-5.4',
        tiers: <String>['medium', 'high'],
        tierValue: 'high',
        tierShort: '高',
        serviceTier: 'flex',
      );
      expect(pill.formattedText, equals('GPT-5.4 · 高 · Flex'));
      expect(pill.baseAndTierText, equals('GPT-5.4 · 高'));

      String selectedTier = 'flex';
      await tester.pumpWidget(
        MaterialApp(
          home: Scaffold(
            body: Column(
              children: <Widget>[
                ComposerModelPopoverFooter(
                  vendorId: 'codex',
                  tierChoices: const <String>['medium', 'high'],
                  selectedTier: 'high',
                  hasServiceTier: true,
                  selectedServiceTier: selectedTier,
                  computers: const <ClusterNode>[],
                  activeExecDeviceId: '',
                  switchingDevice: false,
                  deviceListOpen: false,
                  onSelectTier: (_) {},
                  onSelectServiceTier: (String v) => selectedTier = v,
                  onToggleDeviceList: () {},
                  onSelectExecDevice: (_) {},
                ),
                PhoneComposerChrome(
                  bot: const BotItem(
                    id: 10,
                    projId: 1,
                    groupId: 0,
                    name: 'CodexBot',
                    roleTitle: '研发',
                    vendorId: 'codex',
                    modelId: 'gpt-5.4',
                    serviceTier: 'flex',
                    permMode: 'default',
                    execDeviceId: 'dev-1',
                    bindEpoch: 1,
                    accentColorValue: 0xFF5B8AF5,
                  ),
                  convId: 101,
                  controller: TextEditingController(),
                  isBusy: false,
                  uploading: false,
                  usage: const ContextUsage(usedTokens: 0, windowSize: 100000),
                  modelLabel: pill.baseAndTierText,
                  serviceTier: 'flex',
                  permVisual: resolveComposerPermVisual('default'),
                  onTextChanged: (_) {},
                  onOpenAddContext: (_) {},
                  onOpenModel: (_) {},
                  onOpenPerm: (_) {},
                  onCompact: () {},
                  onStopTurn: () {},
                  onSubmit: () {},
                ),
              ],
            ),
          ),
        ),
      );
      await tester.pump();

      expect(find.byKey(const Key('composer_service_tier_flex')), findsOneWidget);
      expect(find.byKey(const Key('composer_flex_badge')), findsOneWidget);
      expect(find.text('GPT-5.4 · 高'), findsOneWidget);
      expect(find.textContaining('· Flex'), findsNothing);
    });
  });

  group('[BF-708] Mobile Foreman fold persistence, non-mutating search & borderless row', () {
    testWidgets('persists foreman collapse across cold restart, search expands without mutating, and foreman row has 0 grey fill/box border',
        (WidgetTester tester) async {
      final _MemStorage storage = _MemStorage();
      const ProjectItem proj = ProjectItem(
        id: 1,
        name: 'BotFlow',
        managerBotId: 100,
        stages: <ProjectStage>[],
      );
      const BotItem director = BotItem(
        id: 100,
        projId: 1,
        groupId: 0,
        name: '总监',
        roleTitle: '一级管理',
        vendorId: 'gemini',
        modelId: 'gemini-4-neon',
        permMode: 'default',
        execDeviceId: 'dev-1',
        bindEpoch: 1,
        orgRole: 'director',
        isManager: true,
        accentColorValue: 0xFF5B8AF5,
      );
      const BotItem foreman = BotItem(
        id: 200,
        projId: 1,
        groupId: 0,
        name: '前端架构师',
        roleTitle: '二级管理',
        vendorId: 'gemini',
        modelId: 'gemini-4-neon',
        permMode: 'default',
        execDeviceId: 'dev-1',
        bindEpoch: 1,
        orgRole: 'foreman',
        parentBotId: 100,
        accentColorValue: 0xFF38BDF8,
      );
      const BotItem worker = BotItem(
        id: 300,
        projId: 1,
        groupId: 0,
        name: '便携端研发',
        roleTitle: '研发',
        vendorId: 'gemini',
        modelId: 'gemini-4-neon',
        permMode: 'default',
        execDeviceId: 'dev-1',
        bindEpoch: 1,
        orgRole: 'worker',
        parentBotId: 200,
        accentColorValue: 0xFF10B981,
      );

      ProviderContainer makeContainer({BotsTreeExpandState? preloaded}) {
        return ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: _StubRpc(),
            extra: <Override>[
              secureStorageChannelProvider.overrideWithValue(storage),
              workspaceProvider.overrideWith(
                (Ref ref) => WorkspaceNotifier(
                  const WorkspaceState(
                    projects: <ProjectItem>[proj],
                    selectedProjectId: 1,
                    selectedBotId: 100,
                    bots: <BotItem>[director, foreman, worker],
                    groups: <BotGroupItem>[],
                    conversations: <ConversationItem>[],
                  ),
                  rpc: _StubRpc(),
                ),
              ),
              if (preloaded != null)
                preloadedBotsTreeExpandProvider.overrideWithValue(preloaded),
              botsTreeExpandProvider.overrideWith(
                (Ref ref) => BotsTreeExpandNotifier(
                  storage: storage,
                  preloadedState: preloaded,
                  autoLoad: false,
                ),
              ),
            ],
          ),
        );
      }

      final ProviderContainer c1 = makeContainer();
      addTearDown(c1.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          key: const ValueKey<String>('bf708_run1'),
          container: c1,
          child: MaterialApp(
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

      // Verify borderless foreman container (0 grey fill, 0 borderRadius, top-only hairline divider).
      final Container foremanBox = tester.widget<Container>(
        find.byKey(const Key('foreman_row_container_200')),
      );
      final BoxDecoration dec = foremanBox.decoration! as BoxDecoration;
      expect(dec.color, isNull);
      expect(dec.borderRadius, isNull);
      final Border border = dec.border! as Border;
      expect(border.top.width, greaterThan(0));
      expect(border.left, equals(BorderSide.none));
      expect(border.right, equals(BorderSide.none));
      expect(border.bottom, equals(BorderSide.none));
      // PlushAvatar(interactive: true) preserved.
      final Iterable<PlushAvatar> avatars =
          tester.widgetList<PlushAvatar>(find.byType(PlushAvatar));
      expect(avatars.any((PlushAvatar a) => a.interactive), isTrue);

      // Initially expanded -> worker visible.
      expect(find.text('便携端研发'), findsOneWidget);

      // Tap foreman chevron -> collapses & persists to bf.prefs.bots_tree_expand.
      await tester.tap(find.byKey(const Key('phone_tree_foreman_toggle_200')));
      await tester.pumpAndSettle();
      expect(find.text('便携端研发'), findsNothing);
      expect(c1.read(botsTreeExpandProvider).isForemanExpanded(200), isFalse);

      // Search visually force-expands without mutating persisted prefs.
      await tester.enterText(find.byKey(const Key('bots_search_input')), '便携');
      await tester.pumpAndSettle();
      expect(find.text('便携端研发'), findsOneWidget);
      expect(c1.read(botsTreeExpandProvider).isForemanExpanded(200), isFalse);

      // Clear search -> returns to remembered collapsed state.
      await tester.enterText(find.byKey(const Key('bots_search_input')), '');
      await tester.pumpAndSettle();
      expect(find.text('便携端研发'), findsNothing);

      // Cold restart: reload from SecureStorageChannel -> collapsed on Frame 1!
      final BotsTreeExpandState? preloaded =
          await BotsTreeExpandNotifier.loadSavedState(storage);
      expect(preloaded, isNotNull);
      expect(preloaded!.isForemanExpanded(200), isFalse);

      final ProviderContainer c2 = makeContainer(preloaded: preloaded);
      addTearDown(c2.dispose);
      await tester.pumpWidget(
        UncontrolledProviderScope(
          key: const ValueKey<String>('bf708_run2'),
          container: c2,
          child: MaterialApp(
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
      await tester.pump();
      expect(find.text('便携端研发'), findsNothing);
    });

    testWidgets('B4: tapping project, group, AND foreman headers during active search NEVER writes to botsTreeExpandProvider or SecureStorageChannel',
        (WidgetTester tester) async {
      final _MemStorage storage = _MemStorage();
      const ProjectItem proj1 = ProjectItem(id: 1, name: 'BotFlow', managerBotId: 100, stages: <ProjectStage>[]);
      const ProjectItem proj2 = ProjectItem(id: 2, name: 'AlphaProj', managerBotId: 101, stages: <ProjectStage>[]);
      const BotGroupItem grp = BotGroupItem(id: 10, projId: 1, name: '移动组', sortOrder: 1);
      const BotItem dir1 = BotItem(
        id: 100, projId: 1, groupId: 0, name: '总监', roleTitle: '一级管理',
        vendorId: 'gemini', modelId: 'gemini-4-neon', permMode: 'default',
        execDeviceId: 'dev-1', bindEpoch: 1, orgRole: 'director', isManager: true, accentColorValue: 0xFF5B8AF5,
      );
      const BotItem fm = BotItem(
        id: 200, projId: 1, groupId: 0, name: '前端架构师', roleTitle: '二级管理',
        vendorId: 'gemini', modelId: 'gemini-4-neon', permMode: 'default',
        execDeviceId: 'dev-1', bindEpoch: 1, orgRole: 'foreman', parentBotId: 100, accentColorValue: 0xFF38BDF8,
      );
      const BotItem workerUnderFm = BotItem(
        id: 300, projId: 1, groupId: 0, name: '便携端研发', roleTitle: '研发',
        vendorId: 'gemini', modelId: 'gemini-4-neon', permMode: 'default',
        execDeviceId: 'dev-1', bindEpoch: 1, orgRole: 'worker', parentBotId: 200, accentColorValue: 0xFF10B981,
      );
      const BotItem groupWorker = BotItem(
        id: 301, projId: 1, groupId: 10, name: '便携端组员', roleTitle: '研发',
        vendorId: 'gemini', modelId: 'gemini-4-neon', permMode: 'default',
        execDeviceId: 'dev-1', bindEpoch: 1, orgRole: 'worker', accentColorValue: 0xFF10B981,
      );

      // 1) Multi-project tree: tap project header + foreman chevron during active search
      final ProviderContainer multiC = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: _StubRpc(),
          extra: <Override>[
            secureStorageChannelProvider.overrideWithValue(storage),
            workspaceProvider.overrideWith(
              (Ref ref) => WorkspaceNotifier(
                const WorkspaceState(
                  projects: <ProjectItem>[proj1, proj2],
                  selectedProjectId: 1,
                  selectedBotId: 100,
                  bots: <BotItem>[dir1, fm, workerUnderFm],
                  groups: <BotGroupItem>[],
                  conversations: <ConversationItem>[],
                ),
                rpc: _StubRpc(),
              ),
            ),
            botsTreeExpandProvider.overrideWith(
              (Ref ref) => BotsTreeExpandNotifier(storage: storage, autoLoad: false),
            ),
          ],
        ),
      );
      addTearDown(multiC.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          key: const ValueKey<String>('b4_multi_proj'),
          container: multiC,
          child: MaterialApp(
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

      await tester.enterText(find.byKey(const Key('bots_search_input')), '便携');
      await tester.pumpAndSettle();
      // Tap foreman & project headers during active search
      await tester.tap(find.byKey(const Key('phone_tree_foreman_toggle_200')));
      await tester.pumpAndSettle();
      await tester.tap(find.byKey(const Key('group_header_BotFlow')));
      await tester.pumpAndSettle();

      // Clear search -> both return expanded & storage has ZERO writes!
      await tester.enterText(find.byKey(const Key('bots_search_input')), '');
      await tester.pumpAndSettle();
      expect(multiC.read(botsTreeExpandProvider).isProjectExpanded(1), isTrue);
      expect(multiC.read(botsTreeExpandProvider).isForemanExpanded(200), isTrue);
      expect(storage.store.containsKey(BotsTreeExpandNotifier.storageKey), isFalse);
      expect(find.text('便携端研发'), findsOneWidget);

      // 2) Single-project tree with custom group: tap group header during active search
      final ProviderContainer singleC = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: _StubRpc(),
          extra: <Override>[
            secureStorageChannelProvider.overrideWithValue(storage),
            workspaceProvider.overrideWith(
              (Ref ref) => WorkspaceNotifier(
                const WorkspaceState(
                  projects: <ProjectItem>[proj1],
                  selectedProjectId: 1,
                  selectedBotId: 100,
                  bots: <BotItem>[dir1, fm, workerUnderFm, groupWorker],
                  groups: <BotGroupItem>[grp],
                  conversations: <ConversationItem>[],
                ),
                rpc: _StubRpc(),
              ),
            ),
            botsTreeExpandProvider.overrideWith(
              (Ref ref) => BotsTreeExpandNotifier(storage: storage, autoLoad: false),
            ),
          ],
        ),
      );
      addTearDown(singleC.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          key: const ValueKey<String>('b4_single_proj_group'),
          container: singleC,
          child: MaterialApp(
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

      await tester.enterText(find.byKey(const Key('bots_search_input')), '便携');
      await tester.pumpAndSettle();
      await tester.tap(find.byKey(const Key('group_header_移动组')));
      await tester.pumpAndSettle();
      await tester.tap(find.byKey(const Key('phone_tree_foreman_toggle_200')));
      await tester.pumpAndSettle();

      // Clear search -> group & foreman stay expanded; cold reload from storage confirms 0 mutation!
      await tester.enterText(find.byKey(const Key('bots_search_input')), '');
      await tester.pumpAndSettle();
      expect(singleC.read(botsTreeExpandProvider).isGroupExpanded(10), isTrue);
      expect(singleC.read(botsTreeExpandProvider).isForemanExpanded(200), isTrue);
      expect(storage.store.containsKey(BotsTreeExpandNotifier.storageKey), isFalse);
      final BotsTreeExpandState? reloaded =
          await BotsTreeExpandNotifier.loadSavedState(storage);
      expect(reloaded, isNull);
    });
  });

  group('[BF-699] Voice capsule rotating glow painter, zero rebuilds & full 110s/120s lifecycle', () {
    test('VoiceCapsuleGlowPainter performs 0 draw ops on idle, 2 on listening, 3 on speaking, amber on warnCountdown', () {
      final ValueNotifier<VoiceGlowFrame> notifier =
          ValueNotifier<VoiceGlowFrame>(VoiceGlowFrame.idle);
      addTearDown(notifier.dispose);
      final VoiceCapsuleGlowPainter painter = VoiceCapsuleGlowPainter(
        glowListenable: notifier,
        borderRadius: 999,
        isDark: true,
      );

      final _RecordingCanvas cIdle = _RecordingCanvas();
      painter.paint(cIdle, const Size(320, 44));
      expect(cIdle.drawnRRects, isEmpty);

      notifier.value = const VoiceGlowFrame(
        phase: VoiceVisualPhase.listening,
        ringAngleRad: 0.5,
      );
      final _RecordingCanvas cListen = _RecordingCanvas();
      painter.paint(cListen, const Size(320, 44));
      expect(cListen.drawnRRects, hasLength(2));

      notifier.value = const VoiceGlowFrame(
        phase: VoiceVisualPhase.speaking,
        ringAngleRad: 1.2,
        envelope: 0.7,
      );
      final _RecordingCanvas cSpeak = _RecordingCanvas();
      painter.paint(cSpeak, const Size(320, 44));
      expect(cSpeak.drawnRRects, hasLength(3));

      notifier.value = const VoiceGlowFrame(
        phase: VoiceVisualPhase.listening,
        ringAngleRad: 2.0,
        warnCountdown: true,
      );
      final _RecordingCanvas cWarn = _RecordingCanvas();
      painter.paint(cWarn, const Size(320, 44));
      expect(cWarn.drawnRRects, hasLength(2));
    });

    testWidgets('PhoneComposerChrome glow triggers 0 widget rebuilds, 0 layout jump, 0 BackdropFilter; VoiceRecordButton full 110s warn -> 120s autoStop -> idle -> restart',
        (WidgetTester tester) async {
      final ValueNotifier<VoiceGlowFrame> glowNotifier =
          ValueNotifier<VoiceGlowFrame>(VoiceGlowFrame.idle);
      addTearDown(glowNotifier.dispose);
      int chromeBuilds = 0;
      final TextEditingController ctrl = TextEditingController();
      addTearDown(ctrl.dispose);

      await tester.pumpWidget(
        MaterialApp(
          home: Scaffold(
            body: Builder(
              builder: (BuildContext context) {
                chromeBuilds += 1;
                return PhoneComposerChrome(
                  bot: const BotItem(
                    id: 1,
                    projId: 1,
                    groupId: 0,
                    name: 'Muse',
                    roleTitle: '研发',
                    vendorId: 'gemini',
                    modelId: 'gemini-4-neon',
                    permMode: 'default',
                    execDeviceId: 'dev-1',
                    bindEpoch: 1,
                    accentColorValue: 0xFF5B8AF5,
                  ),
                  convId: 101,
                  controller: ctrl,
                  isBusy: false,
                  uploading: false,
                  usage: const ContextUsage(usedTokens: 0, windowSize: 100000),
                  modelLabel: 'Gemini Neon',
                  voiceGlowNotifier: glowNotifier,
                  permVisual: resolveComposerPermVisual('default'),
                  onTextChanged: (_) {},
                  onOpenAddContext: (_) {},
                  onOpenModel: (_) {},
                  onOpenPerm: (_) {},
                  onCompact: () {},
                  onStopTurn: () {},
                  onSubmit: () {},
                );
              },
            ),
          ),
        ),
      );
      await tester.pump();
      expect(find.byKey(const Key('composer_voice_glow_layer')), findsOneWidget);
      expect(find.byType(BackdropFilter), findsNothing);
      final Size idleSize =
          tester.getSize(find.byKey(const Key('chat_composer_capsule')));
      final int initialBuilds = chromeBuilds;

      // Mutate glow across phases -> 0 widget rebuilds & 0.0px layout jump!
      glowNotifier.value = const VoiceGlowFrame(
        phase: VoiceVisualPhase.listening,
        ringAngleRad: 0.4,
      );
      await tester.pump();
      glowNotifier.value = const VoiceGlowFrame(
        phase: VoiceVisualPhase.speaking,
        ringAngleRad: 1.5,
        envelope: 0.85,
      );
      await tester.pump();
      glowNotifier.value = const VoiceGlowFrame(
        phase: VoiceVisualPhase.listening,
        ringAngleRad: 2.6,
        warnCountdown: true,
      );
      await tester.pump();
      glowNotifier.value = VoiceGlowFrame.idle;
      await tester.pump();

      expect(chromeBuilds, equals(initialBuilds));
      expect(
        tester.getSize(find.byKey(const Key('chat_composer_capsule'))),
        equals(idleSize),
      );

      // Full VoiceRecordButton B5 lifecycle:
      // (a) 109s non-amber vs 110s amber (#F59E0B/#F97316) boundary
      // (b) distinct VAD silence auto-stop -> idle + 0 draw ops
      // (c) idle timer/frame drain (0 extra callbacks after stop)
      // (d) reducedMotion + appBackgrounded + dispose() cleanup
      // (e) >=3x consecutive start->active->stop/auto-stop->idle->restart cycles
      final _ControllableAudioBridge bridge = _ControllableAudioBridge();
      addTearDown(bridge.dispose);
      final _MemStorage storage = _MemStorage();
      final ValueNotifier<VoiceGlowFrame> liveGlow =
          ValueNotifier<VoiceGlowFrame>(VoiceGlowFrame.idle);
      addTearDown(liveGlow.dispose);
      final List<String> notices = <String>[];
      int glowNotifyCount = 0;
      liveGlow.addListener(() => glowNotifyCount += 1);

      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: _StubRpc(),
          extra: <Override>[
            audioRecordChannelProvider.overrideWithValue(bridge),
            secureStorageChannelProvider.overrideWithValue(storage),
            voiceAsrProvider.overrideWith(
              (Ref ref) => VoiceAsrNotifier(
                const VoiceAsrState(
                  loaded: true,
                  config: VoiceAsrConfig(enabled: true),
                ),
                rpc: _StubRpc(),
              ),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: Scaffold(
              body: VoiceRecordButton(
                compactMobile: true,
                glowNotifier: liveGlow,
                onInsertTranscript: (_) {},
                onNotice: notices.add,
              ),
            ),
          ),
        ),
      );
      await tester.pump();
      expect(liveGlow.value, equals(VoiceGlowFrame.idle));

      // Cycle 1: start -> speaking -> 109s (non-amber) -> 110s (amber #F59E0B/#F97316) -> 120s session-limit auto-stop -> idle!
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      expect(liveGlow.value.phase, equals(VoiceVisualPhase.listening));
      expect(liveGlow.value.warnCountdown, isFalse);

      bridge.emitPcmLevel(0.8);
      await tester.pump(const Duration(milliseconds: 50));
      expect(liveGlow.value.phase, equals(VoiceVisualPhase.speaking));

      // At 109s: MUST still be non-amber!
      await tester.pump(const Duration(seconds: 108, milliseconds: 900));
      expect(liveGlow.value.isActive, isTrue);
      expect(liveGlow.value.warnCountdown, isFalse);
      final List<Color> pal109 = VoiceCapsuleGlowPainter.paletteFor(liveGlow.value);
      expect(pal109.contains(const Color(0xFFF59E0B)), isFalse);
      expect(pal109.contains(const Color(0xFFF97316)), isFalse);

      // Cross 110s boundary: warnCountdown=true -> amber palette (#F59E0B & #F97316)!
      await tester.pump(const Duration(seconds: 2));
      expect(liveGlow.value.isActive, isTrue);
      expect(liveGlow.value.warnCountdown, isTrue);
      final List<Color> pal110 = VoiceCapsuleGlowPainter.paletteFor(liveGlow.value);
      expect(pal110.contains(const Color(0xFFF59E0B)), isTrue);
      expect(pal110.contains(const Color(0xFFF97316)), isTrue);

      // Cross 120s session limit -> _sessionLimitTimer auto-stop resets to VoiceGlowFrame.idle!
      await tester.pump(const Duration(seconds: 12));
      expect(liveGlow.value, equals(VoiceGlowFrame.idle));
      expect(notices.last, contains('120 秒上限'));

      // (c) Idle drain check: 0 extra glow notifications over 5s idle!
      final int afterCycle1Count = glowNotifyCount;
      await tester.pump(const Duration(seconds: 5));
      expect(glowNotifyCount, equals(afterCycle1Count));

      // Cycle 2: Distinct VAD idle-silence auto-stop path (well before 120s wall timer)!
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      expect(liveGlow.value.phase, equals(VoiceVisualPhase.listening));
      expect(liveGlow.value.warnCountdown, isFalse);
      bridge.emitSilenceSeconds(121);
      await tester.pump(const Duration(milliseconds: 100));
      expect(liveGlow.value, equals(VoiceGlowFrame.idle));
      expect(notices.last, contains('未检测到语音'));
      final VoiceCapsuleGlowPainter idleCheckPainter = VoiceCapsuleGlowPainter(
        glowListenable: liveGlow,
        borderRadius: 999,
        isDark: true,
      );
      final _RecordingCanvas afterVadCanvas = _RecordingCanvas();
      idleCheckPainter.paint(afterVadCanvas, const Size(320, 44));
      expect(afterVadCanvas.drawnRRects, isEmpty);

      // Idle drain check after VAD auto-stop: 0 extra notifications!
      final int afterVadCount = glowNotifyCount;
      await tester.pump(const Duration(seconds: 5));
      expect(glowNotifyCount, equals(afterVadCount));

      // Cycle 3: Clean restart + manual stop + idle drain check!
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      expect(liveGlow.value.phase, equals(VoiceVisualPhase.listening));
      bridge.emitPcmLevel(0.75);
      await tester.pump(const Duration(milliseconds: 50));
      expect(liveGlow.value.phase, equals(VoiceVisualPhase.speaking));
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump(const Duration(milliseconds: 50));
      expect(liveGlow.value, equals(VoiceGlowFrame.idle));
      final int afterCycle3Count = glowNotifyCount;
      await tester.pump(const Duration(seconds: 5));
      expect(glowNotifyCount, equals(afterCycle3Count));

      // Cycle 4 + (d) App background lifecycle pause cancels recording & drains to idle!
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      expect(liveGlow.value.phase, equals(VoiceVisualPhase.listening));
      container.read(appBackgroundedProvider.notifier).state = true;
      await tester.pump(const Duration(milliseconds: 50));
      expect(liveGlow.value, equals(VoiceGlowFrame.idle));
      final int afterBgCount = glowNotifyCount;
      await tester.pump(const Duration(seconds: 3));
      expect(glowNotifyCount, equals(afterBgCount));
      container.read(appBackgroundedProvider.notifier).state = false;
      await tester.pump();

      // (d) Reduced-motion (disableAnimations: true): static active glow, 0 rotation ticks!
      await tester.pumpWidget(
        UncontrolledProviderScope(
          key: const ValueKey<String>('b5_reduced_motion'),
          container: container,
          child: MaterialApp(
            home: MediaQuery(
              data: const MediaQueryData(disableAnimations: true),
              child: Scaffold(
                body: VoiceRecordButton(
                  compactMobile: true,
                  glowNotifier: liveGlow,
                  onInsertTranscript: (_) {},
                ),
              ),
            ),
          ),
        ),
      );
      await tester.pump();
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      expect(liveGlow.value.phase, equals(VoiceVisualPhase.listening));
      final double staticAngle = liveGlow.value.ringAngleRad;
      await tester.pump(const Duration(milliseconds: 500));
      expect(liveGlow.value.ringAngleRad, equals(staticAngle));

      // (d) dispose() while actively recording resets external glowNotifier to VoiceGlowFrame.idle!
      await tester.pumpWidget(const SizedBox.shrink());
      await tester.pump();
      expect(liveGlow.value, equals(VoiceGlowFrame.idle));
    });
  });
}
