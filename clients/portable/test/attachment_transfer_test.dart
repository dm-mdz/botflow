import 'dart:async';
import 'dart:convert';

import 'package:crypto/crypto.dart';
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/plat/network_type_channel.dart';
import 'package:botflow_portable/shared/media/attachment_transfer.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/gen/wire.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';
import 'package:botflow_portable/shared/widgets/chat_widgets.dart';

import 'support/test_fixtures.dart';

class _ThrowingAttachRpc implements PortableRpcClient {
  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    throw StateError('附件传输通道断开');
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

class _FakeRpcClient implements PortableRpcClient {
  int fastSaveCalls = 0;
  int? lastLinkId;
  Map<String, Object?>? lastParams;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    fastSaveCalls += 1;
    lastLinkId = linkId;
    lastParams = params;
    return <String, Object?>{'attachment_id': 'att_fast_1'};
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

class _FakeBlobTransport implements BlobChannelTransport {
  bool dedupHit = false;
  int? failAtChunkIndex;
  int initCalls = 0;
  int chunkCalls = 0;
  int commitCalls = 0;
  int attachReqCalls = 0;
  List<Uint8List> downloadChunks = <Uint8List>[];

  @override
  Future<Map<String, Object?>> sendUploadInit({
    required int subtype,
    required String sha256Hex,
    required int sizeBytes,
    required String mimeType,
    required String fileName,
  }) async {
    expect(subtype, equals(BlobSubtypes.uploadInit));
    initCalls += 1;
    return <String, Object?>{
      'dedup_hit': dedupHit,
      'upload_id': 'up_1',
      'attachment_id': dedupHit ? 'att_dedup_hit' : null,
    };
  }

  @override
  Future<void> sendUploadChunk({
    required int subtype,
    required String uploadId,
    required int chunkIndex,
    required Uint8List data,
  }) async {
    expect(subtype, equals(BlobSubtypes.uploadChunk));
    expect(data.length, lessThanOrEqualTo(WireFrameLimits.blobChunkMaxBytes));
    chunkCalls += 1;
    await Future<void>.delayed(const Duration(milliseconds: 2));
    if (failAtChunkIndex != null && chunkIndex == failAtChunkIndex) {
      throw StateError('simulated chunk #$chunkIndex failure');
    }
  }

  @override
  Future<String> sendUploadCommit({
    required int commitSubtype,
    required int ackSubtype,
    required String uploadId,
    required String sha256Hex,
  }) async {
    expect(commitSubtype, equals(BlobSubtypes.uploadCommit));
    expect(ackSubtype, equals(BlobSubtypes.uploadAck));
    commitCalls += 1;
    return 'att_blob_committed';
  }

  @override
  Stream<Uint8List> requestAttachmentChunks({
    required int reqSubtype,
    required int chunkSubtype,
    required String attachmentId,
  }) async* {
    expect(reqSubtype, equals(BlobSubtypes.attachReq));
    expect(chunkSubtype, equals(BlobSubtypes.attachChunk));
    attachReqCalls += 1;
    for (final Uint8List chunk in downloadChunks) {
      yield chunk;
    }
  }
}

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  test('AttachmentTransfer rejects 0B and > 50MiB uploads and clamps preview width',
      () async {
    final AttachmentTransferService svc = AttachmentTransferService(
      rpcClient: _FakeRpcClient(),
      blobTransport: _FakeBlobTransport(),
      networkTypeChannel: NetworkTypeChannel(),
    );

    final AttachmentUploadResult emptyRes = await svc.upload(
      fileName: 'empty.bin',
      mimeType: 'application/octet-stream',
      bytes: Uint8List(0),
    );
    expect(emptyRes.ok, isFalse);
    expect(emptyRes.track, equals(UploadTrack.rejected));

    expect(
      AttachmentTransferService.classifyUploadSize(
        WireFrameLimits.blobFileMaxBytes + 1,
      ),
      equals(UploadTrack.rejected),
    );
    expect(
      AttachmentTransferService.clampedPreviewWidth(4096),
      equals(2048),
    );
  });

