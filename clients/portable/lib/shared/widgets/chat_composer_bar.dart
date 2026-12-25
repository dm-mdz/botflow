import 'dart:async';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../media/attachment_transfer.dart';
import '../proto/gen/vendors.gen.dart';
import '../state/app_providers.dart';
import '../state/chat_state.dart';
import '../state/workspace_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'bf_top_toast.dart';
import 'composer_add_context_popover.dart';
import 'composer_model_popover.dart';
import 'composer_perm_popover.dart';
import 'message_quote_widgets.dart';
import 'phone_composer_chrome.dart';
import 'portable_icons.dart';
import 'tablet_composer_chrome.dart';
import 'voice_capsule_glow_painter.dart';
import 'voice_record_button.dart';

/// Floating `r=20` chat composer capsule synced to Riverpod `draftsByConv[convId]`.
///
/// Features:
/// - Multi-line borderless text input with `/` 3-layer slash command completion (`5923/5926`).
/// - Bottom control strip: `+` attachment button, optional audio button, model/reasoning
///   pill, permission pill, context usage ring, busy stop button, and blue circular send button.
/// - P2-1 hardened `_handleAttachmentUpload`: wraps file picking and upload in `try/catch`,
///   showing a Chinese error [SnackBar] on size-limit or transport errors while preserving draft.
class ChatComposerBar extends ConsumerStatefulWidget {
  const ChatComposerBar({
    super.key,
    required this.bot,
    required this.convId,
    this.v21MobileStyle = false,
  });

  final BotItem bot;
  final int convId;
  final bool v21MobileStyle;

  @override
  ConsumerState<ChatComposerBar> createState() => _ChatComposerBarState();
}

class _ChatComposerBarState extends ConsumerState<ChatComposerBar> {
  late final TextEditingController _controller;
  late final FocusNode _inputFocusNode;
  late final ScrollController _inputScrollController;
  final ValueNotifier<VoiceGlowFrame> _voiceGlowNotifier =
      ValueNotifier<VoiceGlowFrame>(VoiceGlowFrame.idle);
  final VoiceRecordController _voiceController = VoiceRecordController();
  final Map<int, TextSelection> _selectionByConv = <int, TextSelection>{};
  final Map<int, double> _scrollOffsetByConv = <int, double>{};
  bool _slashLoaded = false;
  bool _uploading = false;
  String? _openPopover;

  @override
  void initState() {
    super.initState();
    final String initial = ref.read(chatProvider).draftFor(widget.convId);
    _controller = TextEditingController(text: initial);
    _inputFocusNode = FocusNode();
    _inputScrollController = ScrollController();
    _controller.addListener(_rememberSelection);
    _inputScrollController.addListener(_rememberScrollOffset);
    if (initial.isNotEmpty) {
      _controller.selection = TextSelection.collapsed(offset: initial.length);
      _scheduleScrollRestore(scrollToTail: true);
    }
  }

  void _rememberSelection() {
    _selectionByConv[widget.convId] = _controller.selection;
  }

  void _rememberScrollOffset() {
    if (_inputScrollController.hasClients) {
      _scrollOffsetByConv[widget.convId] = _inputScrollController.offset;
    }
  }

  TextSelection _clampSelection(TextSelection? raw, int textLen) {
    if (raw == null || !raw.isValid) {
      return TextSelection.collapsed(offset: textLen);
    }
    return TextSelection(
      baseOffset: raw.baseOffset.clamp(0, textLen),
      extentOffset: raw.extentOffset.clamp(0, textLen),
    );
  }

  void _scheduleScrollRestore({double? targetOffset, bool scrollToTail = false}) {
    WidgetsBinding.instance.addPostFrameCallback((_) {
      if (!mounted || !_inputScrollController.hasClients) {
        return;
      }
      final double maxExt = _inputScrollController.position.maxScrollExtent;
      if (scrollToTail || targetOffset == null) {
        _inputScrollController.jumpTo(maxExt);
      } else {
        _inputScrollController.jumpTo(targetOffset.clamp(0.0, maxExt));
      }
    });
  }

