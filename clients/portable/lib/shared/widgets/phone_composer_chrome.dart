import 'package:flutter/foundation.dart' show ValueListenable;
// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../state/chat_state.dart';
import '../state/workspace_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'chat_attachment_card.dart';
import 'composer_perm_popover.dart';
import 'plush_avatar.dart';
import 'voice_capsule_glow_painter.dart';

/// Compact service-tier icon badge (`[zap]` Fast / `[leaf]` Flex) rendered
/// inside `composer_model_perm_btn` right before `chevronDown` (`BF-703`).
Widget? buildComposerServiceTierBadge(String serviceTier, bool isDark) {
  final String st = serviceTier.trim().toLowerCase();
  if (st == 'fast') {
    return Container(
      key: const Key('composer_fast_badge'),
      padding: const EdgeInsets.symmetric(horizontal: 4, vertical: 1.5),
      decoration: BoxDecoration(
        color: BfPalette.amber.withValues(alpha: isDark ? 0.20 : 0.14),
        borderRadius: BorderRadius.circular(999),
      ),
      child: const BfLinearIcon(
        BfIconKind.zap,
        size: 11,
        strokeWidth: 1.9,
        color: BfPalette.amber,
      ),
    );
  }
  if (st == 'flex') {
    return Container(
      key: const Key('composer_flex_badge'),
      padding: const EdgeInsets.symmetric(horizontal: 4, vertical: 1.5),
      decoration: BoxDecoration(
        color: BfPalette.emeraldBright.withValues(alpha: isDark ? 0.18 : 0.12),
        borderRadius: BorderRadius.circular(999),
      ),
      child: const BfLinearIcon(
        BfIconKind.leaf,
        size: 11,
        strokeWidth: 1.9,
        color: BfPalette.emeraldBright,
      ),
    );
  }
  return null;
}

/// Shared pending-attachment chips strip above [ChatComposerBar].
class ComposerPendingAttachmentsStrip extends StatelessWidget {
  const ComposerPendingAttachmentsStrip({
    super.key,
    required this.attachments,
    required this.onRemove,
  });

  final List<ChatAttachmentRef> attachments;
  final ValueChanged<String> onRemove;

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    return Padding(
      padding: const EdgeInsets.only(bottom: 6),
      child: Wrap(
        key: const Key('composer_pending_attachments'),
        spacing: 6,
        runSpacing: 6,
        children: attachments.map((ChatAttachmentRef att) {
          return Container(
            padding: const EdgeInsets.fromLTRB(9, 5, 7, 5),
            decoration: BoxDecoration(
              color: BfPalette.card(isDark),
              borderRadius: BorderRadius.circular(12),
              border: Border.all(color: BfPalette.border(isDark)),
            ),
            child: Row(
              mainAxisSize: MainAxisSize.min,
              children: <Widget>[
                Icon(
                  ChatAttachmentCard.iconForKind(att.mediaKind),
                  size: 14,
                  color: ChatAttachmentCard.accentForKind(att.mediaKind),
                ),
                const SizedBox(width: 5),
                ConstrainedBox(
                  constraints: const BoxConstraints(maxWidth: 140),
                  child: Text(
                    att.fileName,
                    maxLines: 1,
                    overflow: TextOverflow.ellipsis,
                    style: TextStyle(
                      fontSize: 12,
                      fontWeight: FontWeight.w500,
                      color: primaryFg,
                    ),
                  ),
                ),
                const SizedBox(width: 4),
                Text(
                  att.formattedSize,
                  style: TextStyle(fontSize: 10.5, color: secondaryFg),
                ),
                const SizedBox(width: 4),
                GestureDetector(
                  onTap: () => onRemove(att.attachmentId),
                  child: BfLinearIcon(
                    BfIconKind.close,
                    size: 12,
                    color: secondaryFg,
                  ),
                ),
              ],
            ),
          );
        }).toList(),
      ),
    );
  }
}

