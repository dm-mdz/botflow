import 'dart:async';
import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../plat/file_share_channel.dart';
import '../media/attachment_transfer.dart';
import '../media/http_blob_transport.dart';
import '../proto/gen/rpc.gen.dart';
import '../proto/primary_connector.dart';
import '../state/app_providers.dart';
import '../state/chat_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'bf_top_toast.dart';

/// All-media attachment card inside chat bubbles:
/// - Images: auto-loads 640px thumbnail via `tool.file.preview_token(5683)` + `GET /file/<token>?thumb=1`
///   and opens fullscreen [InteractiveViewer] loading original `GET /file/<token>` on tap.
/// - Videos: strictly renders a lightweight card with film icon (zero video thumbnail or transcoding).
/// - Documents / Audio / Code / Archive: semantic icon cards with zero icon mismatch.
class ChatAttachmentCard extends ConsumerStatefulWidget {
  const ChatAttachmentCard({super.key, required this.att});

  final ChatAttachmentRef att;

  static IconData iconForKind(String kind) => switch (kind) {
        'image' => Icons.image_outlined,
        'pdf' => Icons.picture_as_pdf_outlined,
        'excel' => Icons.table_chart_outlined,
        'ppt' => Icons.slideshow_outlined,
        'word' => Icons.description_outlined,
        'video' => Icons.movie_outlined,
        'audio' => Icons.music_note_outlined,
        'code' => Icons.code_outlined,
        'archive' => Icons.folder_zip_outlined,
        _ => Icons.insert_drive_file_outlined,
      };

  static Color accentForKind(String kind) => switch (kind) {
        'image' => const Color(0xFF2563EB),
        'pdf' => const Color(0xFFDC2626),
        'excel' => const Color(0xFF16A34A),
        'ppt' => const Color(0xFFEA580C),
        'word' => const Color(0xFF1D4ED8),
        'video' => const Color(0xFF7C3AED),
        'audio' => const Color(0xFF0D9488),
        'code' => const Color(0xFF0284C7),
        'archive' => const Color(0xFFB45309),
        _ => const Color(0xFF475569),
      };

  static String badgeForAttachment(ChatAttachmentRef att) {
    if (att.extension.isNotEmpty) {
      return att.extension.toUpperCase();
    }
    return switch (att.mediaKind) {
      'image' => 'IMG',
      'pdf' => 'PDF',
      'excel' => 'XLS',
      'ppt' => 'PPT',
      'word' => 'DOC',
      'video' => 'VIDEO',
      'audio' => 'AUDIO',
      'code' => 'CODE',
      'archive' => 'ZIP',
      _ => 'FILE',
    };
  }

  @override
  ConsumerState<ChatAttachmentCard> createState() => _ChatAttachmentCardState();
}

class _ChatAttachmentCardState extends ConsumerState<ChatAttachmentCard> {
  Uint8List? _remoteThumbBytes;
  String? _previewToken;
  bool _loadingThumb = false;
  bool _saving = false;
  int _reqGen = 0;

  @override
  void initState() {
    super.initState();
    _maybeLoadRemoteImageThumb();
  }

  @override
  void didUpdateWidget(covariant ChatAttachmentCard oldWidget) {
    super.didUpdateWidget(oldWidget);
    if (oldWidget.att.attachmentId != widget.att.attachmentId ||
        oldWidget.att.path != widget.att.path ||
        oldWidget.att.sha256 != widget.att.sha256) {
      _reqGen += 1;
      _remoteThumbBytes = null;
      _previewToken = null;
      _loadingThumb = false;
      _maybeLoadRemoteImageThumb();
    }
  }

  @override
  void dispose() {
    _reqGen += 1;
    super.dispose();
  }

