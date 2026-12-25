import 'dart:async';
import 'dart:convert';
import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/cupertino.dart';
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../media/attachment_transfer.dart';
import '../media/http_blob_transport.dart';
import '../proto/gen/rpc.gen.dart';
import '../proto/gen/wire.gen.dart';
import '../proto/primary_connector.dart';
import 'bf_top_toast.dart';
import '../state/app_providers.dart';
import '../state/files_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'markdown_message_view.dart';

/// Opens an in-app preview page for any file in `资料空间` with smooth slide transition.
Future<void> showLibraryFilePreview(
  BuildContext context, {
  required LibraryAttachment item,
  String? ownerBotName,
}) {
  return Navigator.of(context).push<void>(
    CupertinoPageRoute<void>(
      builder: (_) => LibraryFilePreviewPage(
        item: item,
        ownerBotName: ownerBotName,
      ),
    ),
  );
}

/// Real in-app file previewer for `资料空间`:
/// - Images: fetches full image via `tool.file.preview_token(5696)` + `GET /file/<tok>`
///   and renders zoomable [InteractiveViewer].
/// - Markdown (`.md`): fetches via `GET /file/<tok>` and renders via [MarkdownMessageView].
/// - Code / JSON / Text / Logs: renders scrollable monospace viewer with copy action.
/// - Binary / PDF / Offline: displays clean file metadata & graceful fallback card.
class LibraryFilePreviewPage extends ConsumerStatefulWidget {
  const LibraryFilePreviewPage({
    super.key,
    required this.item,
    this.ownerBotName,
  });

  final LibraryAttachment item;
  final String? ownerBotName;

  @override
  ConsumerState<LibraryFilePreviewPage> createState() =>
      _LibraryFilePreviewPageState();
}

