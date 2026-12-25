import 'dart:async';
import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../media/attachment_transfer.dart';
import '../media/http_blob_transport.dart';
import '../proto/gen/rpc.gen.dart';
import '../proto/primary_connector.dart';
import '../state/app_providers.dart';
import '../state/files_state.dart';
import '../state/primary_session_hydrator.dart';
import '../state/workspace_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'library_preview_sheet.dart';

/// Unified Resource Space & attachment explorer (1:1 aligned with Mobile v2.1):
/// - Big title + count + Import/Refresh actions when `showHeader == true` (Tab 3)
/// - Rounded search capsule + custom `BfSelectPill` filters (zero M3 `ChoiceChip`)
/// - Real image thumbnails loaded via `tool.file.preview_token(5696)` + `GET /file/<tok>?thumb=1`
/// - Owning Bot badge pill on every file card.
class LibraryExplorerView extends ConsumerStatefulWidget {
  const LibraryExplorerView({
    super.key,
    this.projId,
    this.botId,
    this.bottomPadding = 16,
    this.showHeader = false,
  });

  final int? projId;
  final int? botId;
  final double bottomPadding;
  final bool showHeader;

  @override
  ConsumerState<LibraryExplorerView> createState() =>
      _LibraryExplorerViewState();
}

class _LibraryExplorerViewState extends ConsumerState<LibraryExplorerView> {
  final TextEditingController _searchCtrl = TextEditingController();
  String _query = '';
  int? _selectedBotFilter;
  bool _refreshing = false;
  bool _importing = false;

  @override
  void initState() {
    super.initState();
    WidgetsBinding.instance.addPostFrameCallback((_) {
      if (mounted) {
        unawaited(_refreshFromCore(auto: true));
      }
    });
  }

  @override
  void didUpdateWidget(covariant LibraryExplorerView oldWidget) {
    super.didUpdateWidget(oldWidget);
    if (oldWidget.projId != widget.projId || oldWidget.botId != widget.botId) {
      unawaited(_refreshFromCore(auto: true));
    }
  }

  @override
  void dispose() {
    _searchCtrl.dispose();
    super.dispose();
  }

  Future<void> _refreshFromCore({bool auto = false}) async {
    if (_refreshing) {
      return;
    }
    final bool isConnected = ref.read(primaryConnectionConfigProvider) != null;
    if (auto && !isConnected) {
      return;
    }
    setState(() => _refreshing = true);
    try {
      final int targetProj =
          widget.projId ?? ref.read(workspaceProvider).selectedProjectId;
      final PortableRpcClient rpc = ref.read(primaryConnectorProvider);
      final Map<String, Object?> resp = await rpc.call(
        'tool.file.attach.list',
        <String, Object?>{
          if (targetProj > 0) 'proj_id': targetProj,
        },
        linkId: BfRpcIds.toolFileAttachList,
      );
      if (resp['ok'] != false && mounted) {
        final List<LibraryAttachment> parsed =
            CoreHydrationMapper.parseAttachments(resp);
        if (!auto || parsed.isNotEmpty || isConnected) {
          ref.read(filesProvider.notifier).replaceItems(parsed);
        }
      }
    } on Object {
      // Keep current cached list on transient network error.
    } finally {
      if (mounted) {
        setState(() => _refreshing = false);
      }
    }
  }

