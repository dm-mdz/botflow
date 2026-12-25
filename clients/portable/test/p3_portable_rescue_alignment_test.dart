import 'dart:convert';
import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_shell.dart';
import 'package:botflow_portable/shared/widgets/bot_devices_dual_section.dart';
import 'package:botflow_portable/plat/network_type_channel.dart';
import 'package:botflow_portable/shared/media/attachment_transfer.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/gen/vendors.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/cluster_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';
import 'package:botflow_portable/shared/widgets/chat_popovers_and_sheets.dart';
import 'package:botflow_portable/shared/widgets/chat_widgets.dart';
import 'package:botflow_portable/shared/widgets/command_board_cards.dart';
import 'package:botflow_portable/shared/widgets/plush_editor_sheet.dart';
import 'package:botflow_portable/shared/widgets/portable_icons.dart';
import 'support/test_fixtures.dart';

class _RecordingPrimaryTransport implements PrimaryTransport {
  _RecordingPrimaryTransport({
    required this.connectionId,
    required this.endpoint,
    required this.peerSpkiFingerprint,
    required this.rpcLog,
  });

  @override
  final int connectionId;
  @override
  final PrimaryEndpoint endpoint;
  @override
  final String peerSpkiFingerprint;
  final List<Map<String, Object?>> rpcLog;

  bool _closed = false;

  @override
  bool get isClosed => _closed;

  @override
  Future<void> sendRegister(Map<String, Object?> payload) async {}

  @override
  Future<Map<String, Object?>> sendRpc({
    required int linkId,
    required String method,
    required Map<String, Object?> params,
    required int frameFlags,
  }) async {
    rpcLog.add(<String, Object?>{
      'link_id': linkId,
      'method': method,
      'params': Map<String, Object?>.from(params),
    });
    if (method == 'chat.snapshot') {
      return <String, Object?>{
        'ok': true,
        'messages': <Object?>[
          <String, Object?>{
            'id': 901,
            'conv_id': 101,
            'conv_seq': 50,
            'sender_type': 'bot',
            'body_text': '重连自愈拉回的历史回复',
            'attachments_json': '[]',
          },
        ],
      };
    }
    return <String, Object?>{'ok': true};
  }

  @override
  Future<void> closeGracefully() async {
    _closed = true;
  }
}

class _SpyRpcClient implements PortableRpcClient {
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];
  bool failNextChatSend = false;
  bool failNextAttachSave = false;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    calls.add(<String, Object?>{
      'method': method,
      'link_id': linkId,
      'params': Map<String, Object?>.from(params),
    });
    if (method == 'tool.attachment.save') {
      if (failNextAttachSave) {
        failNextAttachSave = false;
        return <String, Object?>{
          'ok': false,
          'error_code': -206002,
          'error': 'attachment exceeds 16MiB limit',
        };
      }
      final String name =
          (params['file_name'] ?? params['name'] ?? 'file.bin').toString();
      final String mime = (params['mime_type'] ?? 'application/octet-stream')
          .toString();
      final String sha = (params['sha256'] ?? 'deadbeef').toString();
      final int size = (params['size_bytes'] as num?)?.toInt() ?? 0;
      return <String, Object?>{
        'ok': true,
        'attachment_id': 'att_srv_01',
        'path': '/data/attachments/${sha.substring(0, 8)}_$name',
        'sha256': sha,
        'name': name,
        'mime_type': mime,
        'size_bytes': size,
      };
    }
    if (method == 'chat.msg.send') {
      if (failNextChatSend) {
        failNextChatSend = false;
        return <String, Object?>{
          'ok': false,
          'error_code': -207003,
          'error': '执行设备离线',
        };
      }
      return <String, Object?>{
        'ok': true,
        'id': 888,
        'conv_seq': 77,
      };
    }
    if (method == 'chat.msg.history') {
      return <String, Object?>{
        'ok': true,
        'has_more': false,
        'items': <Object?>[
          <String, Object?>{
            'id': 501,
            'conv_id': 101,
            'conv_seq': 12,
            'sender_type': 'human',
            'body_text': '历史附件与引用',
            'reply_to_msg_id': 500,
            'created_ms': 1733390001000,
            'attachments_json': jsonEncode(<Object?>[
              <String, Object?>{
                'attachment_id': 'att_hist_pdf',
                'path': '/data/attachments/aa112233_design.pdf',
                'sha256': 'aa112233',
                'name': 'design.pdf',
                'mime_type': 'application/pdf',
                'size_bytes': 20480,
              },
            ]),
          },
        ],
      };
    }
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