  test(
    'AttachmentTransfer fast RPC sends real content_b64 (< 1 MiB) and > 700 KiB routes to chunked BLOB (window <= 4 + dedup + error drain)',
    () async {
      final _FakeRpcClient rpc = _FakeRpcClient();
      final _FakeBlobTransport blob = _FakeBlobTransport();
      final AttachmentTransferService svc = AttachmentTransferService(
        rpcClient: rpc,
        blobTransport: blob,
        networkTypeChannel: NetworkTypeChannel(),
      );

      // 1. <= 700 KiB goes to fast RPC 5700 with real base64 content (< 1 MiB frame ceiling).
      final Uint8List smallPayload =
          Uint8List.fromList(utf8.encode('hello-botflow-portable-attachment'));
      final AttachmentUploadResult smallRes = await svc.upload(
        fileName: 'small.txt',
        mimeType: 'text/plain',
        bytes: smallPayload,
      );
      expect(smallRes.ok, isTrue);
      expect(smallRes.track, equals(UploadTrack.fastRpc));
      expect(rpc.fastSaveCalls, equals(1));
      expect(rpc.lastLinkId, equals(BfRpcIds.toolAttachmentSave));
      final String sentB64 = rpc.lastParams?['content_b64'] as String;
      expect(base64Decode(sentB64), equals(smallPayload));

      // Verify max fast RPC raw payload (700 KiB) stays strictly below 1 MiB after base64.
      final int maxB64Bytes =
          ((AttachmentTransferService.fastRpcMaxRawBytes + 2) ~/ 3) * 4;
      expect(maxB64Bytes, lessThan(WireFrameLimits.rpcMaxBytes));

      // 2. > 700 KiB (e.g. 2 MiB = 8 chunks) goes to chunked BLOB with window <= 4.
      final Uint8List twoMiB = Uint8List(2 * 1024 * 1024);
      final AttachmentUploadResult chunkRes = await svc.upload(
        fileName: 'bundle.zip',
        mimeType: 'application/zip',
        bytes: twoMiB,
      );
      expect(chunkRes.ok, isTrue);
      expect(chunkRes.track, equals(UploadTrack.chunkedBlob));
      expect(chunkRes.dedupHit, isFalse);
      expect(chunkRes.chunksSent, equals(8));
      expect(chunkRes.maxObservedInFlight, lessThanOrEqualTo(4));
      expect(blob.commitCalls, equals(1));

      // 3. SHA-256 dedup hit short-circuits chunk transfer.
      blob.dedupHit = true;
      final int prevChunks = blob.chunkCalls;
      final AttachmentUploadResult dedupRes = await svc.upload(
        fileName: 'bundle.zip',
        mimeType: 'application/zip',
        bytes: twoMiB,
      );
      expect(dedupRes.ok, isTrue);
      expect(dedupRes.dedupHit, isTrue);
      expect(blob.chunkCalls, equals(prevChunks));

      // 4. Concurrent chunk failure drains in-flight tasks cleanly without unhandled async leak.
      blob.dedupHit = false;
      blob.failAtChunkIndex = 1;
      await expectLater(
        svc.upload(
          fileName: 'broken.zip',
          mimeType: 'application/zip',
          bytes: twoMiB,
        ),
        throwsStateError,
      );
      expect(blob.commitCalls, equals(1));
    },
  );