  @override
  void didUpdateWidget(covariant ChatComposerBar oldWidget) {
    super.didUpdateWidget(oldWidget);
    if (oldWidget.convId != widget.convId) {
      unawaited(_voiceController.stopRecording(discardPending: true));
      _selectionByConv[oldWidget.convId] = _controller.selection;
      if (_inputScrollController.hasClients) {
        _scrollOffsetByConv[oldWidget.convId] = _inputScrollController.offset;
      }
      final String next = ref.read(chatProvider).draftFor(widget.convId);
      final TextSelection? savedSel = _selectionByConv[widget.convId];
      final TextSelection resolvedSel = _clampSelection(savedSel, next.length);
      _controller.value = TextEditingValue(text: next, selection: resolvedSel);
      final double? savedOff = _scrollOffsetByConv[widget.convId];
      final bool atTail = resolvedSel.extentOffset >= next.length;
      _scheduleScrollRestore(targetOffset: savedOff, scrollToTail: savedOff == null || atTail);
    }
  }

  void _syncControllerText(String nextText) {
    if (_controller.text != nextText) {
      _controller.value = TextEditingValue(
        text: nextText,
        selection: TextSelection.collapsed(offset: nextText.length),
      );
    }
  }

  /// Inserts ASR transcript at current caret/selection without auto-sending (`BF-500`).
  void _insertTranscriptAtCursor(String rawTranscript) {
    final String piece = rawTranscript.trim();
    if (piece.isEmpty) {
      return;
    }
    final String current = _controller.text;
    final TextSelection sel = _clampSelection(_controller.selection, current.length);
    final int start = sel.start >= 0 ? sel.start : current.length;
    final int end = sel.end >= 0 ? sel.end : current.length;
    final String before = current.substring(0, start);
    final String after = current.substring(end);
    final String sep =
        (before.isNotEmpty && !before.endsWith(' ') && !before.endsWith('\n'))
            ? ' '
            : '';
    final String nextText = '$before$sep$piece$after';
    final int nextCaret = before.length + sep.length + piece.length;
    _controller.value = TextEditingValue(
      text: nextText,
      selection: TextSelection.collapsed(offset: nextCaret),
    );
    _selectionByConv[widget.convId] = _controller.selection;
    ref.read(chatProvider.notifier).setDraft(widget.convId, nextText);
    _scheduleScrollRestore(scrollToTail: nextCaret >= nextText.length);
  }

  @override
  void dispose() {
    unawaited(_voiceController.stopRecording(discardPending: true));
    _voiceGlowNotifier.value = VoiceGlowFrame.idle;
    _voiceGlowNotifier.dispose();
    _controller.removeListener(_rememberSelection);
    _inputScrollController.removeListener(_rememberScrollOffset);
    _controller.dispose();
    _inputFocusNode.dispose();
    _inputScrollController.dispose();
    super.dispose();
  }

  void _handleInsertPrefix(String prefix) {
    final String cur = _controller.text;
    final String sep =
        (cur.isNotEmpty && !cur.endsWith(' ') && !cur.endsWith('\n'))
            ? ' '
            : '';
    final String next = '$cur$sep$prefix';
    _controller.value = TextEditingValue(
      text: next,
      selection: TextSelection.collapsed(offset: next.length),
    );
    _selectionByConv[widget.convId] = _controller.selection;
    ref.read(chatProvider.notifier).setDraft(widget.convId, next);
    if (prefix == '/' && !_slashLoaded) {
      _slashLoaded = true;
      ref.read(chatProvider.notifier).loadSlashCommands(botId: widget.bot.id);
    }
    _inputFocusNode.requestFocus();
    _scheduleScrollRestore(scrollToTail: true);
  }

  void _openAddContextPopover(
    BuildContext triggerContext, {
    required bool supportsAudio,
  }) {
    setState(() => _openPopover = 'add');
    ComposerAddContextPopover.show(
      triggerContext,
      supportsAudio: supportsAudio,
      onPickGallery: () => _handleAttachmentUpload(
        audioOnly: false,
        galleryOnly: true,
      ),
      onAttachFile: () => _handleAttachmentUpload(audioOnly: false),
      onPickAudio: supportsAudio
          ? () => _handleAttachmentUpload(audioOnly: true)
          : null,
      onInsertPrefix: _handleInsertPrefix,
    ).whenComplete(() {
      if (mounted && _openPopover == 'add') {
        setState(() => _openPopover = null);
      }
    });
  }

  void _openModelPopover(BuildContext triggerContext) {
    setState(() => _openPopover = 'model');
    ComposerModelPopover.show(
      triggerContext,
      bot: widget.bot,
    ).whenComplete(() {
      if (mounted && _openPopover == 'model') {
        setState(() => _openPopover = null);
      }
    });
  }

