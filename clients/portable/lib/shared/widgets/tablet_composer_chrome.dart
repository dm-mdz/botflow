import 'package:flutter/foundation.dart' show ValueListenable;
// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../state/chat_state.dart';
import '../state/workspace_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'composer_perm_popover.dart';
import 'phone_composer_chrome.dart';
import 'plush_avatar.dart';
import 'voice_capsule_glow_painter.dart';

/// Tablet / wide-layout composer capsule (`r=20`) with Desktop-aligned anchored
/// floating popover triggers (`+`, Model pill, Permission pill, ContextRing).
class TabletComposerChrome extends StatelessWidget {
  const TabletComposerChrome({
    super.key,
    required this.bot,
    required this.convId,
    required this.controller,
    required this.focusNode,
    required this.scrollController,
    required this.voiceButton,
    required this.isBusy,
    required this.hasDraftInput,
    required this.supportsSteer,
    required this.uploading,
    required this.usage,
    required this.modelLabel,
    this.serviceTier = '',
    this.voiceGlowNotifier,
    required this.permVisual,
    required this.activePopover,
    required this.onTextChanged,
    required this.onOpenAddContext,
    required this.onOpenModel,
    required this.onOpenPerm,
    required this.onCompact,
    required this.onStopTurn,
    required this.onSubmit,
    required this.onSubmitQueue,
  });

  final BotItem bot;
  final int convId;
  final TextEditingController controller;
  final FocusNode focusNode;
  final ScrollController scrollController;
  final Widget voiceButton;
  final bool isBusy;
  final bool hasDraftInput;
  final bool supportsSteer;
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
  final VoidCallback onSubmitQueue;

  Widget _buildCircleBtn({
    required Key btnKey,
    required String tooltip,
    required VoidCallback onTap,
    required bool isDark,
    required Widget icon,
    bool highlighted = false,
  }) =>
      Tooltip(
        message: tooltip,
        child: GestureDetector(
          key: btnKey,
          behavior: HitTestBehavior.opaque,
          onTap: onTap,
          child: Container(
            width: 30,
            height: 30,
            decoration: BoxDecoration(
              color: highlighted
                  ? BfPalette.sky.withValues(alpha: isDark ? 0.20 : 0.12)
                  : BfPalette.cardSubtle(isDark),
              shape: BoxShape.circle,
            ),
            alignment: Alignment.center,
            child: icon,
          ),
        ),
      );