  test(
    'AttachmentTransfer prompts on cellular > 5MiB, enforces OOM byte ceiling, and checks SHA-256',
    () async {
      const MethodChannel mockNet = MethodChannel('test.botflow/net_cellular');
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
          .setMockMethodCallHandler(mockNet, (MethodCall call) async {
        if (call.method == 'getNetworkType') {
          return 'cellular';
        }
        return null;
      });
      addTearDown(() {
        TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
            .setMockMethodCallHandler(mockNet, null);
      });

      final _FakeBlobTransport blob = _FakeBlobTransport();
      final AttachmentTransferService svc = AttachmentTransferService(
        rpcClient: _FakeRpcClient(),
        blobTransport: blob,
        networkTypeChannel: NetworkTypeChannel(channel: mockNet),
      );

      bool promptShown = false;
      final AttachmentDownloadResult cancelled = await svc.download(
        attachmentId: 'att-large',
        fileName: 'video.mp4',
        declaredSizeBytes: 6 * 1024 * 1024,
        expectedSha256Hex: 'deadbeef',
        confirmCellularDownload: ({
          required String fileName,
          required int sizeBytes,
        }) async {
          promptShown = true;
          return false;
        },
      );
      expect(promptShown, isTrue);
      expect(cancelled.ok, isFalse);
      expect(cancelled.cancelledByCellularPrompt, isTrue);
      expect(blob.attachReqCalls, equals(0));

      // Oversized stream exceeding declaredSizeBytes must abort immediately (anti-OOM).
      blob.downloadChunks = <Uint8List>[
        Uint8List(64),
        Uint8List(64),
      ];
      bool discardedOverflow = false;
      final AttachmentDownloadResult overflow = await svc.download(
        attachmentId: 'att-oom',
        fileName: 'bomb.bin',
        declaredSizeBytes: 100,
        expectedSha256Hex: 'abcd',
        confirmCellularDownload: ({
          required String fileName,
          required int sizeBytes,
        }) async =>
            true,
        onDiscardTempFile: () => discardedOverflow = true,
      );
      expect(overflow.ok, isFalse);
      expect(overflow.sizeLimitExceeded, isTrue);
      expect(discardedOverflow, isTrue);

      // Corrupt hash triggers discard.
      blob.downloadChunks = <Uint8List>[
        Uint8List.fromList(<int>[1, 2, 3, 4]),
      ];
      bool discardedBadHash = false;
      final AttachmentDownloadResult badHash = await svc.download(
        attachmentId: 'att-corrupt',
        fileName: 'report.pdf',
        declaredSizeBytes: 6 * 1024 * 1024,
        expectedSha256Hex: '0000000000000000',
        confirmCellularDownload: ({
          required String fileName,
          required int sizeBytes,
        }) async =>
            true,
        onDiscardTempFile: () => discardedBadHash = true,
      );
      expect(badHash.ok, isFalse);
      expect(badHash.checksumMismatch, isTrue);
      expect(discardedBadHash, isTrue);

      // Valid hash succeeds.
      final Uint8List validPayload = Uint8List.fromList(<int>[9, 8, 7, 6]);
      blob.downloadChunks = <Uint8List>[validPayload];
      final String expectedHash = sha256.convert(validPayload).toString();
      final AttachmentDownloadResult okDownload = await svc.download(
        attachmentId: 'att-ok',
        fileName: 'ok.bin',
        declaredSizeBytes: 4,
        expectedSha256Hex: expectedHash,
        confirmCellularDownload: ({
          required String fileName,
          required int sizeBytes,
        }) async =>
            true,
      );
      expect(okDownload.ok, isTrue);
      expect(okDownload.bytes, equals(validPayload));
    },
  );

  group('Attachment Upload Error Guard (SnackBar + Draft Preserved)', () {
    testWidgets(
      'picker exception shows Chinese error SnackBar and keeps draft intact',
      (WidgetTester tester) async {
        final BotItem bot = buildInitialWorkspaceState().botById(101)!;
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            extra: <Override>[
              generalAttachmentPickerProvider.overrideWithValue(
                () async => throw Exception('文件超过 16 MiB 限制'),
              ),
            ],
          ),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: Scaffold(body: ChatComposerBar(bot: bot, convId: 101)),
            ),
          ),
        );

        const String draft = '这段未发出的长草稿绝不能丢失';
        await tester.enterText(
          find.byKey(const Key('chat_composer_input_101')),
          draft,
        );
        await tester.pump();

        await tester.tap(find.byKey(const Key('composer_attach_btn')));
        await tester.pumpUiFrames();
        await tester.tap(find.byKey(const Key('composer_attach_file_item')));
        await tester.pumpUiFrames();

        expect(find.textContaining('文件超过 16 MiB 限制'), findsOneWidget);
        expect(container.read(chatProvider).draftFor(101), equals(draft));
        final TextField tf = tester.widget<TextField>(
          find.byKey(const Key('chat_composer_input_101')),
        );
        expect(tf.controller?.text, equals(draft));
      },
    );

    testWidgets(
      'transport upload exception shows Chinese error SnackBar and preserves draft',
      (WidgetTester tester) async {
        final BotItem bot = buildInitialWorkspaceState().botById(101)!;
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: _ThrowingAttachRpc(),
            extra: <Override>[
              generalAttachmentPickerProvider.overrideWithValue(
                () async => AudioUploadCandidate(
                  fileName: 'huge.mp4',
                  mimeType: 'video/mp4',
                  bytes: Uint8List.fromList(<int>[1, 2, 3, 4]),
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
              theme: buildBotFlowTheme(Brightness.light),
              home: Scaffold(body: ChatComposerBar(bot: bot, convId: 101)),
            ),
          ),
        );

        const String draft = '附件失败后草稿仍然保留';
        await tester.enterText(
          find.byKey(const Key('chat_composer_input_101')),
          draft,
        );
        await tester.pump();

        await tester.tap(find.byKey(const Key('composer_attach_btn')));
        await tester.pumpUiFrames();
        await tester.tap(find.byKey(const Key('composer_attach_file_item')));
        await tester.pumpUiFrames();

        expect(find.textContaining('已保留'), findsOneWidget);
        expect(container.read(chatProvider).draftFor(101), equals(draft));
      },
    );
  });
}