  void _openPermPopover(BuildContext triggerContext) {
    setState(() => _openPopover = 'perm');
    ComposerPermPopover.show(
      triggerContext,
      bot: widget.bot,
    ).whenComplete(() {
      if (mounted && _openPopover == 'perm') {
        setState(() => _openPopover = null);
      }
    });
  }

  void _showNotice(String text, {BfToastKind kind = BfToastKind.info}) {
    if (!mounted) return;
    showBfTopToast(context, text, kind: kind);
  }

  Future<void> _submit({String? deliveryMode}) async {
    unawaited(_voiceController.stopRecording(discardPending: true));
    final String raw = ref.read(chatProvider).draftFor(widget.convId).trim();
    if (raw.startsWith('/')) {
      final String? msg = await ref.read(chatProvider.notifier).executeSlashCommand(
        convId: widget.convId,
        botId: widget.bot.id,
        rawCommand: raw,
      );
      if (mounted) {
        _syncControllerText(ref.read(chatProvider).draftFor(widget.convId));
        if (msg != null) _showNotice(msg);
      }
      return;
    }

    final bool isBusyNow = ref.read(presenceProvider).isBotBusy(widget.bot.id) ||
        (ref.read(chatProvider).streamFor(widget.convId)?.active == true);
    final String? sentId = await ref.read(chatProvider.notifier).submitDraft(
      convId: widget.convId,
      deliveryMode: deliveryMode,
      vendorId: widget.bot.vendorId,
      isBusy: isBusyNow,
    );
    if (sentId != null && mounted) {
      _syncControllerText(ref.read(chatProvider).draftFor(widget.convId));
    }
  }

  Future<void> _handleAttachmentUpload({
    required bool audioOnly,
    bool galleryOnly = false,
  }) async {
    if (_uploading) return;
    setState(() => _uploading = true);
    try {
      final AudioPickerCallback picker = ref.read(
        galleryOnly
            ? galleryImagePickerProvider
            : (audioOnly ? audioAttachmentPickerProvider : generalAttachmentPickerProvider),
      );
      final AudioUploadCandidate? picked = await picker();
      if (picked == null) return;
      final AttachmentTransferService transfer = ref.read(attachmentTransferServiceProvider);
      final bool preferHttpStream = picked.hasStreamSource &&
          (picked.effectiveSizeBytes > AttachmentTransferService.streamHttpThresholdBytes ||
              picked.effectiveSizeBytes > AttachmentTransferService.fastRpcMaxRawBytes ||
              picked.bytes.isEmpty);
      final AttachmentUploadResult result = preferHttpStream
          ? await transfer.uploadStream(
              fileName: picked.fileName,
              mimeType: picked.mimeType,
              sizeBytes: picked.effectiveSizeBytes,
              openRead: picked.openRead,
              filePath: picked.filePath,
              fallbackBytes: picked.bytes,
              projId: widget.bot.projId,
            )
          : await transfer.upload(fileName: picked.fileName, mimeType: picked.mimeType, bytes: picked.bytes);
      if (result.ok && result.attachmentId != null) {
        final String resolvedName = result.name.isNotEmpty ? result.name : picked.fileName;
        final String resolvedMime = result.mimeType.isNotEmpty ? result.mimeType : picked.mimeType;
        final int resolvedSize = result.sizeBytes > 0 ? result.sizeBytes : picked.effectiveSizeBytes;
        final bool isImg = picked.mimeType.toLowerCase().startsWith('image/') ||
            ChatAttachmentRef(
              attachmentId: result.attachmentId!,
              fileName: resolvedName,
              mimeType: resolvedMime,
              sizeBytes: resolvedSize,
            ).isImage;
        final bool added = ref.read(chatProvider.notifier).addDraftAttachment(
          widget.convId,
          ChatAttachmentRef(
            attachmentId: result.attachmentId!,
            fileName: resolvedName,
            mimeType: resolvedMime,
            sizeBytes: resolvedSize,
            path: result.path,
            sha256: result.sha256Hex,
            previewBytes: isImg && picked.bytes.length <= 4 * 1024 * 1024 ? picked.bytes : null,
          ),
        );
        if (!added) {
          _showNotice(
            ref.read(chatProvider).lastSendError ?? '附件数量超出上限，已保留当前草稿',
            kind: BfToastKind.error,
          );
          return;
        }
      }
      final String failMsg = result.errorMessage?.trim() ?? '';
      _showNotice(
        result.ok
            ? '${galleryOnly ? '图片' : (audioOnly ? '音频' : '附件')}已上传：${picked.fileName}（${result.attachmentId ?? ''}）'
            : (failMsg.isEmpty
                ? '上传失败，已保留当前草稿'
                : (failMsg.contains('已保留') ? failMsg : '$failMsg（已保留当前草稿）')),
        kind: result.ok ? BfToastKind.success : BfToastKind.error,
      );
    } catch (e) {
      final String detail = e.toString().replaceFirst('Exception: ', '').trim();
      _showNotice(
        detail.isEmpty ? '附件选择或上传失败，已保留当前草稿' : '附件上传失败：$detail（已保留当前草稿）',
        kind: BfToastKind.error,
      );
    } finally {
      if (mounted) setState(() => _uploading = false);
    }
  }