  Future<void> _importAttachment() async {
    if (_importing) {
      return;
    }
    setState(() => _importing = true);
    try {
      final AudioUploadCandidate? picked =
          await ref.read(generalAttachmentPickerProvider)();
      if (picked == null || !mounted) {
        return;
      }
      final int targetProj =
          widget.projId ?? ref.read(workspaceProvider).selectedProjectId;
      final BlobChannelTransport blob = ref.read(blobChannelTransportProvider);
      String attachId = 'att_${DateTime.now().millisecondsSinceEpoch}';
      String shaHex = '';
      if (blob is HttpBlobChannelTransport &&
          ref.read(primaryConnectionConfigProvider) != null) {
        final Stream<List<int>> stream = picked.openRead != null
            ? picked.openRead!()
            : Stream<List<int>>.value(picked.bytes);
        final Map<String, Object?> uploaded = await blob.streamUpload(
          fileName: picked.fileName,
          mimeType: picked.mimeType,
          sizeBytes: picked.effectiveSizeBytes,
          chunkStream: stream,
          projId: targetProj,
        );
        if (uploaded['ok'] == true) {
          final String idStr =
              (uploaded['attachment_id'] ?? uploaded['id'] ?? '').toString();
          if (idStr.isNotEmpty) {
            attachId = idStr;
          }
          shaHex = (uploaded['sha256'] ?? '').toString();
        }
      }
      ref.read(filesProvider.notifier).addAttachment(
            LibraryAttachment(
              id: attachId,
              projId: targetProj > 0 ? targetProj : 1,
              botId: widget.botId,
              fileName: picked.fileName,
              mimeType: picked.mimeType,
              sizeBytes: picked.effectiveSizeBytes,
              sha256Hex: shaHex,
              createdAtLabel: '刚刚',
            ),
          );
    } on Object {
      // Ignore user cancellation / picker errors.
    } finally {
      if (mounted) {
        setState(() => _importing = false);
      }
    }
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final FilesState filesState = ref.watch(filesProvider);
    final WorkspaceState ws = ref.watch(workspaceProvider);
    final int? effectiveBotId = widget.botId ?? _selectedBotFilter;
    final List<LibraryAttachment> baseItems =
        filesState.filtered(projId: widget.projId, botId: effectiveBotId);
    final String q = _query.trim().toLowerCase();
    final List<LibraryAttachment> items = q.isEmpty
        ? baseItems
        : baseItems.where((LibraryAttachment item) {
            final String botName = item.botId != null
                ? (ws.botById(item.botId!)?.name.toLowerCase() ?? '')
                : '';
            return item.fileName.toLowerCase().contains(q) ||
                item.mimeType.toLowerCase().contains(q) ||
                botName.contains(q);
          }).toList();

    final List<BotItem> projBots = ws.botsForActiveProject;
    final String projName = ws.activeProject?.name ?? '当前项目';

    return Column(
      key: const Key('library_explorer_root'),
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: <Widget>[
        if (widget.showHeader)
          Padding(
            key: const Key('library_tab_header'),
            padding: const EdgeInsets.fromLTRB(16, 6, 16, 8),
            child: Row(
              children: <Widget>[
                Expanded(
                  child: Column(
                    crossAxisAlignment: CrossAxisAlignment.start,
                    children: <Widget>[
                      Text(
                        '资料空间',
                        style: TextStyle(
                          fontSize: 21,
                          fontWeight: FontWeight.w700,
                          color: primaryFg,
                        ),
                      ),
                      const SizedBox(height: 2),
                      Text(
                        '$projName · 共 ${items.length} 份文件 · 保留 ${filesState.retentionDays} 天',
                        style: TextStyle(fontSize: 12, color: secondaryFg),
                      ),
                    ],
                  ),
                ),
                FilledButton.icon(
                  key: const Key('library_import_btn'),
                  style: FilledButton.styleFrom(
                    backgroundColor: BfPalette.ctaBg(isDark),
                    foregroundColor: BfPalette.ctaFg(isDark),
                    padding: const EdgeInsets.symmetric(
                      horizontal: 12,
                      vertical: 8,
                    ),
                    shape: const StadiumBorder(),
                  ),
                  onPressed: _importing ? null : _importAttachment,
                  icon: BfLinearIcon(
                    BfIconKind.plus,
                    size: 14,
                    color: BfPalette.ctaFg(isDark),
                  ),
                  label: Text(_importing ? '导入中' : '导入'),
                ),
                const SizedBox(width: 8),
                BfGlassCircleButton(
                  key: const Key('library_refresh_btn'),
                  darkMode: isDark,
                  tooltip: '刷新资料列表',
                  onTap: _refreshFromCore,
                  child: BfLinearIcon(
                    BfIconKind.refresh,
                    size: 15.5,
                    color: _refreshing ? BfPalette.sky : primaryFg,
                  ),
                ),
              ],
            ),
          ),
        Padding(
          padding: const EdgeInsets.fromLTRB(14, 4, 14, 8),
          child: Container(
            height: 38,
            padding: const EdgeInsets.symmetric(horizontal: 12),
            decoration: BoxDecoration(
              color: BfPalette.card(isDark),
              borderRadius: BorderRadius.circular(999),
              border: Border.all(color: BfPalette.border(isDark)),
            ),
            child: Row(
              children: <Widget>[
                BfLinearIcon(BfIconKind.search, size: 14, color: secondaryFg),
                const SizedBox(width: 8),
                Expanded(
                  child: TextField(
                    key: const Key('library_search_input'),
                    controller: _searchCtrl,
                    onChanged: (String v) => setState(() => _query = v),
                    style: TextStyle(fontSize: 13, color: primaryFg),
                    decoration: InputDecoration(
                      filled: false,
                      hintText: '搜索文件名或所属 Bot…',
                      hintStyle: TextStyle(fontSize: 13, color: secondaryFg),
                      border: InputBorder.none,
                      enabledBorder: InputBorder.none,
                      focusedBorder: InputBorder.none,
                      isDense: true,
                      contentPadding: EdgeInsets.zero,
                    ),
                  ),
                ),
                if (_query.isNotEmpty)
                  GestureDetector(
                    onTap: () {
                      _searchCtrl.clear();
                      setState(() => _query = '');
                    },
                    child: BfLinearIcon(
                      BfIconKind.close,
                      size: 13.5,
                      color: secondaryFg,
                    ),
                  ),
              ],
            ),
          ),
        ),
        SingleChildScrollView(
          scrollDirection: Axis.horizontal,
          padding: const EdgeInsets.fromLTRB(14, 0, 14, 8),
          child: Row(
            children: <Widget>[
              BfSelectPill(
                key: const Key('library_filter_all'),
                label: '全部',
                selected: filesState.categoryFilter == 'all',
                compact: true,
                onTap: () =>
                    ref.read(filesProvider.notifier).setCategoryFilter('all'),
              ),
              const SizedBox(width: 6),
              BfSelectPill(
                key: const Key('library_filter_image'),
                label: '图片',
                selected: filesState.categoryFilter == 'image',
                compact: true,
                onTap: () =>
                    ref.read(filesProvider.notifier).setCategoryFilter('image'),
              ),
              const SizedBox(width: 6),
              BfSelectPill(
                key: const Key('library_filter_doc'),
                label: '文档',
                selected: filesState.categoryFilter == 'doc',
                compact: true,
                onTap: () =>
                    ref.read(filesProvider.notifier).setCategoryFilter('doc'),
              ),
              if (widget.botId == null && projBots.isNotEmpty) ...<Widget>[
                Container(
                  width: 1,
                  height: 16,
                  margin: const EdgeInsets.symmetric(horizontal: 8),
                  color: BfPalette.border(isDark),
                ),
                BfSelectPill(
                  label: '全部 Bot',
                  selected: _selectedBotFilter == null,
                  compact: true,
                  accentColor: BfPalette.sky,
                  onTap: () => setState(() => _selectedBotFilter = null),
                ),
                for (final BotItem b in projBots) ...<Widget>[
                  const SizedBox(width: 6),
                  BfSelectPill(
                    label: b.name,
                    selected: _selectedBotFilter == b.id,
                    compact: true,
                    accentColor: BfPalette.sky,
                    onTap: () => setState(() => _selectedBotFilter = b.id),
                  ),
                ],
              ],
            ],
          ),
        ),
        Expanded(
          child: items.isEmpty
              ? Center(
                  child: Text(
                    '暂无匹配资料',
                    style: TextStyle(fontSize: 13.5, color: secondaryFg),
                  ),
                )
              : ListView.builder(
                  key: const Key('library_files_list'),
                  padding: EdgeInsets.fromLTRB(
                    14,
                    2,
                    14,
                    widget.bottomPadding,
                  ),
                  itemCount: items.length,
                  itemBuilder: (BuildContext context, int idx) {
                    final LibraryAttachment item = items[idx];
                    final BotItem? ownerBot =
                        item.botId != null ? ws.botById(item.botId!) : null;
                    final int clampedWidth = item.imageWidthPx == null
                        ? AttachmentTransferService.maxPreviewDecodeWidthPx
                        : AttachmentTransferService.clampedPreviewWidth(
                            item.imageWidthPx!,
                          );
                    return Padding(
                      padding: const EdgeInsets.only(bottom: 8),
                      child: BfSurfaceCard(
                        key: Key('library_item_${item.id}'),
                        darkMode: isDark,
                        borderRadius: 16,
                        padding: const EdgeInsets.symmetric(
                          horizontal: 12,
                          vertical: 10,
                        ),
                        onTap: () => showLibraryFilePreview(
                          context,
                          item: item,
                          ownerBotName: ownerBot?.name,
                        ),
                        child: Row(
                          children: <Widget>[
                            _LibraryLeadingPreview(item: item, isDark: isDark),
                            const SizedBox(width: 10),
                            Expanded(
                              child: Column(
                                crossAxisAlignment: CrossAxisAlignment.start,
                                children: <Widget>[
                                  Text(
                                    item.fileName,
                                    maxLines: 1,
                                    overflow: TextOverflow.ellipsis,
                                    style: TextStyle(
                                      fontSize: 13.5,
                                      fontWeight: FontWeight.w600,
                                      color: primaryFg,
                                    ),
                                  ),
                                  const SizedBox(height: 3),
                                  Row(
                                    children: <Widget>[
                                      if (ownerBot != null) ...<Widget>[
                                        Container(
                                          key: Key(
                                            'library_bot_tag_${item.id}',
                                          ),
                                          padding: const EdgeInsets.symmetric(
                                            horizontal: 6,
                                            vertical: 1,
                                          ),
                                          decoration: BoxDecoration(
                                            color: BfPalette.cardSubtle(isDark),
                                            borderRadius:
                                                BorderRadius.circular(999),
                                            border: Border.all(
                                              color: BfPalette.border(isDark),
                                            ),
                                          ),
                                          child: Text(
                                            ownerBot.name,
                                            style: TextStyle(
                                              fontSize: 10,
                                              fontWeight: FontWeight.w600,
                                              color: secondaryFg,
                                            ),
                                          ),
                                        ),
                                        const SizedBox(width: 6),
                                      ],
                                      Expanded(
                                        child: Text(
                                          '${item.formattedSize} · ${item.createdAtLabel}'
                                          '${item.isImage ? ' · ${clampedWidth}px' : ''}',
                                          maxLines: 1,
                                          overflow: TextOverflow.ellipsis,
                                          style: TextStyle(
                                            fontSize: 11.5,
                                            color: secondaryFg,
                                          ),
                                        ),
                                      ),
                                    ],
                                  ),
                                ],
                              ),
                            ),
                            IconButton(
                              icon: BfLinearIcon(
                                BfIconKind.trash,
                                size: 16,
                                color: secondaryFg,
                              ),
                              tooltip: '删除缓存',
                              onPressed: () => ref
                                  .read(filesProvider.notifier)
                                  .removeAttachment(item.id),
                            ),
                          ],
                        ),
                      ),
                    );
                  },
                ),
        ),
      ],
    );
  }
}

