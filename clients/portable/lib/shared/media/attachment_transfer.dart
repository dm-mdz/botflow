import 'dart:async';
import 'dart:convert';
import 'dart:io';
import 'dart:typed_data';

import 'package:crypto/crypto.dart';

import '../../plat/network_type_channel.dart';
import '../proto/gen/rpc.gen.dart';
import '../proto/gen/wire.gen.dart';
import '../proto/primary_connector.dart';
import 'http_blob_transport.dart';

/// Upload track chosen by strict dual-track size boundary.
enum UploadTrack {
  rejected,
  fastRpc,
  chunkedBlob,
  httpStream,
}

/// Result of an attachment upload attempt.
class AttachmentUploadResult {
  const AttachmentUploadResult({
    required this.ok,
    required this.track,
    required this.sha256Hex,
    this.dedupHit = false,
    this.attachmentId,
    this.path = '',
    this.name = '',
    this.mimeType = '',
    this.sizeBytes = 0,
    this.chunksSent = 0,
    this.maxObservedInFlight = 0,
    this.deliveryMode = '',
    this.maxChunkBytes = 0,
    this.errorMessage,
  });

  final bool ok;
  final UploadTrack track;
  final String sha256Hex;
  final bool dedupHit;
  final String? attachmentId;
  final String path;
  final String name;
  final String mimeType;
  final int sizeBytes;
  final int chunksSent;
  final int maxObservedInFlight;
  final String deliveryMode;
  final int maxChunkBytes;
  final String? errorMessage;

  /// Canonical cross-client wire object aligned with C11 `bf_biz_chat_queue.c`
  /// and Desktop (`{attachment_id, path, sha256, name, mime_type, size_bytes}`).
  Map<String, Object?> toWireJson() => <String, Object?>{
        'attachment_id': attachmentId ?? '',
        'path': path,
        'sha256': sha256Hex,
        'name': name,
        'mime_type': mimeType,
        'size_bytes': sizeBytes,
      };
}

/// Result of a verified attachment download attempt.
class AttachmentDownloadResult {
  const AttachmentDownloadResult({
    required this.ok,
    this.bytes,
    this.cancelledByCellularPrompt = false,
    this.checksumMismatch = false,
    this.sizeLimitExceeded = false,
    this.errorMessage,
  });

  final bool ok;
  final Uint8List? bytes;
  final bool cancelledByCellularPrompt;
  final bool checksumMismatch;
  final bool sizeLimitExceeded;
  final String? errorMessage;
}

/// Abstract BLOB channel transport (`:41689` / `BlobSubtypes 0x10..0x15`).
abstract class BlobChannelTransport {
  /// Sends `0x12 UploadInit`; returns `{'dedup_hit': bool, 'upload_id': String, 'attachment_id': String?}`.
  Future<Map<String, Object?>> sendUploadInit({
    required int subtype,
    required String sha256Hex,
    required int sizeBytes,
    required String mimeType,
    required String fileName,
  });

  /// Sends `0x13 UploadChunk` (`<= 256 KiB`).
  Future<void> sendUploadChunk({
    required int subtype,
    required String uploadId,
    required int chunkIndex,
    required Uint8List data,
  });

  /// Sends `0x14 UploadCommit` and awaits `0x15 UploadAck`.
  Future<String> sendUploadCommit({
    required int commitSubtype,
    required int ackSubtype,
    required String uploadId,
    required String sha256Hex,
  });

  /// Sends `0x10 AttachReq` and yields `0x11 AttachChunk` slices.
  Stream<Uint8List> requestAttachmentChunks({
    required int reqSubtype,
    required int chunkSubtype,
    required String attachmentId,
  });
}

/// Callback invoked when downloading `> 5 MiB` on a cellular network.
typedef CellularDownloadConfirmer = Future<bool> Function({
  required String fileName,
  required int sizeBytes,
});

/// Dual-track attachment uploader and cellular-safe SHA-256 verified downloader.
class AttachmentTransferService {
  AttachmentTransferService({
    required PortableRpcClient rpcClient,
    required BlobChannelTransport blobTransport,
    required NetworkTypeChannel networkTypeChannel,
  })  : _rpc = rpcClient,
        _blob = blobTransport,
        _networkType = networkTypeChannel;

  /// Raw byte ceiling for fast RPC (`700 KiB`) so base64 JSON stays strictly `< 1 MiB`
  /// (`WireFrameLimits.rpcMaxBytes`) and never triggers `DM_OVERFLOW`.
  static const int fastRpcMaxRawBytes = 700 * 1024;

