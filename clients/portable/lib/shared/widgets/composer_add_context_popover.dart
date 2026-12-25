// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../theme/bf_ui_primitives.dart';
import 'composer_floating_popover.dart';

/// Compact anchored floating popover for the composer `+` button, achieving 1:1
/// visual and behavioral parity with Desktop `ComposerAddContextPopover.svelte`.
///
/// Opens directly above the `+` trigger (width `216pt`, never a half-screen
/// bottom sheet) with instant-close + execute on item tap:
/// - `从相册选图` (`image`)
/// - `选择文件` (`paperclip`)
/// - `音频文件` (`mic`, only when active vendor supports audio)
/// - `@ 引用` (`atSign`, trailing muted `@` hint)
/// - `/ 指令` (`slashSquare`, trailing muted `/` hint)
class ComposerAddContextPopover extends StatelessWidget {
  const ComposerAddContextPopover({
    super.key,
    required this.onPickGallery,
    required this.onAttachFile,
    required this.onInsertPrefix,
    this.supportsAudio = false,
    this.onPickAudio,
  });

  static const double popoverWidth = 216.0;

  final VoidCallback onPickGallery;
  final VoidCallback onAttachFile;
  final ValueChanged<String> onInsertPrefix;
  final bool supportsAudio;
  final VoidCallback? onPickAudio;

  static Future<void> show(
    BuildContext triggerContext, {
    required VoidCallback onPickGallery,
    required VoidCallback onAttachFile,
    required ValueChanged<String> onInsertPrefix,
    bool supportsAudio = false,
    VoidCallback? onPickAudio,
  }) {
    return showComposerFloatingPopover<void>(
      triggerContext: triggerContext,
      width: popoverWidth,
      maxHeight: 320.0,
      align: ComposerPopoverAlign.left,
      cardKey: const Key('composer_add_context_popover'),
      barrierLabel: '关闭添加上下文菜单',
      builder: (_) => ComposerAddContextPopover(
        onPickGallery: onPickGallery,
        onAttachFile: onAttachFile,
        onInsertPrefix: onInsertPrefix,
        supportsAudio: supportsAudio,
        onPickAudio: onPickAudio,
      ),
    );
  }

  void _activate(BuildContext context, VoidCallback action) {
    Navigator.of(context).pop();
    action();
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color mutedFg = BfPalette.textMuted(isDark);

    return SingleChildScrollView(
      padding: const EdgeInsets.all(6),
      child: Column(
        mainAxisSize: MainAxisSize.min,
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          Padding(
            padding: const EdgeInsets.fromLTRB(10, 5, 10, 6),
            child: Text(
              '添加上下文',
              style: TextStyle(
                fontSize: 12,
                fontWeight: FontWeight.w600,
                color: mutedFg,
              ),
            ),
          ),
          _ContextMenuRow(
            key: const Key('composer_attach_gallery_item'),
            icon: BfIconKind.image,
            label: '从相册选图',
            isDark: isDark,
            onTap: () => _activate(context, onPickGallery),
          ),
          _ContextMenuRow(
            key: const Key('composer_attach_file_item'),
            icon: BfIconKind.paperclip,
            label: '选择文件',
            isDark: isDark,
            onTap: () => _activate(context, onAttachFile),
          ),
          if (supportsAudio && onPickAudio != null)
            _ContextMenuRow(
              key: const Key('composer_attach_audio_item'),
              icon: BfIconKind.mic,
              label: '音频文件',
              isDark: isDark,
              onTap: () => _activate(context, onPickAudio!),
            ),
          _ContextMenuRow(
            key: const Key('composer_ctx_mention_item'),
            icon: BfIconKind.atSign,
            label: '@ 引用',
            hint: '@',
            isDark: isDark,
            onTap: () => _activate(context, () => onInsertPrefix('@')),
          ),
          _ContextMenuRow(
            key: const Key('composer_ctx_slash_item'),
            icon: BfIconKind.slashSquare,
            label: '/ 指令',
            hint: '/',
            isDark: isDark,
            onTap: () => _activate(context, () => onInsertPrefix('/')),
          ),
        ],
      ),
    );
  }
}

class _ContextMenuRow extends StatelessWidget {
  const _ContextMenuRow({
    super.key,
    required this.icon,
    required this.label,
    required this.isDark,
    required this.onTap,
    this.hint,
  });

  final BfIconKind icon;
  final String label;
  final bool isDark;
  final VoidCallback onTap;
  final String? hint;

  @override
  Widget build(BuildContext context) {
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final Color mutedFg = BfPalette.textMuted(isDark);

    return Material(
      type: MaterialType.transparency,
      child: InkWell(
        borderRadius: BorderRadius.circular(8),
        onTap: onTap,
        child: ConstrainedBox(
          constraints: const BoxConstraints(minHeight: 36),
          child: Padding(
            padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 7),
            child: Row(
              children: <Widget>[
                BfLinearIcon(
                  icon,
                  size: 15,
                  strokeWidth: 1.7,
                  color: secondaryFg,
                ),
                const SizedBox(width: 10),
                Expanded(
                  child: Text(
                    label,
                    maxLines: 1,
                    overflow: TextOverflow.ellipsis,
                    style: TextStyle(
                      fontSize: 13.5,
                      fontWeight: FontWeight.w500,
                      color: primaryFg,
                    ),
                  ),
                ),
                if (hint != null) ...<Widget>[
                  const SizedBox(width: 8),
                  Text(
                    hint!,
                    style: TextStyle(
                      fontSize: 12,
                      fontFamily: 'monospace',
                      fontWeight: FontWeight.w500,
                      color: mutedFg,
                    ),
                  ),
                ],
              ],
            ),
          ),
        ),
      ),
    );
  }
}