/// Shared right-hand composer action cluster (`BF-475` + `BF-648` Option A pure-icon redline, 0 Emoji):
/// - Pure-icon circular controls only (zero button text, zero fake client queue capsule):
///   - When busy with empty draft (`isBusy && !hasDraftInput`), shows the red stop icon
///     (`composer_stop_btn`, `BfIconKind.stop`) in place of send.
///   - When busy in current or another conversation with draft input
///     (`(isBusy || isCrossConvBusy) && hasDraftInput`, 1:1 Desktop `ComposerBar.svelte:89`),
///     shows BOTH pure-icon buttons: `composer_queue_btn` (`BfIconKind.cornerDownLeft`,
///     real DB-backed `delivery_mode='queue'`) beside `composer_send_btn` (`BfIconKind.arrowUp`,
///     steer/interrupt send).
class ChatComposerActionButtons extends StatelessWidget {
  const ChatComposerActionButtons({
    super.key,
    required this.isBusy,
    this.isCrossConvBusy = false,
    this.hasDraftInput = false,
    required this.supportsSteer,
    required this.isDark,
    required this.onStopTurn,
    required this.onSubmitPrimary,
    required this.onSubmitQueue,
    this.onSubmitInterrupt,
    this.compactMobile = false,
  });

  final bool isBusy;
  final bool isCrossConvBusy;
  final bool hasDraftInput;
  final bool supportsSteer;
  final bool isDark;
  final VoidCallback onStopTurn;
  final VoidCallback onSubmitPrimary;
  final VoidCallback onSubmitQueue;
  final VoidCallback? onSubmitInterrupt;
  final bool compactMobile;

  @override
  Widget build(BuildContext context) {
    final double stopSize = compactMobile ? 34 : 30;
    final double sendSize = compactMobile ? 34 : 32;
    final bool showStopBtn = isBusy && !hasDraftInput;
    final bool showCrossConvDual = isCrossConvBusy && hasDraftInput;
    final bool showQueueBtn = (isBusy || isCrossConvBusy) && hasDraftInput;
    final bool showSendBtn = !isBusy || hasDraftInput;
    final bool busySteerPrimary = isBusy && hasDraftInput && supportsSteer;
    final Color sendBg = showCrossConvDual
        ? BfPalette.brandOrange
        : (busySteerPrimary
            ? BfPalette.sky
            : (compactMobile ? BfPalette.ctaBg(isDark) : BfPalette.sky));
    final Color sendFg = (showCrossConvDual || busySteerPrimary)
        ? Colors.white
        : (compactMobile ? BfPalette.ctaFg(isDark) : Colors.white);
    final String queueTooltip = isCrossConvBusy ? '排队等待发送' : '本轮后排队';
    final String sendTooltip = showCrossConvDual
        ? '立即插队打断并发送'
        : (!isBusy
            ? '发送'
            : (supportsSteer ? '立即插队发送' : '立即打断当前轮次并发送'));

    return Row(
      mainAxisSize: MainAxisSize.min,
      children: <Widget>[
        if (showStopBtn)
          Tooltip(
            message: '停止当前轮次',
            child: GestureDetector(
              key: const Key('composer_stop_btn'),
              behavior: HitTestBehavior.opaque,
              onTap: onStopTurn,
              child: Container(
                width: stopSize,
                height: stopSize,
                decoration: BoxDecoration(
                  color: BfPalette.rose.withValues(alpha: 0.14),
                  shape: BoxShape.circle,
                  border: Border.all(color: BfPalette.rose.withValues(alpha: 0.40)),
                ),
                alignment: Alignment.center,
                child: BfLinearIcon(
                  BfIconKind.stop,
                  size: compactMobile ? 13.5 : 13,
                  color: BfPalette.rose,
                ),
              ),
            ),
          ),
        if (showQueueBtn) ...<Widget>[
          Tooltip(
            message: queueTooltip,
            child: GestureDetector(
              key: const Key('composer_queue_btn'),
              behavior: HitTestBehavior.opaque,
              onTap: onSubmitQueue,
              child: Container(
                width: sendSize,
                height: sendSize,
                decoration: BoxDecoration(
                  color: BfPalette.cardSubtle(isDark),
                  shape: BoxShape.circle,
                  border: Border.all(color: BfPalette.border(isDark)),
                ),
                alignment: Alignment.center,
                child: BfLinearIcon(
                  BfIconKind.cornerDownLeft,
                  size: 15,
                  color: BfPalette.textPrimary(isDark),
                  strokeWidth: 1.9,
                ),
              ),
            ),
          ),
          const SizedBox(width: 6),
        ],
        if (showSendBtn)
          Tooltip(
            message: sendTooltip,
            child: GestureDetector(
              key: const Key('composer_send_btn'),
              behavior: HitTestBehavior.opaque,
              onTap: showCrossConvDual
                  ? (onSubmitInterrupt ?? onSubmitPrimary)
                  : onSubmitPrimary,
              child: Container(
                width: sendSize,
                height: sendSize,
                decoration: BoxDecoration(
                  color: sendBg,
                  shape: BoxShape.circle,
                ),
                alignment: Alignment.center,
                child: BfLinearIcon(
                  BfIconKind.arrowUp,
                  size: 16,
                  color: sendFg,
                  strokeWidth: 2.0,
                ),
              ),
            ),
          ),
      ],
    );
  }
}