  /// Unified `tool.attachment.save` inline ceiling aligned with C11 core (`16 MiB`).
  static const int toolAttachmentSaveMaxBytes = 16 * 1024 * 1024;
  /// Threshold (`20 MiB`) above which files MUST stream via `POST /file/upload`
  /// in fixed `<= 64 KiB` raw binary chunks (zero Base64, zero full-file RAM buffer).
  static const int streamHttpThresholdBytes = 20 * 1024 * 1024;
  static const int maxStreamUploadBytes =
      HttpBlobChannelTransport.maxStreamUploadBytes; // 512 MiB
  static const int maxUploadBytes = WireFrameLimits.blobFileMaxBytes; // 50 MiB
  static const int chunkSizeBytes = WireFrameLimits.blobChunkMaxBytes; // 256 KiB
  static const int maxInFlightChunks = 4;
  static const int cellularConfirmThresholdBytes = 5 * 1024 * 1024; // 5 MiB
  static const int maxPreviewDecodeWidthPx = 2048;

  final PortableRpcClient _rpc;
  final BlobChannelTransport _blob;
  final NetworkTypeChannel _networkType;

  /// Enforces image preview decode width limit `<= 2048px`.
  static int clampedPreviewWidth(int rawWidthPx) {
    if (rawWidthPx <= 0) {
      return maxPreviewDecodeWidthPx;
    }
    return rawWidthPx > maxPreviewDecodeWidthPx
        ? maxPreviewDecodeWidthPx
        : rawWidthPx;
  }

  /// Classifies upload track strictly by size boundary:
  /// - `0` or `> 50 MiB` -> rejected
  /// - `<= 700 KiB` -> fast RPC (`tool.attachment.save(5700)` with `content_b64 < 1 MiB`)
  /// - `700 KiB < size <= 50 MiB` -> `:41689` chunked BLOB (`256 KiB`, window `<= 4`)
  static UploadTrack classifyUploadSize(int sizeBytes) {
    if (sizeBytes <= 0 || sizeBytes > maxUploadBytes) {
      return UploadTrack.rejected;
    }
    if (sizeBytes <= fastRpcMaxRawBytes) {
      return UploadTrack.fastRpc;
    }
    return UploadTrack.chunkedBlob;
  }

