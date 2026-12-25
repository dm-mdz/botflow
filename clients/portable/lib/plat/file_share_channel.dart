import 'package:flutter/services.dart';

/// Outcome of invoking native `botflow.native/file_share` (`BF-714`).
class FileShareResult {
  const FileShareResult({
    required this.ok,
    this.error = '',
  });

  final bool ok;
  final String error;
}

/// Typed platform MethodChannel (`botflow.native/file_share`) saving or sharing
/// original attachment bytes via iOS `UIActivityViewController` or Android
/// `FileProvider` (`FLAG_GRANT_READ_URI_PERMISSION`) / `MediaStore`.
class FileShareChannel {
  FileShareChannel({MethodChannel? channel})
      : _channel = channel ?? const MethodChannel(channelName);

  static const String channelName = 'botflow.native/file_share';

  final MethodChannel _channel;

  static String sanitizeFileName(String raw) {
    final String base = raw.trim().split(RegExp(r'[\\/]')).last;
    final String cleaned = base.replaceAll(RegExp(r'[\x00-\x1F<>:"|?*]'), '_');
    return cleaned.isEmpty ? 'attachment.bin' : cleaned;
  }

  Future<FileShareResult> shareFile({
    required String fileName,
    required String mimeType,
    required Uint8List bytes,
    String? url,
  }) async {
    if (bytes.isEmpty) {
      return const FileShareResult(ok: false, error: '文件内容为空');
    }
    final String cleanName = sanitizeFileName(fileName);
    final String cleanMime =
        mimeType.trim().isEmpty ? 'application/octet-stream' : mimeType.trim();
    try {
      final Object? res = await _channel.invokeMethod<Object?>(
        'shareFile',
        <String, Object?>{
          'fileName': cleanName,
          'mimeType': cleanMime,
          'bytes': bytes,
          'url': url,
        },
      );
      if (res == true) {
        return const FileShareResult(ok: true);
      }
      if (res is Map<Object?, Object?>) {
        final bool ok = res['ok'] == true;
        final String err = (res['error'] ?? res['message'] ?? '').toString().trim();
        return FileShareResult(ok: ok, error: ok ? '' : (err.isNotEmpty ? err : '原生分享取消或失败'));
      }
      return const FileShareResult(ok: false, error: '原生保存/分享未完成');
    } on PlatformException catch (e) {
      return FileShareResult(
        ok: false,
        error: e.message?.trim().isNotEmpty == true ? e.message!.trim() : e.code,
      );
    } on Object catch (e) {
      return FileShareResult(ok: false, error: e.toString());
    }
  }
}
