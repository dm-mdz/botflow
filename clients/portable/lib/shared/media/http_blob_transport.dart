import 'dart:async';
import 'dart:convert';
import 'dart:io';
import 'dart:typed_data';

import 'package:crypto/crypto.dart';

import '../proto/http_ws_transport.dart';
import '../proto/primary_connector.dart';
import 'attachment_transfer.dart';

/// Real HTTP streaming attachment transport targeting C11 `botflow-core`:
/// - `POST /file/upload` with fixed `<= 64 KiB` raw binary chunks (zero Base64,
///   zero full-file memory buffering, up to 512 MiB)
/// - `GET /file/<token>?thumb=1` & `GET /file/<token>` for image thumbnail & original preview
/// - Implements [BlobChannelTransport] so legacy chunked uploads also hit live C11 storage.
class HttpBlobChannelTransport implements BlobChannelTransport {
  HttpBlobChannelTransport({
    required PrimaryConnectionConfig? Function() configProvider,
    this.uploadTimeout = const Duration(minutes: 5),
    this.previewTimeout = const Duration(seconds: 25),
  }) : _configProvider = configProvider;

  static const int streamChunkSizeBytes = 64 * 1024; // 64 KiB strictly
  static const int maxStreamUploadBytes = 512 * 1024 * 1024; // 512 MiB

  final PrimaryConnectionConfig? Function() _configProvider;
  final Duration uploadTimeout;
  final Duration previewTimeout;

  // Staging files for BlobChannelTransport chunked compatibility.
  final Map<String, _StagedBlobUpload> _staged = <String, _StagedBlobUpload>{};

  HttpClient _buildClient(PrimaryConnectionConfig cfg) {
    final HttpClient client = HttpClient();
    client.connectionTimeout = cfg.connectTimeout;
    if (cfg.normalizedScheme == 'https') {
      final String expected =
          cfg.spkiFingerprint.trim().toLowerCase().replaceAll(':', '');
      client.badCertificateCallback =
          (X509Certificate cert, String host, int port) {
        if (expected.isEmpty) {
          return false;
        }
        final String derSha = sha256.convert(cert.der).toString().toLowerCase();
        return PrimaryConnector.verifySpkiFingerprint(expected, derSha);
      };
    }
    return client;
  }

  /// Streams raw bytes from [chunkStream] to `POST /file/upload` in strictly
  /// `<= 64 KiB` slices without Base64 encoding or whole-file RAM buffering.
  ///
  /// Returns C11 JSON `{ok, attachment_id, path, name, size_bytes, mime_type, sha256, delivery_mode}`.
  Future<Map<String, Object?>> streamUpload({
    required String fileName,
    required String mimeType,
    required int sizeBytes,
    required Stream<List<int>> chunkStream,
    int projId = 0,
    void Function(int sentBytes, int totalBytes)? onProgress,
  }) async {
    final PrimaryConnectionConfig? cfg = _configProvider();
    if (cfg == null || cfg.host.trim().isEmpty) {
      return const <String, Object?>{
        'ok': false,
        'error_message': '尚未连接主设备，无法上传文件',
      };
    }
    if (sizeBytes <= 0) {
      return const <String, Object?>{
        'ok': false,
        'error_message': '文件为空，无法上传',
      };
    }
    if (sizeBytes > maxStreamUploadBytes) {
      return const <String, Object?>{
        'ok': false,
        'error_message': '文件体积超过 512 MB 流式上传上限',
      };
    }

    final HttpClient client = _buildClient(cfg);
    int chunksEmitted = 0;
    int maxChunkObserved = 0;
    int sentBytes = 0;

    try {
      final Uri uri = Uri.parse('${cfg.baseHttpUrl}/file/upload');
      final HttpClientRequest req =
          await client.postUrl(uri).timeout(cfg.connectTimeout);
      req.headers.set(
        HttpHeaders.contentTypeHeader,
        'application/octet-stream',
      );
      req.headers.set('X-BotFlow-Filename', Uri.encodeComponent(fileName));
      req.headers.set(
        'X-BotFlow-Mime',
        mimeType.trim().isEmpty ? 'application/octet-stream' : mimeType.trim(),
      );
      if (projId > 0) {
        req.headers.set('X-BotFlow-Proj-Id', projId.toString());
      }
      if (cfg.authToken.isNotEmpty) {
        req.headers.set(
          HttpHeaders.authorizationHeader,
          'Bearer ${cfg.authToken}',
        );
        req.headers.set('X-BotFlow-Token', cfg.authToken);
      }
      req.contentLength = sizeBytes;
      req.bufferOutput = false;

      // Pipe <=64 KiB slices through IOSink.addStream so socket backpressure
      // naturally throttles disk reads on slow uplinks (zero OOM buffering).
      Stream<List<int>> boundedSliceStream() async* {
        await for (final List<int> incoming in chunkStream) {
          if (incoming.isEmpty) {
            continue;
          }
          int offset = 0;
          while (offset < incoming.length) {
            final int end = (offset + streamChunkSizeBytes < incoming.length)
                ? (offset + streamChunkSizeBytes)
                : incoming.length;
            final List<int> slice = incoming is Uint8List
                ? Uint8List.sublistView(incoming, offset, end)
                : incoming.sublist(offset, end);
            chunksEmitted += 1;
            if (slice.length > maxChunkObserved) {
              maxChunkObserved = slice.length;
            }
            sentBytes += slice.length;
            yield slice;
            onProgress?.call(sentBytes, sizeBytes);
            offset = end;
          }
        }
      }

      await req.addStream(boundedSliceStream());

      final HttpClientResponse resp =
          await req.close().timeout(uploadTimeout);
      final String body =
          await utf8.decoder.bind(resp).join().timeout(uploadTimeout);
      final Object? decoded = jsonDecode(body);
      if (decoded is Map<Object?, Object?>) {
        final Map<String, Object?> out = <String, Object?>{};
        decoded.forEach((Object? k, Object? v) {
          if (k != null) {
            out[k.toString()] = v;
          }
        });
        out['chunks_sent'] = chunksEmitted;
        out['max_chunk_bytes'] = maxChunkObserved;
        if (resp.statusCode >= 400 || out['ok'] == false) {
          out['ok'] = false;
          final Object? err = out['error'];
          if (err is Map<Object?, Object?> && err['message'] != null) {
            out['error_message'] = err['message'].toString();
          }
        }
        return out;
      }
      return <String, Object?>{
        'ok': false,
        'error_message': '上传响应解析失败（HTTP ${resp.statusCode}）',
      };
    } on Object catch (e) {
      return <String, Object?>{
        'ok': false,
        'error_message': '流式上传失败：$e',
      };
    } finally {
      client.close(force: true);
    }
  }