  /// Uploads [bytes] via fast RPC (`<= 700 KiB`, base64 payload `< 1 MiB`) or
  /// chunked BLOB (`700 KiB .. 50 MiB`, `256 KiB` chunks, in-flight `<= 4`, SHA-256 dedup).
  /// On any concurrent chunk failure, cleanly drains all in-flight futures without unhandled leaks.
  Future<AttachmentUploadResult> upload({
    required String fileName,
    required String mimeType,
    required Uint8List bytes,
  }) async {
    final UploadTrack track = classifyUploadSize(bytes.length);
    if (track == UploadTrack.rejected) {
      return const AttachmentUploadResult(
        ok: false,
        track: UploadTrack.rejected,
        sha256Hex: '',
        errorMessage: '文件为空或超过 50 MB 上限',
      );
    }

    final String digestHex = sha256.convert(bytes).toString();

    if (track == UploadTrack.fastRpc) {
      return _saveViaToolAttachmentRpc(
        fileName: fileName,
        mimeType: mimeType,
        bytes: bytes,
        digestHex: digestHex,
      );
    }

    // Chunked BLOB track (700 KiB < size <= 50 MiB)
    final Map<String, Object?> initResp = await _blob.sendUploadInit(
      subtype: BlobSubtypes.uploadInit,
      sha256Hex: digestHex,
      sizeBytes: bytes.length,
      mimeType: mimeType,
      fileName: fileName,
    );
    final bool dedupHit = initResp['dedup_hit'] == true;
    if (dedupHit) {
      final Object? id = initResp['attachment_id'];
      final String path = (initResp['path'] ?? '').toString();
      return AttachmentUploadResult(
        ok: true,
        track: UploadTrack.chunkedBlob,
        sha256Hex: digestHex,
        dedupHit: true,
        attachmentId: id is String ? id : 'att_dedup_$digestHex',
        path: path,
        name: fileName,
        mimeType: mimeType,
        sizeBytes: bytes.length,
      );
    }

    final String uploadId =
        (initResp['upload_id'] as String?) ?? 'up_$digestHex';
    final int totalChunks =
        (bytes.length + chunkSizeBytes - 1) ~/ chunkSizeBytes;

    int inFlight = 0;
    int maxObservedInFlight = 0;
    int chunksSent = 0;
    Object? firstError;
    StackTrace? firstStack;
    final List<Future<void>> active = <Future<void>>[];

    for (int idx = 0; idx < totalChunks; idx += 1) {
      if (firstError != null) {
        break;
      }
      while (inFlight >= maxInFlightChunks && firstError == null) {
        await Future.any<void>(active);
      }
      if (firstError != null) {
        break;
      }

      final int start = idx * chunkSizeBytes;
      final int end = (start + chunkSizeBytes) > bytes.length
          ? bytes.length
          : (start + chunkSizeBytes);
      final Uint8List slice = Uint8List.sublistView(bytes, start, end);

      inFlight += 1;
      if (inFlight > maxObservedInFlight) {
        maxObservedInFlight = inFlight;
      }

      late final Future<void> task;
      task = _blob
          .sendUploadChunk(
            subtype: BlobSubtypes.uploadChunk,
            uploadId: uploadId,
            chunkIndex: idx,
            data: slice,
          )
          .then<void>(
            (_) {
              chunksSent += 1;
            },
            onError: (Object err, StackTrace st) {
              firstError ??= err;
              firstStack ??= st;
            },
          )
          .whenComplete(() {
        inFlight -= 1;
        active.remove(task);
      });
      active.add(task);
    }

    if (active.isNotEmpty) {
      await Future.wait<void>(
        List<Future<void>>.of(active),
        eagerError: false,
      );
    }

    if (firstError != null) {
      Error.throwWithStackTrace(firstError!, firstStack ?? StackTrace.current);
    }

    final String attachmentId = await _blob.sendUploadCommit(
      commitSubtype: BlobSubtypes.uploadCommit,
      ackSubtype: BlobSubtypes.uploadAck,
      uploadId: uploadId,
      sha256Hex: digestHex,
    );

    return AttachmentUploadResult(
      ok: true,
      track: UploadTrack.chunkedBlob,
      sha256Hex: digestHex,
      dedupHit: false,
      attachmentId: attachmentId,
      name: fileName,
      mimeType: mimeType,
      sizeBytes: bytes.length,
      chunksSent: chunksSent,
      maxObservedInFlight: maxObservedInFlight,
    );
  }

  /// Streams a file directly to C11 `POST /file/upload` in fixed `<= 64 KiB` chunks
  /// (zero Base64, zero whole-file memory buffering, up to 512 MiB) returning only
  /// server-side `path` (`delivery_mode == 'path_ref'`) for `chat.msg.send`.
  Future<AttachmentUploadResult> uploadStream({
    required String fileName,
    required String mimeType,
    required int sizeBytes,
    Stream<List<int>> Function()? openRead,
    String? filePath,
    Uint8List? fallbackBytes,
    int projId = 0,
    void Function(int sentBytes, int totalBytes)? onProgress,
  }) async {
    final int effectiveSize = sizeBytes > 0
        ? sizeBytes
        : (fallbackBytes?.length ?? 0);
    if (effectiveSize <= 0) {
      return const AttachmentUploadResult(
        ok: false,
        track: UploadTrack.rejected,
        sha256Hex: '',
        errorMessage: '文件为空，无法上传',
      );
    }
    if (effectiveSize > maxStreamUploadBytes) {
      return const AttachmentUploadResult(
        ok: false,
        track: UploadTrack.rejected,
        sha256Hex: '',
        errorMessage: '文件体积超过 512 MB 上限',
      );
    }

    // Small files with inline bytes stay on fast RPC (`<= 700 KiB`) when appropriate.
    if (effectiveSize <= fastRpcMaxRawBytes &&
        fallbackBytes != null &&
        fallbackBytes.isNotEmpty) {
      return upload(
        fileName: fileName,
        mimeType: mimeType,
        bytes: fallbackBytes,
      );
    }

    final BlobChannelTransport transport = _blob;
    if (transport is! HttpBlobChannelTransport) {
      if (fallbackBytes != null && fallbackBytes.isNotEmpty) {
        return upload(
          fileName: fileName,
          mimeType: mimeType,
          bytes: fallbackBytes,
        );
      }
      return const AttachmentUploadResult(
        ok: false,
        track: UploadTrack.rejected,
        sha256Hex: '',
        errorMessage: '当前传输通道不支持大文件流式上传',
      );
    }

    final Stream<List<int>> stream;
    if (openRead != null) {
      stream = openRead();
    } else if (filePath != null && filePath.isNotEmpty) {
      stream = File(filePath).openRead();
    } else if (fallbackBytes != null && fallbackBytes.isNotEmpty) {
      stream = Stream<List<int>>.value(fallbackBytes);
    } else {
      return const AttachmentUploadResult(
        ok: false,
        track: UploadTrack.rejected,
        sha256Hex: '',
        errorMessage: '无法打开文件读取流',
      );
    }

    final Map<String, Object?> resp = await transport.streamUpload(
      fileName: fileName,
      mimeType: mimeType,
      sizeBytes: effectiveSize,
      chunkStream: stream,
      projId: projId,
      onProgress: onProgress,
    );
    if (resp['ok'] != true) {
      return AttachmentUploadResult(
        ok: false,
        track: UploadTrack.httpStream,
        sha256Hex: '',
        name: fileName,
        mimeType: mimeType,
        sizeBytes: effectiveSize,
        errorMessage: (resp['error_message'] ?? '流式上传失败').toString(),
      );
    }

    return AttachmentUploadResult(
      ok: true,
      track: UploadTrack.httpStream,
      sha256Hex: (resp['sha256'] ?? '').toString(),
      attachmentId: (resp['attachment_id'] ?? '').toString(),
      path: (resp['path'] ?? '').toString(),
      name: (resp['name'] ?? fileName).toString(),
      mimeType: (resp['mime_type'] ?? mimeType).toString(),
      sizeBytes: (resp['size_bytes'] as num?)?.toInt() ?? effectiveSize,
      chunksSent: (resp['chunks_sent'] as num?)?.toInt() ?? 0,
      maxChunkBytes: (resp['max_chunk_bytes'] as num?)?.toInt() ?? 0,
      deliveryMode: (resp['delivery_mode'] ?? 'path_ref').toString(),
    );
  }

