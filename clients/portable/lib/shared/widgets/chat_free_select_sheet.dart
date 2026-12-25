// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../state/app_providers.dart';
import '../state/chat_state.dart';
import 'bf_top_toast.dart';

String _extractTrimmedSelection(String text, TextSelection selection) {
  if (!selection.isValid || selection.isCollapsed) return '';
  final int start = selection.start.clamp(0, text.length);
  final int end = selection.end.clamp(0, text.length);
  if (end <= start) return '';
  return text.substring(start, end).trim();
}

/// Modal bottom sheet allowing free text selection, copy-all, and partial-span
/// quoting back into the chat composer (`BF-627`).
Future<void> showFreeSelectTextSheet(
  BuildContext context,
  ChatMessage msg,
) async {
  await showModalBottomSheet<void>(
    context: context,
    isScrollControlled: true,
    useSafeArea: true,
    builder: (BuildContext _) => FreeSelectTextSheet(
      hostContext: context,
      msg: msg,
    ),
  );
}

class FreeSelectTextSheet extends ConsumerStatefulWidget {
  const FreeSelectTextSheet({
    super.key,
    required this.hostContext,
    required this.msg,
  });

  final BuildContext hostContext;
  final ChatMessage msg;

  @override
  ConsumerState<FreeSelectTextSheet> createState() =>
      _FreeSelectTextSheetState();
}

class _FreeSelectTextSheetState extends ConsumerState<FreeSelectTextSheet> {
  TextSelection _selection = const TextSelection.collapsed(offset: -1);

  void _quoteSnippet(String rawSnippet) {
    final String snippet = rawSnippet.trim();
    if (snippet.isEmpty) return;
    ref.read(chatProvider.notifier).setReplyTarget(
          widget.msg.convId,
          widget.msg.copyWith(content: snippet),
        );
    if (mounted && Navigator.of(context).canPop()) {
      Navigator.of(context).pop();
    }
    final BuildContext? toastCtx = widget.hostContext.mounted
        ? widget.hostContext
        : (mounted ? context : null);
    if (toastCtx != null) {
      showBfTopToast(toastCtx, '已引用选中片段到输入框', kind: BfToastKind.success);
    }
  }

  @override
  Widget build(BuildContext context) {
    final String text = widget.msg.content;
    final String selectedSnippet = _extractTrimmedSelection(text, _selection);
    return Padding(
      key: const Key('free_select_text_sheet'),
      padding: const EdgeInsets.fromLTRB(16, 14, 16, 20),
      child: Column(
        mainAxisSize: MainAxisSize.min,
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          Row(
            children: <Widget>[
              Text(
                '自由选字',
                style: Theme.of(context)
                    .textTheme
                    .titleSmall
                    ?.copyWith(fontWeight: FontWeight.w700),
              ),
              const Spacer(),
              TextButton.icon(
                key: const Key('free_select_quote_selected_btn'),
                onPressed: selectedSnippet.isEmpty
                    ? null
                    : () => _quoteSnippet(selectedSnippet),
                icon: const Icon(Icons.format_quote_outlined, size: 16),
                label: const Text('引用选中'),
              ),
              TextButton.icon(
                key: const Key('free_select_copy_all_btn'),
                onPressed: () async {
                  await Clipboard.setData(ClipboardData(text: text));
                  if (context.mounted && Navigator.of(context).canPop()) {
                    Navigator.of(context).pop();
                  }
                  if (widget.hostContext.mounted) {
                    showBfTopToast(widget.hostContext, '已复制到剪贴板', kind: BfToastKind.success);
                  }
                },
                icon: const Icon(Icons.copy_outlined, size: 16),
                label: const Text('全选复制'),
              ),
            ],
          ),
          const SizedBox(height: 8),
          ConstrainedBox(
            constraints: const BoxConstraints(maxHeight: 360),
            child: SingleChildScrollView(
              child: SelectableText(
                text,
                key: const Key('free_select_selectable_text'),
                style: Theme.of(context).textTheme.bodyMedium,
                onSelectionChanged:
                    (TextSelection selection, SelectionChangedCause? _) {
                  if (!mounted) return;
                  setState(() => _selection = selection);
                },
                contextMenuBuilder: (
                  BuildContext menuContext,
                  EditableTextState editableTextState,
                ) {
                  final List<ContextMenuButtonItem> items =
                      List<ContextMenuButtonItem>.of(
                    editableTextState.contextMenuButtonItems,
                  );
                  final TextSelection liveSel =
                      editableTextState.textEditingValue.selection;
                  final String menuSnippet = _extractTrimmedSelection(
                    text,
                    liveSel.isValid && !liveSel.isCollapsed
                        ? liveSel
                        : _selection,
                  );
                  if (menuSnippet.isNotEmpty) {
                    items.insert(
                      0,
                      ContextMenuButtonItem(
                        label: '引用选中片段',
                        onPressed: () {
                          ContextMenuController.removeAny();
                          _quoteSnippet(menuSnippet);
                        },
                      ),
                    );
                  }
                  return AdaptiveTextSelectionToolbar.buttonItems(
                    anchors: editableTextState.contextMenuAnchors,
                    buttonItems: items,
                  );
                },
              ),
            ),
          ),
        ],
      ),
    );
  }
}