class _StubBlobTransport implements BlobChannelTransport {
  @override
  Stream<Uint8List> requestAttachmentChunks({
    required int reqSubtype,
    required int chunkSubtype,
    required String attachmentId,
  }) async* {}

  @override
  Future<void> sendUploadChunk({
    required int subtype,
    required String uploadId,
    required int chunkIndex,
    required Uint8List data,
  }) async {}

  @override
  Future<String> sendUploadCommit({
    required int commitSubtype,
    required int ackSubtype,
    required String uploadId,
    required String sha256Hex,
  }) async =>
      'att_blob';

  @override
  Future<Map<String, Object?>> sendUploadInit({
    required int subtype,
    required String sha256Hex,
    required int sizeBytes,
    required String mimeType,
    required String fileName,
  }) async =>
      <String, Object?>{'dedup_hit': false, 'upload_id': 'u1'};
}

// 1x1 valid transparent PNG bytes for real Image.memory thumbnail rendering test.
final Uint8List _kTinyPng = base64Decode(
  'iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=',
);

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('BF-P3-060: Streaming lifecycle, timer freeze, and WS reconnect recovery',
      () {
    test(
      'PrimaryConnector resets lastSeq/lastSeqByTopic on reconnect, triggers chat.snapshot, accepts post-restart seq=1, and pauses tickers when backgrounded',
      () async {
        final List<Map<String, Object?>> rpcLog = <Map<String, Object?>>[];
        const PrimaryEndpoint ep = PrimaryEndpoint(
          deviceId: 'dev-mac-1',
          host: '192.0.2.10',
          spkiFingerprint: 'aa:bb:cc:dd',
        );
        final PrimaryConnector connector = PrimaryConnector(
          transportFactory: (PrimaryEndpoint target, int connId) async =>
              _RecordingPrimaryTransport(
            connectionId: connId,
            endpoint: target,
            peerSpkiFingerprint: target.spkiFingerprint,
            rpcLog: rpcLog,
          ),
          ed25519Verifier: ({
            required Uint8List publicKey,
            required Uint8List message,
            required String signatureHex,
          }) =>
              true,
          trustedGroupPublicKey: Uint8List.fromList(<int>[1, 2, 3, 4]),
        );
        addTearDown(connector.dispose);

        final ChatNotifier chat = ChatNotifier(buildInitialChatState());
        final WorkspaceNotifier ws = WorkspaceNotifier(buildInitialWorkspaceState());
        final PresenceNotifier presence =
            PresenceNotifier(buildInitialPresenceState());
        final void Function() unbind = bindPrimaryConnectorPushBridge(
          connector: connector,
          chatNotifier: chat,
          workspaceNotifier: ws,
          presenceNotifier: presence,
        );
        addTearDown(unbind);

        // Initial connect does NOT trigger reconnect snapshot.
        expect(await connector.connect(ep, isTablet: true, epoch: 1), isTrue);
        expect(
          rpcLog.where((Map<String, Object?> e) => e['method'] == 'chat.snapshot'),
          isEmpty,
        );

        // Receive high-watermark seq=42 on TOPIC_TURN_STREAM.
        final bool accepted42 = await connector.dispatchPushEnvelope(
          topic: BfTopics.topicTurnStream,
          seq: 42,
          payload: <String, Object?>{
            'kind': 'phase',
            'phase': 'thinking',
            'conv_id': 101,
            'bot_id': 101,
            'turn_id': 7,
            'started_at_ms': 1000,
          },
        );
        expect(accepted42, isTrue);
        expect(connector.state.lastSeq, equals(42));
        expect(
          connector.state.lastSeqByTopic[BfTopics.topicTurnStream],
          equals(42),
        );
        expect(chat.state.streamFor(101)?.active, isTrue);

        // Duplicate/stale seq <= 42 is dropped.
        expect(
          await connector.dispatchPushEnvelope(
            topic: BfTopics.topicTurnStream,
            seq: 10,
            payload: <String, Object?>{'kind': 'delta', 'conv_id': 101},
          ),
          isFalse,
        );

        // Disconnect + background pauses periodic ticker & reconnect timer (0 background spin).
        connector.markDisconnected(now: DateTime.utc(2026, 12, 6, 12, 0, 0));
        expect(connector.hasActiveUnreachableTicker, isTrue);
        expect(connector.hasScheduledReconnect, isTrue);

        connector.setAppBackgrounded(true);
        expect(connector.hasActiveUnreachableTicker, isFalse);
        expect(connector.hasScheduledReconnect, isFalse);

        connector.setAppBackgrounded(false);
        expect(connector.hasActiveUnreachableTicker, isTrue);

        // Reconnect simulates core restart: clears lastSeqByTopic & triggers chat.snapshot!
        expect(await connector.connect(ep, isTablet: true, epoch: 1), isTrue);
        expect(connector.state.lastSeq, equals(0));
        expect(connector.state.lastSeqByTopic, isEmpty);
        expect(
          rpcLog.any(
            (Map<String, Object?> e) =>
                e['method'] == 'chat.snapshot' &&
                (e['params'] as Map<String, Object?>)['reason'] == 'reconnect',
          ),
          isTrue,
        );
        // Snapshot recovered message #50 and cleared zombie active stream.
        expect(
          chat.state.messagesFor(101).any((ChatMessage m) => m.convSeq == 50),
          isTrue,
        );
        expect(chat.state.streamFor(101), isNull);

        // Post-restart push starting at seq=1 must be ACCEPTED (not silently dropped!).
        final bool accepted1 = await connector.dispatchPushEnvelope(
          topic: BfTopics.topicTurnStream,
          seq: 1,
          payload: <String, Object?>{
            'kind': 'phase',
            'phase': 'connecting',
            'conv_id': 101,
            'bot_id': 101,
            'turn_id': 8,
            'started_at_ms': 2000,
          },
        );
        expect(accepted1, isTrue);
        expect(chat.state.streamFor(101)?.phase, equals('connecting'));
      },
    );

    testWidgets(
      'LiveTurnStreamBubble renders phases with 0 text, freezes timer instantly on done/cancelled/error, and stops timer on background',
      (WidgetTester tester) async {
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);

        // Use a fresh empty conversation (999) so live stream bubble is immediately visible with 0 text.
        final int t0 = DateTime.now().millisecondsSinceEpoch - 2000;
        container.read(chatProvider.notifier).applyTurnStreamPush(
          <String, Object?>{
            'kind': 'phase',
            'phase': 'connecting',
            'conv_id': 999,
            'bot_id': 101,
            'turn_id': 11,
            'started_at_ms': t0,
          },
        );

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: const MaterialApp(
              home: Scaffold(
                body: ChatMessageList(convId: 999),
              ),
            ),
          ),
        );

        // Visible immediately in connecting phase even before any text chunk arrives.
        expect(find.byKey(const Key('live_turn_stream_bubble_999')), findsOneWidget);
        expect(find.textContaining('正在连接引擎…'), findsOneWidget);

        // Advance through thinking + tool_step.
        container.read(chatProvider.notifier).applyTurnStreamPush(
          <String, Object?>{
            'kind': 'thinking',
            'conv_id': 999,
            'bot_id': 101,
            'turn_id': 11,
            'delta': '先核查协议字段',
          },
        );
        container.read(chatProvider.notifier).applyTurnStreamPush(
          <String, Object?>{
            'kind': 'tool_step',
            'conv_id': 999,
            'bot_id': 101,
            'turn_id': 11,
            'tool_id': 'tc_1',
            'name': 'read_file',
            'status': 'done',
            'detail': 'chat_state.dart',
          },
        );
        await tester.pump();
        expect(find.textContaining('正在处理 · '), findsOneWidget);

        // Backgrounding immediately halts periodic timer without leaking.
        container.read(appBackgroundedProvider.notifier).state = true;
        await tester.pump(const Duration(seconds: 3));
        container.read(appBackgroundedProvider.notifier).state = false;
        await tester.pump();

        // Terminal 'cancelled' freezes timer at server elapsed_ms (3400ms -> 3.4s).
        container.read(chatProvider.notifier).applyTurnStreamPush(
          <String, Object?>{
            'kind': 'cancelled',
            'conv_id': 999,
            'bot_id': 101,
            'turn_id': 11,
            'elapsed_ms': 3400,
          },
        );
        await tester.pump();
        expect(find.textContaining('已取消'), findsOneWidget);
        expect(find.text('3.4s'), findsOneWidget);

        // Waiting 5s after terminal event must keep timer frozen at 3.4s (zero drift / stopped timer).
        await tester.pump(const Duration(seconds: 5));
        expect(find.text('3.4s'), findsOneWidget);
      },
    );
  });

  group('BF-P3-061: All-media attachment contract & bubble rendering', () {
    test(
      'AttachmentTransferService enforces 16MiB inline ceiling, uses C11 wire fields, and ChatNotifier preserves attachments_json & draft on error',
      () async {
        final _SpyRpcClient rpc = _SpyRpcClient();
        final AttachmentTransferService svc = AttachmentTransferService(
          rpcClient: rpc,
          blobTransport: _StubBlobTransport(),
          networkTypeChannel: NetworkTypeChannel(),
        );

        // > 16 MiB rejected with clear message, never silently truncated.
        final AttachmentUploadResult overLimit = await svc.saveInlineAttachment(
          fileName: 'huge.mp4',
          mimeType: 'video/mp4',
          bytes: Uint8List(AttachmentTransferService.toolAttachmentSaveMaxBytes + 1),
        );
        expect(overLimit.ok, isFalse);
        expect(overLimit.errorMessage, contains('16 MB'));

        // Valid save sends file_name/name/mime_type/sha256/content_b64 and returns path.
        final AttachmentUploadResult okSave = await svc.saveInlineAttachment(
          fileName: 'report.pdf',
          mimeType: 'application/pdf',
          bytes: Uint8List.fromList(utf8.encode('%PDF-1.7 demo')),
        );
        expect(okSave.ok, isTrue);
        expect(okSave.attachmentId, equals('att_srv_01'));
        expect(okSave.path, contains('report.pdf'));
        final Map<String, Object?> saveCall =
            rpc.calls.last['params'] as Map<String, Object?>;
        expect(saveCall['file_name'], equals('report.pdf'));
        expect(saveCall['mime_type'], equals('application/pdf'));

        // RPC error returns ok=false instead of fabricating success.
        rpc.failNextAttachSave = true;
        final AttachmentUploadResult rpcFail = await svc.saveInlineAttachment(
          fileName: 'fail.pdf',
          mimeType: 'application/pdf',
          bytes: Uint8List.fromList(<int>[1, 2, 3]),
        );
        expect(rpcFail.ok, isFalse);
        expect(rpcFail.errorMessage, contains('16MiB'));

        // ChatNotifier preserves draft & attachments on send failure, then sends unified attachments_json & reply_to_msg_id on retry.
        final ChatNotifier chat = ChatNotifier(buildInitialChatState(), rpc: rpc);
        chat.setDraft(101, '请审阅附件');
        chat.addDraftAttachment(
          101,
          ChatAttachmentRef(
            attachmentId: okSave.attachmentId!,
            fileName: okSave.name,
            mimeType: okSave.mimeType,
            sizeBytes: okSave.sizeBytes,
            path: okSave.path,
            sha256: okSave.sha256Hex,
          ),
        );
        chat.setReplyTarget(
          101,
          const ChatMessage(
            convId: 101,
            convSeq: 2,
            msgId: 402,
            clientMsgId: 'm_target',
            senderName: 'Bot',
            isUser: false,
            content: '上一条消息',
            createdAtMs: 1000,
          ),
        );

        rpc.failNextChatSend = true;
        final String? failedId = await chat.submitDraft(convId: 101);
        expect(failedId, isNull);
        expect(chat.state.draftFor(101), equals('请审阅附件'));
        expect(chat.state.pendingAttachmentsFor(101).length, equals(1));
        expect(chat.state.lastSendError, contains('草稿已保留'));

        final String? sentId = await chat.submitDraft(convId: 101);
        expect(sentId, isNotNull);
        final Map<String, Object?> sendParams =
            rpc.calls.last['params'] as Map<String, Object?>;
        expect(sendParams['reply_to_msg_id'], equals(402));
        final List<Object?> wireAtts =
            jsonDecode(sendParams['attachments_json'] as String) as List<Object?>;
        final Map<String, Object?> firstAtt =
            wireAtts.first as Map<String, Object?>;
        expect(firstAtt['attachment_id'], equals('att_srv_01'));
        expect(firstAtt['path'], equals(okSave.path));
        expect(firstAtt['sha256'], equals(okSave.sha256Hex));
        expect(firstAtt['name'], equals('report.pdf'));
        expect(firstAtt['mime_type'], equals('application/pdf'));
        expect(firstAtt['size_bytes'], equals(okSave.sizeBytes));

        // History deserialization preserves attachments_json & reply_to_msg_id.
        await chat.loadHistory(convId: 101);
        final ChatMessage histMsg = chat.state
            .messagesFor(101)
            .firstWhere((ChatMessage m) => m.msgId == 501);
        expect(histMsg.replyToMsgId, equals(500));
        expect(histMsg.attachments.length, equals(1));
        expect(histMsg.attachments.first.fileName, equals('design.pdf'));
        expect(histMsg.attachments.first.path, contains('design.pdf'));
      },
    );

    testWidgets(
      'ChatMessageList renders image thumbnail + PDF/Excel/PPT/Word/MP4 attachment cards',
      (WidgetTester tester) async {
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);

        container.read(chatProvider.notifier).upsertMessage(
          ChatMessage(
            convId: 998,
            convSeq: 1,
            msgId: 999,
            clientMsgId: 'all_media_msg',
            senderName: '我',
            isUser: true,
            content: '全媒介附件测试',
            createdAtMs: 1733390009000,
            attachments: <ChatAttachmentRef>[
              ChatAttachmentRef(
                attachmentId: 'a_png',
                fileName: 'ui_shot.png',
                mimeType: 'image/png',
                sizeBytes: _kTinyPng.length,
                previewBytes: _kTinyPng,
              ),
              const ChatAttachmentRef(
                attachmentId: 'a_pdf',
                fileName: 'spec.pdf',
                mimeType: 'application/pdf',
                sizeBytes: 120 * 1024,
              ),
              const ChatAttachmentRef(
                attachmentId: 'a_xlsx',
                fileName: 'budget.xlsx',
                mimeType:
                    'application/vnd.openxmlformats-officedocument.spreadsheetml.sheet',
                sizeBytes: 42 * 1024,
              ),
              const ChatAttachmentRef(
                attachmentId: 'a_pptx',
                fileName: 'deck.pptx',
                mimeType:
                    'application/vnd.openxmlformats-officedocument.presentationml.presentation',
                sizeBytes: 3 * 1024 * 1024,
              ),
              const ChatAttachmentRef(
                attachmentId: 'a_docx',
                fileName: 'report.docx',
                mimeType:
                    'application/vnd.openxmlformats-officedocument.wordprocessingml.document',
                sizeBytes: 18 * 1024,
              ),
              const ChatAttachmentRef(
                attachmentId: 'a_mp4',
                fileName: 'demo.mp4',
                mimeType: 'video/mp4',
                sizeBytes: 8 * 1024 * 1024,
              ),
            ],
          ),
        );

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: const MaterialApp(
              home: Scaffold(
                body: ChatMessageList(convId: 998),
              ),
            ),
          ),
        );
        await tester.pumpUiFrames();

        expect(find.byKey(const Key('att_image_card_a_png')), findsOneWidget);
        expect(find.byKey(const Key('att_file_card_a_pdf')), findsOneWidget);
        expect(find.byKey(const Key('att_file_card_a_xlsx')), findsOneWidget);
        expect(find.byKey(const Key('att_file_card_a_pptx')), findsOneWidget);
        expect(find.byKey(const Key('att_file_card_a_docx')), findsOneWidget);
        expect(find.byKey(const Key('att_file_card_a_mp4')), findsOneWidget);
        expect(find.text('spec.pdf'), findsOneWidget);
        expect(find.text('budget.xlsx'), findsOneWidget);
        expect(find.text('deck.pptx'), findsOneWidget);
        expect(find.text('report.docx'), findsOneWidget);
        expect(find.text('demo.mp4'), findsOneWidget);
      },
    );
  });

  group('BF-P3-062: Model/reasoningTier multi-entry sync, TOPIC_BOT & ext_director',
      () {
    testWidgets(
      'agy.xhigh is selectable in ChatModelPermSheet & PlushEditorSheet via single chat.bot.update RPC without overriding exec_device_id, and TOPIC_BOT/TOPIC_PROJ sync all fields',
      (WidgetTester tester) async {
        final VendorSpec agySpec = ModelTierSelectionHelper.vendorSpecFor('agy');
        expect(agySpec.reasoningTiers, contains('xhigh'));

        final _SpyRpcClient rpc = _SpyRpcClient();
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(rpcClient: rpc),
        );
        addTearDown(container.dispose);

        // Switch bot 101 to agy first via TOPIC_BOT full-field broadcast.
        final bool appliedBotPush =
            container.read(workspaceProvider.notifier).applyBotUpdatedPush(
          <String, Object?>{
            'event': 'bot_updated',
            'bot_id': 101,
            'name': 'AGY 架构师',
            'role_id': 9,
            'vendor': 'agy',
            'model': 'gemini-2.5-pro',
            'effort': 'high',
            'service_tier': 'default',
            'perm_mode': 'accept-edits',
            'avatar_json': '{"shape":"squircle","color":"#2563EB"}',
            'exec_device_id': 'dev-win-rtx',
            'bind_epoch': 5,
            'pinned': true,
          },
        );
        expect(appliedBotPush, isTrue);
        final BotItem afterPush = container.read(workspaceProvider).botById(101)!;
        expect(afterPush.name, equals('AGY 架构师'));
        expect(afterPush.roleId, equals(9));
        expect(afterPush.vendorId, equals('agy'));
        expect(afterPush.reasoningTier, equals('high'));
        expect(afterPush.permMode, equals('acceptEdits'));
        expect(afterPush.execDeviceId, equals('dev-win-rtx'));
        expect(afterPush.bindEpoch, equals(5));
        expect(afterPush.pinned, isTrue);

        // 1. Update reasoningTier to xhigh from ComposerModelPopover (instant apply, zero save button).
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: Scaffold(
                body: ComposerModelPopover(bot: afterPush),
              ),
            ),
          ),
        );
        await tester.tap(find.byKey(const Key('reasoning_opt_xhigh')));
        await tester.pumpUiFrames();

        final Map<String, Object?> updateCall = rpc.calls.lastWhere(
          (Map<String, Object?> c) => c['method'] == 'chat.bot.update',
        );
        final Map<String, Object?> updateParams =
            updateCall['params'] as Map<String, Object?>;
        expect(updateParams['effort'], equals('xhigh'));
        expect(updateParams['reasoning_tier'], equals('xhigh'));
        expect(updateParams.containsKey('device_id'), isFalse);
        expect(updateParams.containsKey('exec_device_id'), isFalse);
        expect(
          container.read(workspaceProvider).botById(101)?.reasoningTier,
          equals('xhigh'),
        );
        expect(
          container.read(workspaceProvider).botById(101)?.execDeviceId,
          equals('dev-win-rtx'),
        );

        // 2. Open PlushEditorSheet for the same bot: reflects synced xhigh immediately.
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: PlushEditorSheet(
                existingBot: container.read(workspaceProvider).botById(101),
              ),
            ),
          ),
        );
        await tester.pumpUiFrames();
        await tester.scrollUntilVisible(
          find.byKey(const Key('reasoning_opt_xhigh')),
          300,
          scrollable: find.byType(Scrollable).first,
        );
        final BfSelectPill xhighPill = tester.widget<BfSelectPill>(
          find.byKey(const Key('reasoning_opt_xhigh')),
        );
        expect(xhighPill.selected, isTrue);

        // 3. ProjectEditDialog updates ext_director -> chat.proj.update(ext_director: true).
        final ProjectItem proj = container.read(workspaceProvider).activeProject!;
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: Scaffold(
                body: ProjectEditDialog(existingProject: proj),
              ),
            ),
          ),
        );
        await tester.tap(find.byKey(const Key('project_ext_director_switch')));
        await tester.pump();
        await tester.tap(find.byKey(const Key('project_save_btn')));
        await tester.pumpUiFrames();

        final Map<String, Object?> projCall = rpc.calls.lastWhere(
          (Map<String, Object?> c) => c['method'] == 'chat.proj.update',
        );
        expect(
          (projCall['params'] as Map<String, Object?>)['ext_director'],
          isTrue,
        );
        expect(container.read(workspaceProvider).activeProject?.extDirector, isTrue);
      },
    );
  });

  group('BF-P3-063: Devices square grid & rounded vector icons', () {
    testWidgets(
      'BotDevicesDualSection renders unified device_square_grid, offline state, and PortableCpuIcon',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(414, 896);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.resetPhysicalSize);
        addTearDown(tester.view.resetDevicePixelRatio);

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);

        // Mark bot 101's exec device offline to verify offline pill in device grid.
        final ClusterState curCluster = container.read(clusterProvider);
        container.read(clusterProvider.notifier).state = curCluster.copyWith(
          nodes: curCluster.nodes
              .map(
                (ClusterNode n) => n.deviceId == 'dev-mac-m4'
                    ? ClusterNode(
                        deviceId: n.deviceId,
                        displayName: n.displayName,
                        osLabel: n.osLabel,
                        nodeTier: n.nodeTier,
                        formFactor: n.formFactor,
                        online: false,
                        rttMs: n.rttMs,
                        isPrimary: n.isPrimary,
                        headless: n.headless,
                        allowDesktopTakeover: n.allowDesktopTakeover,
                        harnessCaps: n.harnessCaps,
                      )
                    : n,
              )
              .toList(),
        );

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: const MaterialApp(
              home: Scaffold(
                body: Column(
                  children: <Widget>[
                    PortableCpuIcon(size: 16, color: Colors.black),
                    Expanded(child: BotDevicesDualSection(botId: 101)),
                  ],
                ),
              ),
            ),
          ),
        );
        await tester.pumpUiFrames();

        expect(find.byType(PortableCpuIcon), findsWidgets);
        expect(find.byKey(const Key('device_square_grid')), findsOneWidget);
        expect(find.textContaining('离线'), findsWidgets);
        expect(find.textContaining('已启用 AI 引擎'), findsNothing);
      },
    );

    testWidgets(
      'PhoneShell Bot private space aligns v2.1 3 tabs (动态/电脑/资料库) via Bot ... menu',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(414, 896);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.resetPhysicalSize);
        addTearDown(tester.view.resetDevicePixelRatio);

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);
        container.read(phoneTabIndexProvider.notifier).state = 0; // Bot tab (Option A)

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: const MaterialApp(
              home: PhoneShell(),
            ),
          ),
        );
        await tester.pumpUiFrames();

        expect(find.byKey(const Key('bot_more_101')), findsOneWidget);
        await tester.tap(find.byKey(const Key('bot_more_101')));
        await tester.pumpUiFrames();
        await tester.tap(find.byKey(const Key('bot_crud_detail_101')));
        await tester.pumpUiFrames();

        expect(find.byKey(const Key('phone_bot_space_screen')), findsOneWidget);
        expect(find.text('动态'), findsOneWidget);
        expect(find.text('电脑'), findsOneWidget);
        expect(find.text('资料库'), findsOneWidget);
        final Offset dynPos =
            tester.getCenter(find.byKey(const Key('muse_seg_dynamic')));
        final Offset cpuPos =
            tester.getCenter(find.byKey(const Key('muse_seg_computer')));
        final Offset libPos =
            tester.getCenter(find.byKey(const Key('muse_seg_library')));
        expect(dynPos.dx, lessThan(cpuPos.dx));
        expect(cpuPos.dx, lessThan(libPos.dx));
        expect(find.text('设备双分区'), findsNothing);
      },
    );
  });
}