  /// Fetches image thumbnail (`thumb=1`, 640px JPEG), original inline bytes,
  /// or original attachment download (`?download=1&filename=<encoded>`)
  /// from C11 `GET <baseUrl>/file/<token>`.
  Future<Uint8List?> fetchPreviewBytes({
    required String token,
    bool thumb = false,
    bool download = false,
    String? fileName,
  }) async {
    final PrimaryConnectionConfig? cfg = _configProvider();
    if (cfg == null || cfg.host.trim().isEmpty || token.trim().isEmpty) {
      return null;
    }
    final HttpClient client = _buildClient(cfg);
    try {
      final String cleanTok = token.trim().replaceFirst(RegExp(r'^/file/'), '');
      final String cleanName = (fileName ?? '').trim();
      final String suffix;
      if (download) {
        suffix = cleanName.isNotEmpty
            ? '?download=1&filename=${Uri.encodeQueryComponent(cleanName)}'
            : '?download=1';
      } else if (thumb) {
        suffix = '?thumb=1';
      } else {
        suffix = '';
      }
      final Uri uri = Uri.parse('${cfg.baseHttpUrl}/file/$cleanTok$suffix');
      final HttpClientRequest req =
          await client.getUrl(uri).timeout(cfg.connectTimeout);
      final HttpClientResponse resp =
          await req.close().timeout(previewTimeout);
      if (resp.statusCode != 200) {
        await resp.drain<void>();
        return null;
      }
      final BytesBuilder builder = BytesBuilder(copy: false);
      await for (final List<int> chunk in resp) {
        builder.add(chunk);
      }
      return builder.takeBytes();
    } on Object {
      return null;
    } finally {
      client.close(force: true);
    }
  }

  @override
  Future<Map<String, Object?>> sendUploadInit({
    required int subtype,
    required String sha256Hex,
    required int sizeBytes,
    required String mimeType,
    required String fileName,
  }) async {
    final String uploadId =
        'http_up_${DateTime.now().microsecondsSinceEpoch}_${_staged.length}';
    final Directory tmpDir =
        await Directory.systemTemp.createTemp('bf_blob_up_');
    final File tmpFile = File('${tmpDir.path}/payload.bin');
    final IOSink sink = tmpFile.openWrite();
    _staged[uploadId] = _StagedBlobUpload(
      dir: tmpDir,
      file: tmpFile,
      sink: sink,
      fileName: fileName,
      mimeType: mimeType,
      sizeBytes: sizeBytes,
    );
    return <String, Object?>{
      'dedup_hit': false,
      'upload_id': uploadId,
    };
  }