  Future<String?> _issuePreviewToken() async {
    final PortableRpcClient rpc = ref.read(primaryConnectorProvider);
    final ChatAttachmentRef att = widget.att;
    final int? numericAttachId = int.tryParse(att.attachmentId);
    final int activeProjId = ref.read(workspaceProvider).selectedProjectId;
    final Map<String, Object?> params = <String, Object?>{
      if (numericAttachId != null && numericAttachId > 0)
        'attach_id': numericAttachId,
      if (att.sha256.isNotEmpty) 'sha256': att.sha256,
      if (att.path.isNotEmpty) 'file_path': att.path,
      if (att.originDeviceId.isNotEmpty) 'device_id': att.originDeviceId,
      if (activeProjId > 0) 'proj_id': activeProjId,
      'max_uses': 6,
    };
    if (params.length <= 1) {
      return null;
    }
    try {
      final Map<String, Object?> resp = await rpc.call(
        'tool.file.preview_token',
        params,
        linkId: BfRpcIds.toolFilePreviewToken,
      );
      if (resp['ok'] == false) {
        return null;
      }
      final String tok = (resp['token'] ?? '').toString().trim();
      return tok.isNotEmpty ? tok : null;
    } on Object {
      return null;
    }
  }

  void _maybeLoadRemoteImageThumb() {
    // Strictly ONLY fetch thumbnails for images — NEVER for video or other file types.
    final ChatAttachmentRef att = widget.att;
    if (!att.isImage || att.mediaKind == 'video') {
      return;
    }
    if (att.previewBytes != null && att.previewBytes!.isNotEmpty) {
      return;
    }
    if (att.path.isEmpty && att.attachmentId.isEmpty && att.sha256.isEmpty) {
      return;
    }
    final BlobChannelTransport blob = ref.read(blobChannelTransportProvider);
    if (blob is! HttpBlobChannelTransport) {
      return;
    }
    if (ref.read(primaryConnectionConfigProvider) == null) {
      return;
    }
    _loadingThumb = true;
    final int gen = ++_reqGen;
    unawaited(_fetchRemoteThumb(blob, gen));
  }

  Future<void> _fetchRemoteThumb(HttpBlobChannelTransport blob, int gen) async {
    try {
      final String? tok = await _issuePreviewToken();
      if (tok == null || !mounted || gen != _reqGen) {
        if (mounted && gen == _reqGen) {
          setState(() => _loadingThumb = false);
        }
        return;
      }
      _previewToken = tok;
      final Uint8List? bytes = await blob.fetchPreviewBytes(
        token: tok,
        thumb: true,
      );
      if (!mounted || gen != _reqGen) {
        return;
      }
      setState(() {
        _remoteThumbBytes = bytes;
        _loadingThumb = false;
      });
    } on Object {
      if (mounted && gen == _reqGen) {
        setState(() => _loadingThumb = false);
      }
    }
  }

  Future<Uint8List?> _resolveOriginalBytes({bool forDownload = false}) async {
    final ChatAttachmentRef att = widget.att;
    if (att.previewBytes != null && att.previewBytes!.isNotEmpty) {
      return att.previewBytes;
    }
    final BlobChannelTransport blob = ref.read(blobChannelTransportProvider);
    if (blob is! HttpBlobChannelTransport) {
      return _remoteThumbBytes;
    }
    String? tok = _previewToken ?? await _issuePreviewToken();
    if (tok == null) {
      return null;
    }
    _previewToken = tok;
    Uint8List? bytes = await blob.fetchPreviewBytes(
      token: tok,
      thumb: false,
      download: forDownload,
      fileName: forDownload ? att.fileName : null,
    );
    if (bytes == null || bytes.isEmpty) {
      tok = await _issuePreviewToken();
      if (tok != null) {
        _previewToken = tok;
        bytes = await blob.fetchPreviewBytes(
          token: tok,
          thumb: false,
          download: forDownload,
          fileName: forDownload ? att.fileName : null,
        );
      }
    }
    return bytes;
  }

  Future<void> _handleSaveOrShare(BuildContext ctx) async {
    if (_saving) return;
    final int gen = _reqGen;
    setState(() => _saving = true);
    try {
      final Uint8List? bytes = await _resolveOriginalBytes(forDownload: true);
      if (!mounted || gen != _reqGen) return;
      if (bytes == null || bytes.isEmpty) {
        showBfTopToast(ctx, '原文件获取失败，请稍后重试', kind: BfToastKind.error);
        return;
      }
      final FileShareResult res =
          await ref.read(fileShareChannelProvider).shareFile(
                fileName: widget.att.fileName,
                mimeType: widget.att.mimeType,
                bytes: bytes,
              );
      if (!mounted || gen != _reqGen) return;
      if (!res.ok) {
        showBfTopToast(ctx, '保存 / 分享失败：${res.error}', kind: BfToastKind.error);
      }
    } finally {
      if (mounted && gen == _reqGen) {
        setState(() => _saving = false);
      }
    }
  }