/// Real image thumbnail loader (`tool.file.preview_token` -> `GET /file/<tok>?thumb=1`)
/// with graceful fallback icon when offline or non-image (`BF-375`).
class _LibraryLeadingPreview extends ConsumerStatefulWidget {
  const _LibraryLeadingPreview({
    required this.item,
    required this.isDark,
  });

  final LibraryAttachment item;
  final bool isDark;

  @override
  ConsumerState<_LibraryLeadingPreview> createState() =>
      _LibraryLeadingPreviewState();
}

class _LibraryLeadingPreviewState
    extends ConsumerState<_LibraryLeadingPreview> {
  Uint8List? _thumbBytes;

  @override
  void initState() {
    super.initState();
    _loadThumbIfNeeded();
  }

  @override
  void didUpdateWidget(covariant _LibraryLeadingPreview oldWidget) {
    super.didUpdateWidget(oldWidget);
    if (oldWidget.item.id != widget.item.id) {
      _thumbBytes = null;
      _loadThumbIfNeeded();
    }
  }

  void _loadThumbIfNeeded() {
    if (!widget.item.isImage) {
      return;
    }
    final BlobChannelTransport blob = ref.read(blobChannelTransportProvider);
    if (blob is! HttpBlobChannelTransport) {
      return;
    }
    if (ref.read(primaryConnectionConfigProvider) == null) {
      return;
    }
    unawaited(_fetchThumb(blob));
  }

  Future<void> _fetchThumb(HttpBlobChannelTransport blob) async {
    try {
      final int? numericId = int.tryParse(widget.item.id);
      final Map<String, Object?> resp =
          await ref.read(primaryConnectorProvider).call(
        'tool.file.preview_token',
        <String, Object?>{
          if (numericId != null && numericId > 0) 'attach_id': numericId,
          if (widget.item.projId > 0) 'proj_id': widget.item.projId,
          if (widget.item.effectivePath.isNotEmpty)
            'file_path': widget.item.effectivePath,
        },
        linkId: BfRpcIds.toolFilePreviewToken,
      );
      final String tok = (resp['token'] ?? '').toString().trim();
      if (tok.isEmpty || !mounted) {
        return;
      }
      final Uint8List? bytes = await blob.fetchPreviewBytes(
        token: tok,
        thumb: true,
      );
      if (bytes != null && bytes.isNotEmpty && mounted) {
        setState(() => _thumbBytes = bytes);
      }
    } on Object {
      // Keep clean placeholder icon when offline or preview token unavailable.
    }
  }

  @override
  Widget build(BuildContext context) {
    final Uint8List? bytes = _thumbBytes;
    if (bytes != null && bytes.isNotEmpty) {
      return ClipRRect(
        key: Key('library_thumb_img_${widget.item.id}'),
        borderRadius: BorderRadius.circular(10),
        child: Image.memory(
          bytes,
          width: 44,
          height: 44,
          fit: BoxFit.cover,
          gaplessPlayback: true,
          cacheWidth: 132,
          errorBuilder: (_, __, ___) => _placeholder(),
        ),
      );
    }
    return _placeholder();
  }

  Widget _placeholder() {
    return Container(
      width: 44,
      height: 44,
      decoration: BoxDecoration(
        color: BfPalette.cardSubtle(widget.isDark),
        borderRadius: BorderRadius.circular(10),
      ),
      alignment: Alignment.center,
      child: Icon(
        widget.item.isImage
            ? Icons.image_outlined
            : Icons.description_outlined,
        size: 19,
        color: widget.item.isImage ? BfPalette.sky : BfPalette.brandOrange,
      ),
    );
  }
}