class _LibraryFilePreviewPageState
    extends ConsumerState<LibraryFilePreviewPage> {
  static const int _maxTextPreviewBytes = 512 * 1024; // 512 KiB safety cap

  bool _loading = true;
  Uint8List? _bytes;
  String? _decodedText;
  String? _previewToken;
  String? _errorMsg;

  @override
  void initState() {
    super.initState();
    unawaited(_loadPreview());
  }

  Future<String?> _requestPreviewToken() async {
    final LibraryAttachment item = widget.item;
    final int? numericId = int.tryParse(item.id);
    final PortableRpcClient rpc = ref.read(primaryConnectorProvider);
    final Map<String, Object?> params = <String, Object?>{
      if (numericId != null && numericId > 0) 'attach_id': numericId,
      if (item.projId > 0) 'proj_id': item.projId,
      if (item.effectivePath.isNotEmpty) 'file_path': item.effectivePath,
      if (item.mimeType.isNotEmpty) 'mime_type': item.mimeType,
      'ttl_ms': 120000,
      'max_uses': 3,
    };
    final Map<String, Object?> resp = await rpc.call(
      'tool.file.preview_token',
      params,
      linkId: BfRpcIds.toolFilePreviewToken,
    );
    if (resp['ok'] == false) {
      return null;
    }
    final String rawTok = (resp['token'] ?? '').toString().trim();
    if (rawTok.isNotEmpty) {
      return rawTok;
    }
    final String rawUrl = (resp['url'] ?? '').toString().trim();
    if (rawUrl.isNotEmpty) {
      final String stripped = rawUrl.replaceFirst(RegExp(r'^.*/file/'), '');
      final int qIdx = stripped.indexOf('?');
      final String clean = qIdx >= 0 ? stripped.substring(0, qIdx) : stripped;
      if (clean.isNotEmpty) {
        return clean;
      }
    }
    return null;
  }

  Future<Uint8List?> _downloadBytes(String token) async {
    final BlobChannelTransport blob = ref.read(blobChannelTransportProvider);
    if (blob is HttpBlobChannelTransport) {
      if (ref.read(primaryConnectionConfigProvider) == null) {
        return null;
      }
      return blob.fetchPreviewBytes(token: token, thumb: false);
    }
    final BytesBuilder builder = BytesBuilder(copy: false);
    await for (final Uint8List chunk in blob.requestAttachmentChunks(
      reqSubtype: BlobSubtypes.attachReq,
      chunkSubtype: BlobSubtypes.attachChunk,
      attachmentId: token,
    )) {
      builder.add(chunk);
    }
    final Uint8List out = builder.takeBytes();
    return out.isEmpty ? null : out;
  }

  Future<void> _loadPreview() async {
    setState(() {
      _loading = true;
      _errorMsg = null;
    });
    final LibraryAttachment item = widget.item;
    if (!item.isImage && !item.isTextPreviewable) {
      try {
        final String? tok = await _requestPreviewToken();
        if (mounted) {
          setState(() {
            _previewToken = tok;
            _loading = false;
          });
        }
      } on Object {
        if (mounted) {
          setState(() => _loading = false);
        }
      }
      return;
    }

    try {
      final String? tok = await _requestPreviewToken();
      if (!mounted) {
        return;
      }
      if (tok == null || tok.isEmpty) {
        setState(() {
          _loading = false;
          _errorMsg = '主电脑暂未签发预览令牌，请确认已连接主电脑或点击重试';
        });
        return;
      }
      _previewToken = tok;
      final Uint8List? bytes = await _downloadBytes(tok);
      if (!mounted) {
        return;
      }
      if (bytes == null || bytes.isEmpty) {
        setState(() {
          _loading = false;
          _errorMsg = '未能拉取文件内容，请确认主电脑在线后重试';
        });
        return;
      }
      String? decoded;
      if (!item.isImage && item.isTextPreviewable) {
        final Uint8List slice = bytes.length > _maxTextPreviewBytes
            ? Uint8List.sublistView(bytes, 0, _maxTextPreviewBytes)
            : bytes;
        decoded = utf8.decode(slice, allowMalformed: true);
        if (bytes.length > _maxTextPreviewBytes) {
          decoded = '$decoded\n\n…（文件超过 512 KB，已截断展示前部内容）';
        }
      }
      setState(() {
        _bytes = bytes;
        _decodedText = decoded;
        _loading = false;
      });
    } on Object {
      if (mounted) {
        setState(() {
          _loading = false;
          _errorMsg = '预览加载失败，请检查网络连接后重试';
        });
      }
    }
  }

  void _copyText(String text, String toast) {
    Clipboard.setData(ClipboardData(text: text));
    showBfTopToast(context, toast, kind: BfToastKind.success);
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final LibraryAttachment item = widget.item;

    return Scaffold(
      key: const Key('library_preview_page'),
      backgroundColor: BfPalette.bg(isDark),
      appBar: AppBar(
        backgroundColor: BfPalette.card(isDark),
        surfaceTintColor: Colors.transparent,
        title: Column(
          crossAxisAlignment: CrossAxisAlignment.start,
          children: <Widget>[
            Text(
              item.fileName,
              maxLines: 1,
              overflow: TextOverflow.ellipsis,
              style: TextStyle(
                fontSize: 15,
                fontWeight: FontWeight.w700,
                color: primaryFg,
              ),
            ),
            Text(
              '${item.formattedSize} · ${item.mimeType}',
              maxLines: 1,
              overflow: TextOverflow.ellipsis,
              style: TextStyle(fontSize: 11, color: secondaryFg),
            ),
          ],
        ),
        actions: <Widget>[
          if (_decodedText != null && _decodedText!.isNotEmpty)
            IconButton(
              key: const Key('library_preview_copy_btn'),
              tooltip: '复制全文',
              icon: BfLinearIcon(BfIconKind.copy, size: 17, color: primaryFg),
              onPressed: () => _copyText(_decodedText!, '已复制文件内容'),
            ),
          IconButton(
            key: const Key('library_preview_reload_btn'),
            tooltip: '重新加载',
            icon: BfLinearIcon(BfIconKind.refresh, size: 17, color: primaryFg),
            onPressed: _loading ? null : _loadPreview,
          ),
        ],
      ),
      body: SafeArea(
        child: _buildBody(isDark, primaryFg, secondaryFg),
      ),
    );
  }

  Widget _buildBody(bool isDark, Color primaryFg, Color secondaryFg) {
    final LibraryAttachment item = widget.item;
    if (_loading) {
      return Center(
        child: Column(
          mainAxisSize: MainAxisSize.min,
          children: <Widget>[
            const SizedBox(
              width: 26,
              height: 26,
              child: CircularProgressIndicator(strokeWidth: 2.4),
            ),
            const SizedBox(height: 12),
            Text(
              '正在加载预览…',
              style: TextStyle(fontSize: 13, color: secondaryFg),
            ),
          ],
        ),
      );
    }

    if (item.isImage && _bytes != null && _bytes!.isNotEmpty) {
      return Container(
        key: const Key('library_preview_image_viewer'),
        color: isDark ? Colors.black : BfPalette.bg(false),
        alignment: Alignment.center,
        child: InteractiveViewer(
          minScale: 0.5,
          maxScale: 5.0,
          child: Image.memory(
            _bytes!,
            fit: BoxFit.contain,
            gaplessPlayback: true,
            errorBuilder: (_, __, ___) => _buildFallbackCard(
              isDark,
              primaryFg,
              secondaryFg,
              notice: '图片解码失败，无法直接渲染该格式',
            ),
          ),
        ),
      );
    }

    if (item.isMarkdown && _decodedText != null) {
      return SingleChildScrollView(
        key: const Key('library_preview_markdown'),
        padding: const EdgeInsets.all(16),
        child: BfSurfaceCard(
          darkMode: isDark,
          borderRadius: 16,
          padding: const EdgeInsets.all(16),
          child: MarkdownMessageView(data: _decodedText!),
        ),
      );
    }

    if (item.isTextPreviewable && _decodedText != null) {
      return SingleChildScrollView(
        key: const Key('library_preview_text'),
        padding: const EdgeInsets.all(14),
        child: BfSurfaceCard(
          darkMode: isDark,
          borderRadius: 16,
          padding: const EdgeInsets.all(14),
          child: SingleChildScrollView(
            scrollDirection: Axis.horizontal,
            child: SelectableText(
              _decodedText!,
              style: TextStyle(
                fontFamily: 'monospace',
                fontSize: 12.5,
                height: 1.5,
                color: primaryFg,
              ),
            ),
          ),
        ),
      );
    }

    return _buildFallbackCard(
      isDark,
      primaryFg,
      secondaryFg,
      notice: _errorMsg ??
          (item.isImage || item.isTextPreviewable
              ? '当前暂无法获取在线预览'
              : '该二进制/文档格式暂不支持手机端直接渲染，可在主电脑打开或复制路径'),
    );
  }

  Widget _buildFallbackCard(
    bool isDark,
    Color primaryFg,
    Color secondaryFg, {
    required String notice,
  }) {
    final LibraryAttachment item = widget.item;
    final bool isBinary = !item.isImage && !item.isTextPreviewable;
    return ListView(
      padding: const EdgeInsets.all(16),
      children: <Widget>[
        BfSurfaceCard(
          key: Key(
            isBinary
                ? 'library_preview_binary_card'
                : 'library_preview_fallback_card',
          ),
          darkMode: isDark,
          borderRadius: 18,
          padding: const EdgeInsets.all(18),
          child: Column(
            crossAxisAlignment: CrossAxisAlignment.stretch,
            children: <Widget>[
              Center(
                child: Container(
                  width: 56,
                  height: 56,
                  decoration: BoxDecoration(
                    color: BfPalette.cardSubtle(isDark),
                    borderRadius: BorderRadius.circular(16),
                  ),
                  alignment: Alignment.center,
                  child: Icon(
                    item.isImage
                        ? Icons.image_outlined
                        : Icons.insert_drive_file_outlined,
                    size: 28,
                    color: item.isImage ? BfPalette.sky : BfPalette.brandOrange,
                  ),
                ),
              ),
              const SizedBox(height: 12),
              Text(
                item.fileName,
                textAlign: TextAlign.center,
                style: TextStyle(
                  fontSize: 15.5,
                  fontWeight: FontWeight.w700,
                  color: primaryFg,
                ),
              ),
              const SizedBox(height: 6),
              Text(
                notice,
                textAlign: TextAlign.center,
                style: TextStyle(fontSize: 12.5, color: secondaryFg),
              ),
              const SizedBox(height: 16),
              Divider(color: BfPalette.border(isDark), height: 1),
              const SizedBox(height: 12),
              _MetaLine('类型', item.mimeType, primaryFg, secondaryFg),
              _MetaLine('大小', item.formattedSize, primaryFg, secondaryFg),
              if (widget.ownerBotName != null &&
                  widget.ownerBotName!.isNotEmpty)
                _MetaLine(
                  '所属 Bot',
                  widget.ownerBotName!,
                  primaryFg,
                  secondaryFg,
                ),
              if (item.filePath.isNotEmpty)
                _MetaLine('路径', item.filePath, primaryFg, secondaryFg),
              if (item.sha256Hex.isNotEmpty)
                _MetaLine(
                  'SHA-256',
                  item.sha256Hex.length > 16
                      ? '${item.sha256Hex.substring(0, 16)}…'
                      : item.sha256Hex,
                  primaryFg,
                  secondaryFg,
                ),
              if (_previewToken != null && _previewToken!.isNotEmpty)
                _MetaLine(
                  '主电脑状态',
                  '文件已就绪（安全预览令牌有效）',
                  BfPalette.emeraldBright,
                  secondaryFg,
                ),
              const SizedBox(height: 14),
              Row(
                children: <Widget>[
                  Expanded(
                    child: OutlinedButton(
                      onPressed: () => _copyText(
                        item.effectivePath,
                        '已复制文件路径',
                      ),
                      child: const Text('复制路径'),
                    ),
                  ),
                  const SizedBox(width: 8),
                  Expanded(
                    child: FilledButton(
                      onPressed: _loadPreview,
                      child: const Text('重新加载'),
                    ),
                  ),
                ],
              ),
            ],
          ),
        ),
      ],
    );
  }
}

class _MetaLine extends StatelessWidget {
  const _MetaLine(this.label, this.value, this.primaryFg, this.secondaryFg);

  final String label;
  final String value;
  final Color primaryFg;
  final Color secondaryFg;

  @override
  Widget build(BuildContext context) {
    return Padding(
      padding: const EdgeInsets.symmetric(vertical: 4),
      child: Row(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: <Widget>[
          SizedBox(
            width: 72,
            child: Text(
              label,
              style: TextStyle(fontSize: 12, color: secondaryFg),
            ),
          ),
          Expanded(
            child: Text(
              value,
              style: TextStyle(
                fontSize: 12,
                fontWeight: FontWeight.w600,
                color: primaryFg,
              ),
            ),
          ),
        ],
      ),
    );
  }
}