  /// Directly persists an inline attachment via `tool.attachment.save(5700)` enforcing
  /// the C11 `16 MiB` limit with clear user-facing error on overflow or RPC failure
  /// (never silently truncating).
  Future<AttachmentUploadResult> saveInlineAttachment({
    required String fileName,
    required String mimeType,
    required Uint8List bytes,
  }) async {
    if (bytes.isEmpty) {
      return const AttachmentUploadResult(
        ok: false,
        track: UploadTrack.rejected,
        sha256Hex: '',
        errorMessage: '附件为空，无法上传',
      );
    }
    if (bytes.length > toolAttachmentSaveMaxBytes) {
      final String mb = (bytes.length / (1024 * 1024)).toStringAsFixed(1);
      return AttachmentUploadResult(
        ok: false,
        track: UploadTrack.rejected,
        sha256Hex: '',
        name: fileName,
        mimeType: mimeType,
        sizeBytes: bytes.length,
        errorMessage: '附件「$fileName」体积 ${mb} MB 超过 16 MB 直传上限，请压缩后重试或改用小文件',
      );
    }
    final String digestHex = sha256.convert(bytes).toString();
    return _saveViaToolAttachmentRpc(
      fileName: fileName,
      mimeType: mimeType,
      bytes: bytes,
      digestHex: digestHex,
    );
  }