/// Airy Mobile Muse composer layout:
/// - External compact control strip above (`模型·档位`, `权限`, `ContextRing`) — each opens
///   its own dedicated anchored floating popover (1:1 Desktop parity).
/// - Single-line `r=999` solid input pill (`+` floating context popover | borderless TextField | voice | circular send/stop).
class PhoneComposerChrome extends StatelessWidget {
  const PhoneComposerChrome({
    super.key,
    required this.bot,
    required this.convId,
    required this.controller,
    this.focusNode,
    this.scrollController,
    this.voiceButton,
    required this.isBusy,
    this.isCrossConvBusy = false,
    this.hasDraftInput = false,
    required this.uploading,
    required this.usage,
    required this.modelLabel,
    this.serviceTier = '',
    this.voiceGlowNotifier,
    required this.permVisual,
    this.activePopover,
    required this.onTextChanged,
    required this.onOpenAddContext,
    required this.onOpenModel,
    required this.onOpenPerm,
    required this.onCompact,
    required this.onStopTurn,
    required this.onSubmit,
    this.supportsSteer = false,
    this.onSubmitQueue,
    this.onSubmitInterrupt,
  });

  final BotItem bot;
  final int convId;
  final TextEditingController controller;
  final FocusNode? focusNode;
  final ScrollController? scrollController;
  final Widget? voiceButton;
  final bool isBusy;
  final bool isCrossConvBusy;
  final bool hasDraftInput;
  final bool uploading;
  final ContextUsage usage;
  final String modelLabel;
  final String serviceTier;
  final ValueListenable<VoiceGlowFrame>? voiceGlowNotifier;
  final ComposerPermVisual permVisual;
  final String? activePopover;
  final ValueChanged<String> onTextChanged;
  final ValueChanged<BuildContext> onOpenAddContext;
  final ValueChanged<BuildContext> onOpenModel;
  final ValueChanged<BuildContext> onOpenPerm;
  final VoidCallback onCompact;
  final VoidCallback onStopTurn;
  final VoidCallback onSubmit;
  final bool supportsSteer;
  final VoidCallback? onSubmitQueue;
  final VoidCallback? onSubmitInterrupt;