  Future<void> _openFullscreenImageViewer(BuildContext context) async {
    final ChatAttachmentRef att = widget.att;
    final Uint8List? localBytes = att.previewBytes;

    await showDialog<void>(
      context: context,
      barrierColor: Colors.black.withValues(alpha: 0.90),
      builder: (BuildContext dialogContext) {
        return _FullscreenImageViewerDialog(
          fileName: att.fileName,
          initialBytes: (localBytes != null && localBytes.isNotEmpty)
              ? localBytes
              : _remoteThumbBytes,
          loadOriginalBytes: (localBytes != null && localBytes.isNotEmpty)
              ? null
              : () => _resolveOriginalBytes(forDownload: false),
          onSaveOrShare: () => _handleSaveOrShare(dialogContext),
        );
      },
    );
  }

  Widget _buildSaveActionBtn(BuildContext context, ColorScheme scheme) {
    return InkWell(
      key: const Key('attachment_save_btn'),
      borderRadius: BorderRadius.circular(6),
      onTap: _saving ? null : () => unawaited(_handleSaveOrShare(context)),
      child: Padding(
        padding: const EdgeInsets.symmetric(horizontal: 5, vertical: 3),
        child: Row(
          mainAxisSize: MainAxisSize.min,
          children: <Widget>[
            if (_saving)
              const SizedBox(
                width: 11,
                height: 11,
                child: CircularProgressIndicator(strokeWidth: 1.6),
              )
            else
              const BfLinearIcon(
                BfIconKind.share,
                size: 12,
                color: BfPalette.sky,
              ),
            const SizedBox(width: 3),
            Text(
              '保存 / 分享',
              style: TextStyle(
                fontSize: 10.5,
                fontWeight: FontWeight.w600,
                color: _saving ? scheme.onSurfaceVariant : BfPalette.sky,
              ),
            ),
          ],
        ),
      ),
    );
  }