  Future<AttachmentUploadResult> _saveViaToolAttachmentRpc({
    required String fileName,
    required String mimeType,
    required Uint8List bytes,
    required String digestHex,
  }) async {
    final String contentB64 = base64Encode(bytes);
    try {
      final Map<String, Object?> resp = await _rpc.call(
        'tool.attachment.save',
        <String, Object?>{
          'file_name': fileName,
          'name': fileName,
          'mime_type': mimeType,
          'mime': mimeType,
          'size_bytes': bytes.length,
          'sha256': digestHex,
          'content_b64': contentB64,
        },
        linkId: BfRpcIds.toolAttachmentSave,
      );
      if (resp['ok'] == false || resp.containsKey('error_code')) {
        final String errMsg = (resp['error'] ??
                resp['error_message'] ??
                resp['message'] ??
                '保存附件失败')
            .toString();
        return AttachmentUploadResult(
          ok: false,
          track: UploadTrack.fastRpc,
          sha256Hex: digestHex,
          name: fileName,
          mimeType: mimeType,
          sizeBytes: bytes.length,
          errorMessage: errMsg,
        );
      }
      final Object? rawId = resp['attachment_id'] ?? resp['attach_id'];
      final String resolvedId = (rawId is String && rawId.trim().isNotEmpty)
          ? rawId.trim()
          : 'att_fast_$digestHex';
      final String resolvedPath = (resp['path'] ?? '').toString().trim();
      final String resolvedSha = (resp['sha256'] ?? '').toString().trim();
      final String resolvedName = (resp['name'] ?? resp['file_name'] ?? '')
          .toString()
          .trim();
      final String resolvedMime = (resp['mime_type'] ?? resp['mime'] ?? '')
          .toString()
          .trim();
      final int resolvedSize =
          (resp['size_bytes'] as num?)?.toInt() ?? bytes.length;
      return AttachmentUploadResult(
        ok: true,
        track: UploadTrack.fastRpc,
        sha256Hex: resolvedSha.isNotEmpty ? resolvedSha : digestHex,
        attachmentId: resolvedId,
        path: resolvedPath,
        name: resolvedName.isNotEmpty ? resolvedName : fileName,
        mimeType: resolvedMime.isNotEmpty ? resolvedMime : mimeType,
        sizeBytes: resolvedSize > 0 ? resolvedSize : bytes.length,
      );
    } on Object catch (err) {
      return AttachmentUploadResult(
        ok: false,
        track: UploadTrack.fastRpc,
        sha256Hex: digestHex,
        name: fileName,
        mimeType: mimeType,
        sizeBytes: bytes.length,
        errorMessage: '上传附件失败：$err',
      );
    }
  }

  /// Downloads an attachment via `0x10 AttachReq` / `0x11 AttachChunk`:
  /// - Prompts user when `isCellular() && sizeBytes > 5 MiB`.
  /// - Enforces hard memory ceiling (`<= min(maxUploadBytes, declaredSizeBytes)`) to prevent OOM.
  /// - Computes SHA-256 after reassembly and discards buffer on mismatch.
  Future<AttachmentDownloadResult> download({
    required String attachmentId,
    required String fileName,
    required int declaredSizeBytes,
    required String expectedSha256Hex,
    required CellularDownloadConfirmer confirmCellularDownload,
    void Function()? onDiscardTempFile,
  }) async {
    if (declaredSizeBytes > maxUploadBytes) {
      onDiscardTempFile?.call();
      return const AttachmentDownloadResult(
        ok: false,
        sizeLimitExceeded: true,
        errorMessage: '声明文件体积超过 50 MB 安全上限，已中止下载',
      );
    }

    final bool cellular = await _networkType.isCellular();
    if (cellular && declaredSizeBytes > cellularConfirmThresholdBytes) {
      final bool proceed = await confirmCellularDownload(
        fileName: fileName,
        sizeBytes: declaredSizeBytes,
      );
      if (!proceed) {
        return const AttachmentDownloadResult(
          ok: false,
          cancelledByCellularPrompt: true,
          errorMessage: '用户已取消移动网络下载',
        );
      }
    }

    final int hardByteLimit =
        (declaredSizeBytes > 0 && declaredSizeBytes < maxUploadBytes)
            ? declaredSizeBytes
            : maxUploadBytes;

    final BytesBuilder builder = BytesBuilder(copy: false);
    int receivedBytes = 0;
    await for (final Uint8List chunk in _blob.requestAttachmentChunks(
      reqSubtype: BlobSubtypes.attachReq,
      chunkSubtype: BlobSubtypes.attachChunk,
      attachmentId: attachmentId,
    )) {
      receivedBytes += chunk.length;
      if (receivedBytes > hardByteLimit || receivedBytes > maxUploadBytes) {
        builder.clear();
        onDiscardTempFile?.call();
        return const AttachmentDownloadResult(
          ok: false,
          sizeLimitExceeded: true,
          errorMessage: '下载流超出声明体积或 50 MB 上限，已中止并丢弃临时缓冲',
        );
      }
      builder.add(chunk);
    }
    final Uint8List downloaded = builder.takeBytes();
    final String actualSha256 = sha256.convert(downloaded).toString();
    if (actualSha256.toLowerCase() != expectedSha256Hex.trim().toLowerCase()) {
      onDiscardTempFile?.call();
      return const AttachmentDownloadResult(
        ok: false,
        checksumMismatch: true,
        errorMessage: '文件 SHA-256 校验失败，已删除损坏的临时文件',
      );
    }

    return AttachmentDownloadResult(ok: true, bytes: downloaded);
  }
}