  static ComposerModelPillData _modelPillData(
    BotItem bot,
    List<VendorSpec> catalogVendors,
  ) {
    return resolveComposerModelPill(
      vendorId: bot.vendorId,
      modelId: bot.modelId,
      reasoningTier: bot.reasoningTier,
      catalogVendors: catalogVendors,
      serviceTier: bot.serviceTier,
    );
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);

    final ({
      String draft,
      List<ChatAttachmentRef> pendingAtts,
      ChatMessage? replyTarget,
      String? sendError,
      ContextUsage usage,
      bool streamActive,
      List<SlashCommandItem> slashCommands,
    }) composerSlice = ref.watch(
      chatProvider.select(
        (ChatState s) => (
          draft: s.draftFor(widget.convId),
          pendingAtts: s.pendingAttachmentsFor(widget.convId),
          replyTarget: s.replyTargetFor(widget.convId),
          sendError: s.lastSendError,
          usage: s.usageFor(widget.convId),
          streamActive: s.streamFor(widget.convId)?.active == true,
          slashCommands: s.slashCommands,
        ),
      ),
    );
    final String storeDraft = composerSlice.draft;
    _syncControllerText(storeDraft);

    final List<ChatAttachmentRef> pendingAtts = composerSlice.pendingAtts;
    final ChatMessage? replyTarget = composerSlice.replyTarget;
    final String? sendError = composerSlice.sendError;
    final ContextUsage usage = composerSlice.usage;
    final ({
      bool isBusy,
      int activeConvId,
    }) botPresence = ref.watch(
      presenceProvider.select((s) {
        final e = s.forBot(widget.bot.id);
        return (isBusy: s.isBotBusy(widget.bot.id), activeConvId: e?.activeConvId ?? 0);
      }),
    );
    final bool botPresenceBusy = botPresence.isBusy;
    final bool isCrossConvBusy = botPresenceBusy &&
        botPresence.activeConvId > 0 &&
        botPresence.activeConvId != widget.convId;
    final bool isBusy = botPresenceBusy || composerSlice.streamActive;
    final bool hasDraftInput =
        storeDraft.trim().isNotEmpty || pendingAtts.isNotEmpty;
    final List<VendorSpec> catalogVendors =
        ref.watch(liveCatalogVendorsProvider);
    final VendorSpec liveVendor = ModelTierSelectionHelper.vendorSpecFor(
      widget.bot.vendorId,
      catalogVendors: catalogVendors,
    );
    final bool supportsSteer = supportsNativeSteerVendor(widget.bot.vendorId);
    final bool supportsAudio = liveVendor.capAudio;
    final ComposerModelPillData pillData =
        _modelPillData(widget.bot, catalogVendors);
    final String modelLabel =
        (pillData.serviceTier == 'fast' || pillData.serviceTier == 'flex')
            ? pillData.baseAndTierText
            : pillData.formattedText;
    bool activePermSkips = false;
    for (final VendorPermMode m in liveVendor.permModes) {
      if (m.id == widget.bot.permMode) {
        activePermSkips = m.skipPerms;
        break;
      }
    }
    final ComposerPermVisual permVisual = resolveComposerPermVisual(
      widget.bot.permMode,
      skipPerms: activePermSkips,
    );
    final bool showSlash = storeDraft.trimLeft().startsWith('/');
    final String slashNeedle = storeDraft.trimLeft().toLowerCase();
    final List<SlashCommandItem> matchingSlash = showSlash
        ? composerSlice.slashCommands
            .where((SlashCommandItem c) =>
                c.name.toLowerCase().startsWith(slashNeedle) ||
                slashNeedle == '/')
            .toList()
        : const <SlashCommandItem>[];

