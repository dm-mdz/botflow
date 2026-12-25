import 'dart:io';
import 'dart:typed_data';

import 'package:file_picker/file_picker.dart';
import 'package:image_picker/image_picker.dart';

import '../shared/state/app_providers.dart';

/// Real platform file, image gallery, and audio attachment picker backed by
/// `file_picker` (`withReadStream: true` so >20 MiB files never buffer into RAM)
/// and `image_picker`.
class AttachmentPickerService {
  AttachmentPickerService({ImagePicker? imagePicker})
      : _imagePicker = imagePicker ?? ImagePicker();

  final ImagePicker _imagePicker;

  static String inferMimeType(String fileName) {
    final String lower = fileName.trim().toLowerCase();
    final int dot = lower.lastIndexOf('.');
    final String ext =
        (dot >= 0 && dot < lower.length - 1) ? lower.substring(dot + 1) : '';
    return switch (ext) {
      'png' => 'image/png',
      'jpg' || 'jpeg' => 'image/jpeg',
      'gif' => 'image/gif',
      'webp' => 'image/webp',
      'bmp' => 'image/bmp',
      'heic' => 'image/heic',
      'svg' => 'image/svg+xml',
      'pdf' => 'application/pdf',
      'mp4' || 'm4v' => 'video/mp4',
      'mov' => 'video/quicktime',
      'webm' => 'video/webm',
      'mkv' => 'video/x-matroska',
      'mp3' => 'audio/mpeg',
      'wav' => 'audio/wav',
      'm4a' => 'audio/mp4',
      'ogg' => 'audio/ogg',
      'flac' => 'audio/flac',
      'aac' => 'audio/aac',
      'csv' => 'text/csv',
      'json' => 'application/json',
      'md' => 'text/markdown',
      'txt' || 'log' => 'text/plain',
      'zip' => 'application/zip',
      'xlsx' =>
        'application/vnd.openxmlformats-officedocument.spreadsheetml.sheet',
      'xls' => 'application/vnd.ms-excel',
      'docx' =>
        'application/vnd.openxmlformats-officedocument.wordprocessingml.document',
      'doc' => 'application/msword',
      'pptx' =>
        'application/vnd.openxmlformats-officedocument.presentationml.presentation',
      'ppt' => 'application/vnd.ms-powerpoint',
      _ => 'application/octet-stream',
    };
  }

  /// Opens the native system file picker with streaming enabled (zero OOM on large files).
  Future<AudioUploadCandidate?> pickGeneralFile() async {
    final FilePickerResult? result = await FilePicker.platform.pickFiles(
      type: FileType.any,
      withData: false,
      withReadStream: true,
    );
    if (result == null || result.files.isEmpty) {
      return null;
    }
    return _candidateFromPlatformFile(result.files.first);
  }

  /// Opens the native system photo library via `image_picker`.
  Future<AudioUploadCandidate?> pickGalleryImage() async {
    final XFile? xfile = await _imagePicker.pickImage(
      source: ImageSource.gallery,
    );
    if (xfile == null) {
      return null;
    }
    final int size = await xfile.length();
    final String name = xfile.name.isNotEmpty ? xfile.name : 'photo.jpg';
    final String mime = xfile.mimeType ?? inferMimeType(name);
    final Uint8List previewBytes =
        size <= 4 * 1024 * 1024 ? await xfile.readAsBytes() : Uint8List(0);
    return AudioUploadCandidate(
      fileName: name,
      mimeType: mime,
      bytes: previewBytes,
      filePath: xfile.path,
      sizeBytes: size,
      openRead: () => xfile.openRead(),
    );
  }

  /// Opens the native audio file picker with streaming enabled.
  Future<AudioUploadCandidate?> pickAudioFile() async {
    final FilePickerResult? result = await FilePicker.platform.pickFiles(
      type: FileType.audio,
      withData: false,
      withReadStream: true,
    );
    if (result == null || result.files.isEmpty) {
      return null;
    }
    return _candidateFromPlatformFile(
      result.files.first,
      fallbackMime: 'audio/mpeg',
    );
  }

  Future<AudioUploadCandidate?> _candidateFromPlatformFile(
    PlatformFile file, {
    String? fallbackMime,
  }) async {
    final String name = file.name.isNotEmpty ? file.name : 'attachment.bin';
    final String mime = inferMimeType(name) == 'application/octet-stream' &&
            fallbackMime != null
        ? fallbackMime
        : inferMimeType(name);
    final String? path = file.path;
    final int size = file.size;

    // Small files (<= 700 KiB) or small images (<= 4 MiB) can also keep preview bytes in memory,
    // while large files (> 700 KiB / > 20 MiB) stay purely streaming via `filePath` / `openRead`.
    Uint8List inlineBytes = file.bytes ?? Uint8List(0);
    if (inlineBytes.isEmpty &&
        path != null &&
        path.isNotEmpty &&
        size > 0 &&
        size <= 700 * 1024) {
      try {
        inlineBytes = await File(path).readAsBytes();
      } on Object {
        inlineBytes = Uint8List(0);
      }
    }

    Stream<List<int>> Function()? streamFactory;
    if (path != null && path.isNotEmpty) {
      streamFactory = () => File(path).openRead();
    } else if (file.readStream != null) {
      final Stream<List<int>> oneShot = file.readStream!;
      streamFactory = () => oneShot;
    }

    return AudioUploadCandidate(
      fileName: name,
      mimeType: mime,
      bytes: inlineBytes,
      filePath: path,
      sizeBytes: size > 0 ? size : inlineBytes.length,
      openRead: streamFactory,
    );
  }
}
