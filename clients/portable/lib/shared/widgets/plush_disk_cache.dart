import 'dart:convert';
import 'dart:io';
import 'dart:typed_data';

import 'package:crypto/crypto.dart';

/// Zero-plugin (`BF-691` `E2`) bounded disk cache for pre-baked plush avatar
/// PNG bytes stored in Dart stdlib `Directory.systemTemp` (`0` `path_provider`).
///
/// Enforces BOTH entry cap (`<= 64` files) and total size cap (`<= 1.5 MiB`)
/// via LRU eviction on writes, using atomic temp-file + rename swaps.
class PlushDiskCache {
  PlushDiskCache({
    Directory? rootDir,
    this.maxEntries = defaultMaxEntries,
    this.maxTotalBytes = defaultMaxTotalBytes,
  }) : _rootDir = rootDir;

  static const int defaultMaxEntries = 64;
  static const int defaultMaxTotalBytes = 1536 * 1024; // 1.5 MiB
  static const String _dirName = 'bf_plush_cache_v1';

  static PlushDiskCache shared = PlushDiskCache();

  final Directory? _rootDir;
  final int maxEntries;
  final int maxTotalBytes;

  Directory get directory =>
      _rootDir ?? Directory('${Directory.systemTemp.path}/$_dirName');

  static String fileNameForKey(String cacheKey) {
    final String digest = sha256.convert(utf8.encode(cacheKey)).toString();
    return '$digest.png';
  }

  File _fileForKey(String cacheKey) =>
      File('${directory.path}/${fileNameForKey(cacheKey)}');

  /// Reads cached PNG bytes synchronously or asynchronously; touches mtime for LRU.
  Future<Uint8List?> read(String cacheKey) async {
    try {
      final File file = _fileForKey(cacheKey);
      if (!await file.exists()) {
        return null;
      }
      final Uint8List bytes = await file.readAsBytes();
      if (bytes.isEmpty) {
        return null;
      }
      try {
        await file.setLastModified(DateTime.now());
      } on Object {
        // Non-fatal mtime touch.
      }
      return bytes;
    } on Object {
      return null;
    }
  }

  /// Writes PNG bytes atomically and enforces `<= maxEntries` & `<= maxTotalBytes` LRU caps.
  Future<bool> write(String cacheKey, Uint8List bytes) async {
    if (bytes.isEmpty || bytes.length > maxTotalBytes) {
      return false;
    }
    try {
      final Directory dir = directory;
      if (!await dir.exists()) {
        await dir.create(recursive: true);
      }
      final File target = _fileForKey(cacheKey);
      final File tmp = File(
        '${target.path}.tmp.${DateTime.now().microsecondsSinceEpoch}',
      );
      await tmp.writeAsBytes(bytes, flush: true);
      await tmp.rename(target.path);
      await _evictIfNeeded(dir, preservePath: target.path);
      return true;
    } on Object {
      return false;
    }
  }

  Future<void> _evictIfNeeded(Directory dir, {String? preservePath}) async {
    try {
      final List<({File file, int size, DateTime mtime})> entries =
          <({File file, int size, DateTime mtime})>[];
      int totalBytes = 0;
      await for (final FileSystemEntity entity in dir.list(followLinks: false)) {
        if (entity is! File || !entity.path.endsWith('.png')) {
          continue;
        }
        final FileStat stat = await entity.stat();
        if (stat.type != FileSystemEntityType.file) {
          continue;
        }
        totalBytes += stat.size;
        entries.add((file: entity, size: stat.size, mtime: stat.modified));
      }
      if (entries.length <= maxEntries && totalBytes <= maxTotalBytes) {
        return;
      }
      // Oldest mtime first.
      entries.sort((a, b) => a.mtime.compareTo(b.mtime));
      int count = entries.length;
      for (final ({File file, int size, DateTime mtime}) e in entries) {
        if (count <= maxEntries && totalBytes <= maxTotalBytes) {
          break;
        }
        if (preservePath != null && e.file.path == preservePath) {
          continue;
        }
        try {
          await e.file.delete();
          count -= 1;
          totalBytes -= e.size;
        } on Object {
          // Ignore concurrent deletion.
        }
      }
    } on Object {
      // Non-fatal eviction error.
    }
  }

  /// Counts cached `.png` files & total bytes (useful for diagnostics & tests).
  Future<({int count, int totalBytes})> stats() async {
    try {
      final Directory dir = directory;
      if (!await dir.exists()) {
        return (count: 0, totalBytes: 0);
      }
      int count = 0;
      int totalBytes = 0;
      await for (final FileSystemEntity entity in dir.list(followLinks: false)) {
        if (entity is! File || !entity.path.endsWith('.png')) {
          continue;
        }
        final FileStat stat = await entity.stat();
        if (stat.type == FileSystemEntityType.file) {
          count += 1;
          totalBytes += stat.size;
        }
      }
      return (count: count, totalBytes: totalBytes);
    } on Object {
      return (count: 0, totalBytes: 0);
    }
  }
}