  Widget _buildCapsule({
    required Key btnKey,
    required VoidCallback onTap,
    required Color bgColor,
    Color? borderColor,
    Widget? leadingIcon,
    Widget? badge,
    Widget? trailingIcon,
    required String label,
    required Color labelColor,
    double fontSize = 10.5,
    FontWeight fontWeight = FontWeight.w500,
    double? maxLabelWidth,
  }) {
    Widget text = Text(
      label,
      maxLines: 1,
      overflow: TextOverflow.ellipsis,
      style: TextStyle(
        fontSize: fontSize,
        fontWeight: fontWeight,
        color: labelColor,
      ),
    );
    if (maxLabelWidth != null) {
      text = ConstrainedBox(
        constraints: BoxConstraints(maxWidth: maxLabelWidth),
        child: text,
      );
    }
    return GestureDetector(
      key: btnKey,
      behavior: HitTestBehavior.opaque,
      onTap: onTap,
      child: Container(
        padding: const EdgeInsets.symmetric(horizontal: 8, vertical: 5),
        decoration: BoxDecoration(
          color: bgColor,
          borderRadius: BorderRadius.circular(999),
          border: borderColor != null ? Border.all(color: borderColor) : null,
        ),
        child: Row(
          mainAxisSize: MainAxisSize.min,
          children: <Widget>[
            if (leadingIcon != null) ...<Widget>[
              leadingIcon,
              const SizedBox(width: 4),
            ],
            text,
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
    final bool addOpen = activePopover == 'add';
    final bool modelOpen = activePopover == 'model';
    final bool permOpen = activePopover == 'perm';

    return RepaintBoundary(
      key: const Key('composer_voice_glow_layer'),
      child: CustomPaint(
        foregroundPainter: voiceGlowNotifier != null
            ? VoiceCapsuleGlowPainter(
                glowListenable: voiceGlowNotifier!,
                borderRadius: 20,
                isDark: isDark,
              )
            : null,
        child: Container(
          key: const Key('chat_composer_capsule'),
          padding: const EdgeInsets.fromLTRB(12, 8, 10, 8),
          decoration: BoxDecoration(
            color: BfPalette.surfaceCard(isDark),
            borderRadius: BorderRadius.circular(20),
            border: Border.all(color: BfPalette.borderSubtle(isDark)),
            boxShadow: <BoxShadow>[
              BoxShadow(
                color: Colors.black.withValues(alpha: isDark ? 0.36 : 0.08),
                blurRadius: 18,
                offset: const Offset(0, 6),
              ),
            ],
          ),
          child: Column(
            mainAxisSize: MainAxisSize.min,
            children: <Widget>[
              TextField(
                key: Key('chat_composer_input_$convId'),
                controller: controller,
                focusNode: focusNode,
                scrollController: scrollController,
                enableInteractiveSelection: true,
                minLines: 1,
                maxLines: 4,
                style: TextStyle(fontSize: 14, color: primaryFg),
                decoration: InputDecoration(
                  filled: false,
                  isDense: true,
                  hintText: isBusy
                      ? (supportsSteer
                          ? '输入补充指示，直接发送…'
                          : 'Bot 运行中，发送将立即接管回复…')
                      : '向 ${bot.name} 发消息（输入 / 调出命令）…',
                  hintStyle: TextStyle(fontSize: 13.5, color: secondaryFg),
                  border: InputBorder.none,
                  enabledBorder: InputBorder.none,
                  focusedBorder: InputBorder.none,
                  contentPadding: const EdgeInsets.symmetric(
                    horizontal: 2,
                    vertical: 4,
                  ),
                ),
                onChanged: onTextChanged,
              ),
              const SizedBox(height: 6),
              Row(
                children: <Widget>[
                  Expanded(
                    child: SingleChildScrollView(
                      scrollDirection: Axis.horizontal,
                      child: Row(
                        mainAxisSize: MainAxisSize.min,
                        children: <Widget>[
                          Builder(
                            builder: (BuildContext btnCtx) => _buildCircleBtn(
                              btnKey: const Key('composer_attach_btn'),
                              tooltip: '添加上下文',
                              highlighted: addOpen,
                              onTap: () => onOpenAddContext(btnCtx),
                              isDark: isDark,
                              icon: BfLinearIcon(
                                BfIconKind.plus,
                                size: 15,
                                color: (uploading || addOpen)
                                    ? BfPalette.sky
                                    : primaryFg,
                              ),
                            ),
                          ),
                          const SizedBox(width: 6),
                          Builder(
                            builder: (BuildContext btnCtx) => _buildCapsule(
                              btnKey: const Key('composer_model_perm_btn'),
                              onTap: () => onOpenModel(btnCtx),
                              bgColor: modelOpen
                                  ? BfPalette.cardElevated(isDark)
                                  : BfPalette.cardSubtle(isDark),
                              borderColor: modelOpen
                                  ? BfPalette.borderStrong(isDark)
                                  : null,
                              label: modelLabel,
                              labelColor: primaryFg,
                              fontSize: 11,
                              fontWeight: FontWeight.w600,
                              maxLabelWidth: 188,
                              badge: buildComposerServiceTierBadge(
                                serviceTier,
                                isDark,
                              ),
                              trailingIcon: BfLinearIcon(
                                BfIconKind.chevronDown,
                                size: 12,
                                color: modelOpen ? primaryFg : secondaryFg,
                              ),
                            ),
                          ),
                          const SizedBox(width: 5),
                          Builder(
                            builder: (BuildContext btnCtx) => _buildCapsule(
                              btnKey: const Key('composer_perm_btn'),
                              onTap: () => onOpenPerm(btnCtx),
                              bgColor: permVisual.triggerBg(
                                isDark,
                                open: permOpen,
                              ),
                              borderColor: permVisual.triggerBorder(
                                isDark,
                                open: permOpen,
                              ),
                              leadingIcon: BfLinearIcon(
                                permVisual.icon,
                                size: 12,
                                color: permVisual.iconColor(isDark),
                              ),
                              label: permVisual.shortLabel,
                              labelColor: permVisual.labelColor(isDark),
                              fontWeight: permVisual.tone != ComposerPermTone.safe
                                  ? FontWeight.w600
                                  : FontWeight.w500,
                            ),
                          ),
                        ],
                      ),
                    ),
                  ),
                  const SizedBox(width: 6),
                  ContextRingIndicator(
                    ratio: usage.ratio,
                    usage: usage,
                    onCompact: onCompact,
                  ),
                  const SizedBox(width: 6),
                  voiceButton,
                  const SizedBox(width: 6),
                  ChatComposerActionButtons(
                    isBusy: isBusy,
                    hasDraftInput: hasDraftInput,
                    supportsSteer: supportsSteer,
                    isDark: isDark,
                    onStopTurn: onStopTurn,
                    onSubmitPrimary: onSubmit,
                    onSubmitQueue: onSubmitQueue,
                  ),
                ],
              ),
            ],
          ),
        ),
      ),
    );
  }
}