  @override
  Future<void> sendUploadChunk({
    required int subtype,
    required String uploadId,
    required int chunkIndex,
    required Uint8List data,
  }) async {
    final _StagedBlobUpload? st = _staged[uploadId];
    if (st == null) {
      throw StateError('Unknown uploadId: $uploadId');
    }
    // Stream contiguous chunks directly to disk to avoid retaining upload payloads in RAM.
    if (chunkIndex == st.nextContiguousIndex) {
      st.sink.add(data);
      st.writtenBytes += data.length;
      st.nextContiguousIndex += 1;
      while (st.outOfOrderChunks.containsKey(st.nextContiguousIndex)) {
        final Uint8List buffered =
            st.outOfOrderChunks.remove(st.nextContiguousIndex)!;
        st.sink.add(buffered);
        st.writtenBytes += buffered.length;
        st.nextContiguousIndex += 1;
      }
      return;
    }
    if (chunkIndex > st.nextContiguousIndex) {
      if (st.outOfOrderChunks.length >= 16) {
        throw StateError('Out-of-order upload window exceeded');
      }
      st.outOfOrderChunks[chunkIndex] = Uint8List.fromList(data);
    }
  }

  @override
  Future<String> sendUploadCommit({
    required int commitSubtype,
    required int ackSubtype,
    required String uploadId,
    required String sha256Hex,
  }) async {
    final _StagedBlobUpload? st = _staged.remove(uploadId);
    if (st == null) {
      throw StateError('Unknown uploadId: $uploadId');
    }
    try {
      final List<int> remaining = st.outOfOrderChunks.keys.toList()..sort();
      for (final int idx in remaining) {
        final Uint8List chunk = st.outOfOrderChunks[idx]!;
        st.sink.add(chunk);
        st.writtenBytes += chunk.length;
      }
      st.outOfOrderChunks.clear();
      await st.sink.flush();
      await st.sink.close();

      final Map<String, Object?> resp = await streamUpload(
        fileName: st.fileName,
        mimeType: st.mimeType,
        sizeBytes: st.writtenBytes > 0 ? st.writtenBytes : st.sizeBytes,
        chunkStream: st.file.openRead(),
      );
      if (resp['ok'] != true) {
        throw StateError(
          (resp['error_message'] ?? '流式上传提交失败').toString(),
        );
      }
      return (resp['attachment_id'] ?? 'att_$sha256Hex').toString();
    } finally {
      try {
        await st.sink.close();
      } on Object {
        // Ignore already closed sink.
      }
      try {
        if (await st.dir.exists()) {
          await st.dir.delete(recursive: true);
        }
      } on Object {
        // Ignore cleanup failure.
      }
    }
  }

  @override
  Stream<Uint8List> requestAttachmentChunks({
    required int reqSubtype,
    required int chunkSubtype,
    required String attachmentId,
  }) async* {
    final PrimaryConnectionConfig? cfg = _configProvider();
    final String safeToken = attachmentId.trim();
    if (cfg == null || cfg.host.trim().isEmpty || safeToken.isEmpty) {
      return;
    }
    final HttpClient client = _buildClient(cfg);
    try {
      final Uri uri = Uri.parse(
        '${cfg.baseHttpUrl}/file/${Uri.encodeComponent(safeToken)}',
      );
      final HttpClientRequest req =
          await client.getUrl(uri).timeout(cfg.connectTimeout);
      if (cfg.authToken.isNotEmpty) {
        req.headers.set(
          HttpHeaders.authorizationHeader,
          'Bearer ${cfg.authToken}',
        );
        req.headers.set('X-BotFlow-Token', cfg.authToken);
      }
      final HttpClientResponse resp =
          await req.close().timeout(cfg.requestTimeout);
      if (resp.statusCode != HttpStatus.ok) {
        await resp.drain<void>();
        return;
      }
      await for (final List<int> chunk in resp) {
        if (chunk.isEmpty) {
          continue;
        }
        int off = 0;
        while (off < chunk.length) {
          final int end = (off + streamChunkSizeBytes < chunk.length)
              ? (off + streamChunkSizeBytes)
              : chunk.length;
          yield chunk is Uint8List
              ? Uint8List.sublistView(chunk, off, end)
              : Uint8List.fromList(chunk.sublist(off, end));
          off = end;
        }
      }
    } on Object {
      // Stream ends cleanly on transport error.
    } finally {
      client.close(force: true);
    }
  }
}

class _StagedBlobUpload {
  _StagedBlobUpload({
    required this.dir,
    required this.file,
    required this.sink,
    required this.fileName,
    required this.mimeType,
    required this.sizeBytes,
  });

  final Directory dir;
  final File file;
  final IOSink sink;
  final String fileName;
  final String mimeType;
  final int sizeBytes;
  int nextContiguousIndex = 0;
  int writtenBytes = 0;
  final Map<int, Uint8List> outOfOrderChunks = <int, Uint8List>{};
}