  @override
  Widget build(BuildContext context) {
    final ChatAttachmentRef att = widget.att;
    final ColorScheme scheme = Theme.of(context).colorScheme;
    final String kind = att.mediaKind;
    final Color accent = ChatAttachmentCard.accentForKind(kind);

    if (att.isImage && kind != 'video') {
      final Uint8List? displayBytes =
          (att.previewBytes != null && att.previewBytes!.isNotEmpty)
              ? att.previewBytes
              : _remoteThumbBytes;
      return GestureDetector(
        onTap: () => _openFullscreenImageViewer(context),
        child: Container(
          key: Key('att_image_card_${att.attachmentId}'),
          width: 164,
          clipBehavior: Clip.antiAlias,
          decoration: BoxDecoration(
            color: scheme.surface,
            borderRadius: BorderRadius.circular(10),
            border: Border.all(color: Theme.of(context).dividerColor),
          ),
          child: Column(
            crossAxisAlignment: CrossAxisAlignment.stretch,
            mainAxisSize: MainAxisSize.min,
            children: <Widget>[
              SizedBox(
                height: 92,
                child: displayBytes != null && displayBytes.isNotEmpty
                    ? Image.memory(
                        displayBytes,
                        fit: BoxFit.cover,
                        cacheWidth: 640,
                        gaplessPlayback: true,
                        errorBuilder: (_, __, ___) => _imagePlaceholder(accent),
                      )
                    : _imagePlaceholder(accent, loading: _loadingThumb),
              ),
              Padding(
                padding: const EdgeInsets.symmetric(horizontal: 8, vertical: 6),
                child: Column(
                  crossAxisAlignment: CrossAxisAlignment.start,
                  children: <Widget>[
                    Text(
                      att.fileName,
                      maxLines: 1,
                      overflow: TextOverflow.ellipsis,
                      style: Theme.of(context)
                          .textTheme
                          .labelSmall
                          ?.copyWith(fontWeight: FontWeight.w600),
                    ),
                    Row(
                      children: <Widget>[
                        Expanded(
                          child: Text(
                            '${ChatAttachmentCard.badgeForAttachment(att)} · ${att.formattedSize}',
                            maxLines: 1,
                            overflow: TextOverflow.ellipsis,
                            style: Theme.of(context).textTheme.labelSmall?.copyWith(
                                  fontSize: 10,
                                  color: scheme.onSurfaceVariant,
                                ),
                          ),
                        ),
                        _buildSaveActionBtn(context, scheme),
                      ],
                    ),
                  ],
                ),
              ),
            ],
          ),
        ),
      );
    }

    // Video & all non-image files strictly render lightweight cards (no video thumbnails).
    return Container(
      key: Key('att_file_card_${att.attachmentId}'),
      constraints: const BoxConstraints(minWidth: 160, maxWidth: 260),
      padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 8),
      decoration: BoxDecoration(
        color: scheme.surface,
        borderRadius: BorderRadius.circular(10),
        border: Border.all(color: Theme.of(context).dividerColor),
      ),
      child: Row(
        mainAxisSize: MainAxisSize.min,
        children: <Widget>[
          Container(
            width: 32,
            height: 32,
            decoration: BoxDecoration(
              color: accent.withValues(alpha: 0.12),
              borderRadius: BorderRadius.circular(8),
            ),
            alignment: Alignment.center,
            child: Icon(
              ChatAttachmentCard.iconForKind(kind),
              size: 18,
              color: accent,
            ),
          ),
          const SizedBox(width: 8),
          Flexible(
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              mainAxisSize: MainAxisSize.min,
              children: <Widget>[
                Text(
                  att.fileName,
                  maxLines: 1,
                  overflow: TextOverflow.ellipsis,
                  style: Theme.of(context)
                      .textTheme
                      .labelMedium
                      ?.copyWith(fontWeight: FontWeight.w600),
                ),
                const SizedBox(height: 2),
                Text(
                  '${ChatAttachmentCard.badgeForAttachment(att)} · ${att.formattedSize}',
                  maxLines: 1,
                  overflow: TextOverflow.ellipsis,
                  style: Theme.of(context).textTheme.labelSmall?.copyWith(
                        fontSize: 10.5,
                        color: scheme.onSurfaceVariant,
                      ),
                ),
              ],
            ),
          ),
          const SizedBox(width: 6),
          _buildSaveActionBtn(context, scheme),
        ],
      ),
    );
  }

  Widget _imagePlaceholder(Color accent, {bool loading = false}) {
    return Container(
      color: accent.withValues(alpha: 0.08),
      alignment: Alignment.center,
      child: loading
          ? const SizedBox(
              width: 18,
              height: 18,
              child: CircularProgressIndicator(strokeWidth: 2),
            )
          : Icon(Icons.image_outlined, size: 28, color: accent),
    );
  }
}

class _FullscreenImageViewerDialog extends StatefulWidget {
  const _FullscreenImageViewerDialog({
    required this.fileName,
    required this.initialBytes,
    required this.loadOriginalBytes,
    this.onSaveOrShare,
  });

  final String fileName;
  final Uint8List? initialBytes;
  final Future<Uint8List?> Function()? loadOriginalBytes;
  final Future<void> Function()? onSaveOrShare;

  @override
  State<_FullscreenImageViewerDialog> createState() =>
      _FullscreenImageViewerDialogState();
}

