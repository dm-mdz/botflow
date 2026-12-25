import 'package:flutter_riverpod/flutter_riverpod.dart';

/// Unified library attachment record shared across Library Tab, Drawer, and Bot Library.
class LibraryAttachment {
  const LibraryAttachment({
    required this.id,
    required this.projId,
    required this.botId,
    required this.fileName,
    required this.mimeType,
    required this.sizeBytes,
    required this.sha256Hex,
    required this.createdAtLabel,
    this.filePath = '',
    this.imageWidthPx,
  });

  final String id;
  final int projId;
  final int? botId;
  final String fileName;
  final String mimeType;
  final int sizeBytes;
  final String sha256Hex;
  final String createdAtLabel;
  final String filePath;
  final int? imageWidthPx;

  String get effectivePath => filePath.isNotEmpty ? filePath : fileName;

  String get _ext {
    final String lower = fileName.trim().toLowerCase();
    final int dot = lower.lastIndexOf('.');
    return dot >= 0 ? lower.substring(dot) : '';
  }

  bool get isImage =>
      mimeType.toLowerCase().startsWith('image/') ||
      const <String>{'.png', '.jpg', '.jpeg', '.gif', '.webp', '.bmp'}
          .contains(_ext);

  bool get isMarkdown =>
      mimeType.toLowerCase().contains('markdown') ||
      _ext == '.md' ||
      _ext == '.markdown';

  bool get isTextPreviewable {
    if (isMarkdown) {
      return true;
    }
    final String m = mimeType.toLowerCase();
    if (m.startsWith('text/') ||
        m.contains('json') ||
        m.contains('xml') ||
        m.contains('yaml') ||
        m.contains('javascript') ||
        m.contains('typescript')) {
      return true;
    }
    return const <String>{
      '.txt',
      '.log',
      '.json',
      '.yaml',
      '.yml',
      '.toml',
      '.ini',
      '.cfg',
      '.conf',
      '.csv',
      '.tsv',
      '.xml',
      '.html',
      '.htm',
      '.css',
      '.js',
      '.mjs',
      '.cjs',
      '.ts',
      '.tsx',
      '.jsx',
      '.svelte',
      '.dart',
      '.c',
      '.h',
      '.cc',
      '.cpp',
      '.hpp',
      '.py',
      '.sh',
      '.bash',
      '.zsh',
      '.ps1',
      '.sql',
      '.go',
      '.rs',
      '.java',
      '.kt',
      '.swift',
      '.rb',
      '.php',
      '.cmake',
      '.env',
    }.contains(_ext);
  }

  String get formattedSize {
    if (sizeBytes < 1024) {
      return '$sizeBytes B';
    }
    if (sizeBytes < 1024 * 1024) {
      return '${(sizeBytes / 1024).toStringAsFixed(1)} KB';
    }
    return '${(sizeBytes / (1024 * 1024)).toStringAsFixed(1)} MB';
  }
}

class FilesState {
  const FilesState({
    required this.items,
    this.retentionDays = 30,
    this.categoryFilter = 'all',
  });

  const FilesState.empty()
      : items = const <LibraryAttachment>[],
        retentionDays = 30,
        categoryFilter = 'all';

  final List<LibraryAttachment> items;
  final int retentionDays;
  final String categoryFilter;

  List<LibraryAttachment> filtered({int? projId, int? botId}) {
    return items.where((LibraryAttachment item) {
      if (projId != null && item.projId != projId) {
        return false;
      }
      if (botId != null && item.botId != botId) {
        return false;
      }
      if (categoryFilter == 'image') {
        return item.isImage;
      }
      if (categoryFilter == 'doc') {
        return !item.isImage;
      }
      return true;
    }).toList();
  }

  FilesState copyWith({
    List<LibraryAttachment>? items,
    int? retentionDays,
    String? categoryFilter,
  }) {
    return FilesState(
      items: items ?? this.items,
      retentionDays: retentionDays ?? this.retentionDays,
      categoryFilter: categoryFilter ?? this.categoryFilter,
    );
  }
}

class FilesNotifier extends StateNotifier<FilesState> {
  FilesNotifier(super.initial);

  void replaceItems(List<LibraryAttachment> items) {
    state = state.copyWith(items: items);
  }

  void setCategoryFilter(String filter) {
    state = state.copyWith(categoryFilter: filter);
  }

  void setRetentionDays(int days) {
    final int clamped = days.clamp(0, 3650);
    state = state.copyWith(retentionDays: clamped);
  }

  void addAttachment(LibraryAttachment item) {
    state = state.copyWith(items: <LibraryAttachment>[item, ...state.items]);
  }

  /// Deleting from any entry point immediately updates both Library Tab and Bot Library.
  void removeAttachment(String id) {
    state = state.copyWith(
      items: state.items.where((LibraryAttachment i) => i.id != id).toList(),
    );
  }
}