  Widget _pill({
    required Key btnKey,
    required VoidCallback onTap,
    required Color bg,
    required Color border,
    Widget? leadingIcon,
    Widget? badge,
    Widget? trailingIcon,
    required String label,
    required Color fg,
    double? maxWidth,
  }) {
    Widget txt = Text(
      label,
      maxLines: 1,
      overflow: TextOverflow.ellipsis,
      style: TextStyle(fontSize: 11, fontWeight: FontWeight.w600, color: fg),
    );
    if (maxWidth != null) {
      txt = ConstrainedBox(
        constraints: BoxConstraints(maxWidth: maxWidth),
        child: txt,
      );
    }
    return GestureDetector(
      key: btnKey,
      behavior: HitTestBehavior.opaque,
      onTap: onTap,
      child: Container(
        height: 28,
        padding: const EdgeInsets.symmetric(horizontal: 8),
        decoration: BoxDecoration(
          color: bg,
          borderRadius: BorderRadius.circular(999),
          border: Border.all(color: border),
        ),
        child: Row(
          mainAxisSize: MainAxisSize.min,
          children: <Widget>[
            if (leadingIcon != null) ...<Widget>[
              leadingIcon,
              const SizedBox(width: 4),
            ],
            txt,
            if (badge != null) ...<Widget>[
              const SizedBox(width: 4),
              badge,
            ],
            if (trailingIcon != null) ...<Widget>[
              const SizedBox(width: 3),
              trailingIcon,
            ],
          ],
        ),
      ),
    );
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final bool modelOpen = activePopover == 'model';
    final bool permOpen = activePopover == 'perm';
    final bool addOpen = activePopover == 'add';

    return Column(
      mainAxisSize: MainAxisSize.min,
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: <Widget>[
        GestureDetector(
          behavior: HitTestBehavior.translucent,
          onTap: () => FocusManager.instance.primaryFocus?.unfocus(),
          child: Padding(
            key: const Key('phone_composer_controls_row'),
            padding: const EdgeInsets.only(top: 4, bottom: 7),
            child: LayoutBuilder(
              builder: (BuildContext ctx, BoxConstraints constraints) {
                final double avail = constraints.maxWidth;
                final double modelMaxW = avail < 340
                    ? 124.0
                    : (avail < 380 ? 148.0 : (avail < 420 ? 168.0 : 188.0));
                return Row(
                  children: <Widget>[
                    Expanded(
                      child: SingleChildScrollView(
                        key: const Key('phone_composer_controls_scroll'),
                        scrollDirection: Axis.horizontal,
                        physics: const BouncingScrollPhysics(),
                        child: Row(
                          mainAxisSize: MainAxisSize.min,
                          children: <Widget>[
                            Builder(
                              builder: (BuildContext btnCtx) => _pill(
                                btnKey: const Key('composer_model_perm_btn'),
                                onTap: () => onOpenModel(btnCtx),
                                bg: modelOpen
                                    ? BfPalette.cardSubtle(isDark)
                                    : BfPalette.surfaceCard(isDark),
                                border: modelOpen
                                    ? BfPalette.borderStrong(isDark)
                                    : BfPalette.borderSubtle(isDark),
                                label: modelLabel,
                                fg: primaryFg,
                                maxWidth: modelMaxW,
                                badge: buildComposerServiceTierBadge(
                                  serviceTier,
                                  isDark,
                                ),
                                trailingIcon: BfLinearIcon(
                                  BfIconKind.chevronDown,
                                  size: 11.5,
                                  color: modelOpen ? primaryFg : secondaryFg,
                                ),
                              ),
                            ),
                            const SizedBox(width: 5),
                            Builder(
                              builder: (BuildContext btnCtx) => _pill(
                                btnKey: const Key('composer_perm_btn'),
                                onTap: () => onOpenPerm(btnCtx),
                                bg: permVisual.triggerBg(
                                  isDark,
                                  open: permOpen,
                                ),
                                border: permVisual.triggerBorder(
                                  isDark,
                                  open: permOpen,
                                ),
                                leadingIcon: BfLinearIcon(
                                  permVisual.icon,
                                  size: 12,
                                  color: permVisual.iconColor(isDark),
                                ),
                                label: permVisual.shortLabel,
                                fg: permVisual.labelColor(isDark),
                              ),
                            ),
                          ],
                        ),
                      ),
                    ),
                    const SizedBox(width: 6),
                    ContextRingIndicator(
                      size: 20,
                      ratio: usage.ratio,
                      usage: usage,
                      onCompact: onCompact,
                    ),
                  ],
                );
              },
            ),
          ),
        ),

        // Single-line r=999 solid opaque input capsule (BF-616 + BF-699 glow)
        RepaintBoundary(
          key: const Key('composer_voice_glow_layer'),
          child: CustomPaint(
            foregroundPainter: voiceGlowNotifier != null
                ? VoiceCapsuleGlowPainter(
                    glowListenable: voiceGlowNotifier!,
                    borderRadius: 999,
                    isDark: isDark,
                  )
                : null,
            child: Container(
              key: const Key('chat_composer_capsule'),
              padding: const EdgeInsets.fromLTRB(6, 5, 6, 5),
              decoration: BoxDecoration(
                color: BfPalette.surfaceCard(isDark),
                borderRadius: BorderRadius.circular(999),
                border: Border.all(color: BfPalette.borderSubtle(isDark)),
                boxShadow: <BoxShadow>[
                  BoxShadow(
                    color: Colors.black.withValues(alpha: 0.06),
                    blurRadius: 6,
                    offset: const Offset(0, 2),
                  ),
                ],
              ),
              child: Row(
                crossAxisAlignment: CrossAxisAlignment.center,
                children: <Widget>[
                  Builder(
                    builder: (BuildContext btnCtx) => Tooltip(
                      message: '添加上下文',
                      child: GestureDetector(
                        key: const Key('composer_attach_btn'),
                        behavior: HitTestBehavior.opaque,
                        onTap: () => onOpenAddContext(btnCtx),
                        child: Container(
                          width: 34,
                          height: 34,
                          decoration: BoxDecoration(
                            color: addOpen
                                ? BfPalette.sky.withValues(
                                    alpha: isDark ? 0.20 : 0.12,
                                  )
                                : BfPalette.cardSubtle(isDark),
                            shape: BoxShape.circle,
                          ),
                          alignment: Alignment.center,
                          child: BfLinearIcon(
                            BfIconKind.plus,
                            size: 16,
                            color: (uploading || addOpen)
                                ? BfPalette.sky
                                : primaryFg,
                          ),
                        ),
                      ),
                    ),
                  ),
                  const SizedBox(width: 8),
                  Expanded(
                    child: TextField(
                      key: Key('chat_composer_input_$convId'),
                      controller: controller,
                      focusNode: focusNode,
                      scrollController: scrollController,
                      enableInteractiveSelection: true,
                      minLines: 1,
                      maxLines: 4,
                      textInputAction: TextInputAction.send,
                      onSubmitted: (_) => onSubmit(),
                      style: TextStyle(fontSize: 14, color: primaryFg),
                      decoration: InputDecoration(
                        filled: false,
                        isDense: true,
                        hintText: isBusy
                            ? (supportsSteer
                                ? '输入补充指示，直接发送…'
                                : 'Bot 运行中，发送将立即接管回复…')
                            : '发消息给 ${bot.name}…',
                        hintStyle: TextStyle(fontSize: 13.5, color: secondaryFg),
                        border: InputBorder.none,
                        enabledBorder: InputBorder.none,
                        focusedBorder: InputBorder.none,
                        contentPadding: const EdgeInsets.symmetric(
                          horizontal: 2,
                          vertical: 6,
                        ),
                      ),
                      onChanged: onTextChanged,
                    ),
                  ),
                  const SizedBox(width: 6),
                  if (voiceButton != null) ...<Widget>[
                    voiceButton!,
                    const SizedBox(width: 5),
                  ],
                  ChatComposerActionButtons(
                    isBusy: isBusy,
                    isCrossConvBusy: isCrossConvBusy,
                    hasDraftInput: hasDraftInput,
                    supportsSteer: supportsSteer,
                    isDark: isDark,
                    compactMobile: true,
                    onStopTurn: onStopTurn,
                    onSubmitPrimary: onSubmit,
                    onSubmitQueue: onSubmitQueue ?? onSubmit,
                    onSubmitInterrupt: onSubmitInterrupt,
                  ),
                ],
              ),
            ),
          ),
        ),
      ],
    );
  }
}