class _FullscreenImageViewerDialogState
    extends State<_FullscreenImageViewerDialog> {
  Uint8List? _bytes;
  bool _loadingOriginal = false;

  @override
  void initState() {
    super.initState();
    _bytes = widget.initialBytes;
    if (widget.loadOriginalBytes != null) {
      _loadingOriginal = true;
      unawaited(_load());
    }
  }

  Future<void> _load() async {
    try {
      final Uint8List? full = await widget.loadOriginalBytes!();
      if (mounted) {
        setState(() {
          if (full != null && full.isNotEmpty) {
            _bytes = full;
          }
          _loadingOriginal = false;
        });
      }
    } on Object {
      if (mounted) {
        setState(() => _loadingOriginal = false);
      }
    }
  }

  @override
  Widget build(BuildContext context) {
    return Dialog.fullscreen(
      backgroundColor: Colors.black,
      child: SafeArea(
        child: Stack(
          key: const Key('fullscreen_image_viewer'),
          children: <Widget>[
            Center(
              child: _bytes != null && _bytes!.isNotEmpty
                  ? InteractiveViewer(
                      minScale: 0.5,
                      maxScale: 5.0,
                      child: Image.memory(
                        _bytes!,
                        fit: BoxFit.contain,
                        gaplessPlayback: true,
                      ),
                    )
                  : (_loadingOriginal
                      ? const CircularProgressIndicator(color: Colors.white)
                      : const Text(
                          '无法加载原图',
                          style: TextStyle(color: Colors.white70),
                        )),
            ),
            Positioned(
              top: 8,
              left: 12,
              right: 12,
              child: Row(
                children: <Widget>[
                  Expanded(
                    child: Text(
                      widget.fileName,
                      maxLines: 1,
                      overflow: TextOverflow.ellipsis,
                      style: const TextStyle(
                        color: Colors.white,
                        fontWeight: FontWeight.w600,
                      ),
                    ),
                  ),
                  if (_loadingOriginal)
                    const Padding(
                      padding: EdgeInsets.only(right: 10),
                      child: SizedBox(
                        width: 14,
                        height: 14,
                        child: CircularProgressIndicator(
                          strokeWidth: 2,
                          color: Colors.white70,
                        ),
                      ),
                    ),
                  if (widget.onSaveOrShare != null)
                    IconButton(
                      key: const Key('fullscreen_image_save_btn'),
                      tooltip: '保存 / 分享',
                      onPressed: () => unawaited(widget.onSaveOrShare!()),
                      icon: const BfLinearIcon(
                        BfIconKind.share,
                        size: 18,
                        color: Colors.white,
                      ),
                    ),
                  IconButton(
                    key: const Key('fullscreen_image_close_btn'),
                    onPressed: () => Navigator.of(context).pop(),
                    icon: const Icon(Icons.close, color: Colors.white),
                  ),
                ],
              ),
            ),
          ],
        ),
      ),
    );
  }
}

/// Context compaction divider.
class ChatCompactionBanner extends StatelessWidget {
  const ChatCompactionBanner({super.key, required this.marker});

  final CompactionMarker marker;

  @override
  Widget build(BuildContext context) {
    return Container(
      margin: const EdgeInsets.symmetric(vertical: 8),
      padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 6),
      decoration: BoxDecoration(
        color: Theme.of(context).colorScheme.surfaceContainerLow,
        borderRadius: BorderRadius.circular(8),
        border: Border.all(color: Theme.of(context).dividerColor),
      ),
      child: Row(
        children: <Widget>[
          const Icon(Icons.compress_outlined, size: 16),
          const SizedBox(width: 6),
          Expanded(
            child: Text(
              '${marker.summary}（节省 ${marker.savedTokens} tokens）',
              style: Theme.of(context).textTheme.bodySmall,
            ),
          ),
        ],
      ),
    );
  }
}

class ChatSteeredBadge extends StatelessWidget {
  const ChatSteeredBadge({super.key, required this.msgKeyId});

  final String msgKeyId;

  @override
  Widget build(BuildContext context) {
    return Padding(
      padding: const EdgeInsets.only(top: 4),
      child: Container(
        key: Key('msg_steered_badge_$msgKeyId'),
        padding: const EdgeInsets.symmetric(horizontal: 6, vertical: 2),
        decoration: BoxDecoration(
          color: BfPalette.brandOrange.withValues(alpha: 0.14),
          borderRadius: BorderRadius.circular(6),
        ),
        child: const Text(
          '已插话',
          style: TextStyle(
            fontSize: 10,
            fontWeight: FontWeight.w600,
            color: BfPalette.brandOrange,
          ),
        ),
      ),
    );
  }
}