    return Padding(
      padding: widget.v21MobileStyle
          ? const EdgeInsets.fromLTRB(12, 0, 12, 10)
          : const EdgeInsets.fromLTRB(12, 4, 12, 10),
      child: Column(
        mainAxisSize: MainAxisSize.min,
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          if (showSlash && matchingSlash.isNotEmpty)
            Padding(
              padding: const EdgeInsets.only(bottom: 6),
              child: BfSurfaceCard(
                key: const Key('slash_command_overlay'),
                borderRadius: 14,
                padding: EdgeInsets.zero,
                child: ConstrainedBox(
                  constraints: const BoxConstraints(maxHeight: 164),
                  child: ListView.builder(
                    shrinkWrap: true,
                    itemCount: matchingSlash.length,
                    itemBuilder: (BuildContext context, int idx) {
                      final SlashCommandItem cmd = matchingSlash[idx];
                      return ListTile(
                        key: Key('slash_item_${cmd.name}'),
                        dense: true,
                        title: Text(
                          '${cmd.name} ${cmd.argHint}'.trim(),
                          style: TextStyle(
                            fontSize: 13,
                            fontWeight: FontWeight.w600,
                            color: primaryFg,
                          ),
                        ),
                        subtitle: Text(
                          cmd.description,
                          style: TextStyle(fontSize: 11.5, color: secondaryFg),
                        ),
                        trailing: BfStatusPill(
                          label: cmd.layer,
                          color: BfPalette.sky,
                        ),
                        onTap: () {
                          ref
                              .read(chatProvider.notifier)
                              .setDraft(widget.convId, '${cmd.name} ');
                          _syncControllerText('${cmd.name} ');
                        },
                      );
                    },
                  ),
                ),
              ),
            ),
          if (sendError != null && sendError.isNotEmpty)
            Container(
              key: const Key('composer_send_error_banner'),
              margin: const EdgeInsets.only(bottom: 6),
              padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 6),
              decoration: BoxDecoration(
                color: BfPalette.rose.withValues(alpha: isDark ? 0.18 : 0.10),
                borderRadius: BorderRadius.circular(12),
                border: Border.all(
                  color: BfPalette.rose.withValues(alpha: 0.32),
                ),
              ),
              child: Row(
                children: <Widget>[
                  const PortableAlertCircleIcon(
                    size: 16,
                    color: BfPalette.rose,
                  ),
                  const SizedBox(width: 6),
                  Expanded(
                    child: Text(
                      sendError,
                      style: TextStyle(
                        fontSize: 12,
                        color: isDark
                            ? const Color(0xFFFCA5A5)
                            : const Color(0xFF991B1B),
                      ),
                    ),
                  ),
                  GestureDetector(
                    onTap: () =>
                        ref.read(chatProvider.notifier).clearSendError(),
                    child: Padding(
                      padding: const EdgeInsets.all(4),
                      child: BfLinearIcon(
                        BfIconKind.close,
                        size: 14,
                        color: secondaryFg,
                      ),
                    ),
                  ),
                ],
              ),
            ),
          if (isCrossConvBusy)
            Container(
              key: const Key('composer_cross_conv_busy_banner'),
              margin: const EdgeInsets.only(bottom: 6),
              padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 5),
              decoration: BoxDecoration(
                color: BfPalette.amber.withValues(alpha: isDark ? 0.16 : 0.12),
                borderRadius: BorderRadius.circular(10),
                border: Border.all(color: BfPalette.amber.withValues(alpha: 0.35)),
              ),
              child: Text(
                'Bot 正在其他会话忙碌 · 可排队等待或立即插队打断发送',
                style: TextStyle(fontSize: 11.5, color: secondaryFg),
              ),
            ),
          if (replyTarget != null)
            ComposerQuoteBar(
              replyTarget: replyTarget,
              onClear: () => ref
                  .read(chatProvider.notifier)
                  .setReplyTarget(widget.convId, null),
            ),
          if (pendingAtts.isNotEmpty)
            ComposerPendingAttachmentsStrip(
              attachments: pendingAtts,
              onRemove: (String attachmentId) => ref
                  .read(chatProvider.notifier)
                  .removeDraftAttachment(widget.convId, attachmentId),
            ),
          if (widget.v21MobileStyle)
            PhoneComposerChrome(
              bot: widget.bot,
              convId: widget.convId,
              controller: _controller,
              focusNode: _inputFocusNode,
              scrollController: _inputScrollController,
              voiceButton: VoiceRecordButton(
                compactMobile: true,
                controller: _voiceController,
                glowNotifier: _voiceGlowNotifier,
                onInsertTranscript: _insertTranscriptAtCursor,
                onNotice: _showNotice,
              ),
              isBusy: isBusy,
              isCrossConvBusy: isCrossConvBusy,
              hasDraftInput: hasDraftInput,
              uploading: _uploading,
              usage: usage,
              modelLabel: modelLabel,
              serviceTier: pillData.serviceTier,
              voiceGlowNotifier: _voiceGlowNotifier,
              permVisual: permVisual,
              activePopover: _openPopover,
              onTextChanged: (String text) {
                ref.read(chatProvider.notifier).setDraft(widget.convId, text);
                if (text.trimLeft().startsWith('/') && !_slashLoaded) {
                  _slashLoaded = true;
                  ref
                      .read(chatProvider.notifier)
                      .loadSlashCommands(botId: widget.bot.id);
                }
              },
              onOpenAddContext: (BuildContext btnCtx) =>
                  _openAddContextPopover(btnCtx, supportsAudio: supportsAudio),
              onOpenModel: _openModelPopover,
              onOpenPerm: _openPermPopover,
              onCompact: () async {
                final String? msg = await ref
                    .read(chatProvider.notifier)
                    .executeSlashCommand(
                      projId: widget.bot.projId,
                      convId: widget.convId,
                      botId: widget.bot.id,
                      rawCommand: '/compact',
                    );
                if (msg != null) {
                  _showNotice(msg);
                }
              },
              onStopTurn: () async {
                await ref.read(chatProvider.notifier).cancelActiveTurn(
                      botId: widget.bot.id,
                      convId: widget.convId,
                    );
              },
              supportsSteer: supportsSteer,
              onSubmit: () => _submit(),
              onSubmitQueue: () => _submit(deliveryMode: 'queue'),
              onSubmitInterrupt: () => _submit(deliveryMode: 'interrupt'),
            )
          else
            TabletComposerChrome(
              bot: widget.bot,
              convId: widget.convId,
              controller: _controller,
              focusNode: _inputFocusNode,
              scrollController: _inputScrollController,
              voiceButton: VoiceRecordButton(
                controller: _voiceController,
                glowNotifier: _voiceGlowNotifier,
                onInsertTranscript: _insertTranscriptAtCursor,
                onNotice: _showNotice,
              ),
              isBusy: isBusy,
              hasDraftInput: hasDraftInput,
              supportsSteer: supportsSteer,
              uploading: _uploading,
              usage: usage,
              modelLabel: modelLabel,
              serviceTier: pillData.serviceTier,
              voiceGlowNotifier: _voiceGlowNotifier,
              permVisual: permVisual,
              activePopover: _openPopover,
              onTextChanged: (String text) {
                ref.read(chatProvider.notifier).setDraft(widget.convId, text);
                if (text.trimLeft().startsWith('/') && !_slashLoaded) {
                  _slashLoaded = true;
                  ref
                      .read(chatProvider.notifier)
                      .loadSlashCommands(botId: widget.bot.id);
                }
              },
              onOpenAddContext: (BuildContext btnCtx) =>
                  _openAddContextPopover(btnCtx, supportsAudio: supportsAudio),
              onOpenModel: _openModelPopover,
              onOpenPerm: _openPermPopover,
              onCompact: () async {
                final String? msg = await ref
                    .read(chatProvider.notifier)
                    .executeSlashCommand(
                      projId: widget.bot.projId,
                      convId: widget.convId,
                      botId: widget.bot.id,
                      rawCommand: '/compact',
                    );
                if (msg != null) {
                  _showNotice(msg);
                }
              },
              onStopTurn: () async {
                await ref.read(chatProvider.notifier).cancelActiveTurn(
                      botId: widget.bot.id,
                      convId: widget.convId,
                    );
              },
              onSubmit: () => _submit(),
              onSubmitQueue: () => _submit(deliveryMode: 'queue'),
            ),
        ],
      ),
    );
  }
}
