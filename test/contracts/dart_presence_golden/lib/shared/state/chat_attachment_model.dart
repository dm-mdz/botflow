import 'dart:convert';
import 'dart:typed_data';

/// Pending or sent attachment reference aligned with C11 & Desktop unified contract
/// `{attachment_id, path, sha256, name, mime_type, size_bytes}`.
class ChatAttachmentRef {
  const ChatAttachmentRef({
    required this.attachmentId,
    required this.fileName,
    required this.mimeType,
    required this.sizeBytes,
    this.path = '',
    this.sha256 = '',
    this.originDeviceId = '',
    this.previewBytes,
  });

  static const Set<String> _imageExts = <String>{
    'png',
    'jpg',
    'jpeg',
    'gif',
    'webp',
    'bmp',
    'svg',
    'heic',
    'avif',
  };
  static const Set<String> _videoExts = <String>{
    'mp4',
    'mov',
    'webm',
    'mkv',
    'avi',
    'm4v',
  };
  static const Set<String> _audioExts = <String>{
    'mp3',
    'wav',
    'ogg',
    'flac',
    'm4a',
    'aac',
    'opus',
  };
  static const Set<String> _excelExts = <String>{'xlsx', 'xls', 'csv', 'ods'};
  static const Set<String> _pptExts = <String>{'pptx', 'ppt', 'key', 'odp'};
  static const Set<String> _wordExts = <String>{'docx', 'doc', 'rtf', 'odt'};
  static const Set<String> _codeExts = <String>{
    'dart',
    'c',
    'h',
    'cpp',
    'hpp',
    'ts',
    'tsx',
    'js',
    'jsx',
    'svelte',
    'py',
    'go',
    'rs',
    'java',
    'kt',
    'swift',
    'json',
    'yaml',
    'yml',
    'toml',
    'sh',
    'sql',
    'html',
    'css',
  };
  static const Set<String> _archiveExts = <String>{
    'zip',
    'tar',
    'gz',
    'tgz',
    'bz2',
    'xz',
    '7z',
    'rar',
  };

  final String attachmentId;
  final String fileName;
  final String mimeType;
  final int sizeBytes;
  final String path;
  final String sha256;
  final String originDeviceId;
  final Uint8List? previewBytes;

  String get name => fileName;

  String get extension {
    final String source = fileName.isNotEmpty ? fileName : path;
    final String base = source.split(RegExp(r'[\\/]')).last;
    final int dot = base.lastIndexOf('.');
    if (dot <= 0 || dot >= base.length - 1) {
      return '';
    }
    return base.substring(dot + 1).toLowerCase();
  }

  /// Fine-grained media category for bubble rendering (`image|pdf|excel|ppt|word|video|audio|file`).
  String get mediaKind {
    final String lowMime = mimeType.toLowerCase();
    final String ext = extension;
    if (lowMime.startsWith('image/') || _imageExts.contains(ext)) {
      return 'image';
    }
    if (lowMime == 'application/pdf' || ext == 'pdf') {
      return 'pdf';
    }
    if (lowMime.contains('spreadsheet') ||
        lowMime.contains('excel') ||
        lowMime == 'text/csv' ||
        _excelExts.contains(ext)) {
      return 'excel';
    }
    if (lowMime.contains('presentation') ||
        lowMime.contains('powerpoint') ||
        _pptExts.contains(ext)) {
      return 'ppt';
    }
    if (lowMime.contains('wordprocessingml') ||
        lowMime == 'application/msword' ||
        _wordExts.contains(ext)) {
      return 'word';
    }
    if (lowMime.startsWith('video/') || _videoExts.contains(ext)) {
      return 'video';
    }
    if (lowMime.startsWith('audio/') || _audioExts.contains(ext)) {
      return 'audio';
    }
    if (lowMime.contains('zip') ||
        lowMime.contains('compressed') ||
        lowMime.contains('tar') ||
        _archiveExts.contains(ext)) {
      return 'archive';
    }
    if (lowMime.contains('json') ||
        lowMime.contains('javascript') ||
        lowMime.contains('typescript') ||
        _codeExts.contains(ext)) {
      return 'code';
    }
    return 'file';
  }

  String get wireKind {
    final String k = mediaKind;
    if (k == 'image' || k == 'video' || k == 'audio') {
      return k;
    }
    return 'file';
  }

  bool get isImage => mediaKind == 'image';

  String get formattedSize {
    if (sizeBytes <= 0) {
      return '0 B';
    }
    if (sizeBytes < 1024) {
      return '$sizeBytes B';
    }
    if (sizeBytes < 1024 * 1024) {
      return '${(sizeBytes / 1024).toStringAsFixed(1)} KB';
    }
    return '${(sizeBytes / (1024 * 1024)).toStringAsFixed(1)} MB';
  }

  Map<String, Object?> toWireJson() => <String, Object?>{
        'attachment_id': attachmentId,
        'path': path,
        'sha256': sha256,
        if (originDeviceId.isNotEmpty) 'origin_device_id': originDeviceId,
        'name': fileName,
        'mime_type': mimeType,
        'size_bytes': sizeBytes,
        'kind': wireKind,
      };

  static List<ChatAttachmentRef> parseList(
    Object? rawAttachments,
    Object? rawAttachmentsJson,
  ) {
    List<Object?>? rawList;
    if (rawAttachments is List<Object?>) {
      rawList = rawAttachments;
    } else if (rawAttachmentsJson is List<Object?>) {
      rawList = rawAttachmentsJson;
    } else if (rawAttachmentsJson is String &&
        rawAttachmentsJson.trim().isNotEmpty) {
      try {
        final Object? decoded = jsonDecode(rawAttachmentsJson);
        if (decoded is List<Object?>) {
          rawList = decoded;
        }
      } on Object {
        rawList = null;
      }
    }
    if (rawList == null || rawList.isEmpty) {
      return const <ChatAttachmentRef>[];
    }

    final List<ChatAttachmentRef> result = <ChatAttachmentRef>[];
    for (int i = 0; i < rawList.length; i += 1) {
      final Object? item = rawList[i];
      if (item is! Map<Object?, Object?>) {
        continue;
      }
      final String path = (item['path'] ?? '').toString().trim();
      final String rawName =
          (item['name'] ?? item['file_name'] ?? '').toString().trim();
      final String fallbackName = path.isNotEmpty
          ? path.split(RegExp(r'[\\/]')).last
          : 'attachment-${i + 1}';
      final String name = rawName.isNotEmpty ? rawName : fallbackName;
      final String mime = (item['mime_type'] ??
              item['mime'] ??
              'application/octet-stream')
          .toString()
          .trim();
      final String id = (item['attachment_id'] ??
              item['attach_id'] ??
              item['id'] ??
              'att_${i + 1}_$name')
          .toString()
          .trim();
      final int size =
          ((item['size_bytes'] ?? item['size']) as num?)?.toInt() ?? 0;
      final String sha = (item['sha256'] ?? '').toString().trim();
      final String originDev = (item['origin_device_id'] ??
              item['device_id'] ??
              item['deviceId'] ??
              '')
          .toString()
          .trim();
      result.add(
        ChatAttachmentRef(
          attachmentId: id,
          fileName: name,
          mimeType: mime.isEmpty ? 'application/octet-stream' : mime,
          sizeBytes: size > 0 ? size : 0,
          path: path,
          sha256: sha,
          originDeviceId: originDev,
        ),
      );
    }
    return List<ChatAttachmentRef>.unmodifiable(result);
  }
}
