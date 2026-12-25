import 'dart:async';
import 'dart:math' as math;

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:markdown/markdown.dart' as md;

import 'markdown_block_cache.dart';

/// Real GFM Markdown renderer built on `package:markdown/markdown.dart`:
/// renders headings, bold/italic/strikethrough, inline code, lists, blockquotes,
/// horizontally scrollable tables, and fenced code blocks with language badge & copy button.
///
/// `P-3` streaming architecture (1:1 Desktop `markdown-blocks.ts`):
/// splits Markdown into closed/settled prefix blocks (O(1) bounded LRU AST cache,
/// `<= 128` entries) + an active trailing block parsed incrementally so live
/// streaming tokens never re-parse settled paragraphs/code/tables.
class MarkdownMessageView extends StatelessWidget {
  const MarkdownMessageView({
    super.key,
    required this.data,
    this.selectable = true,
    this.isStreaming = false,
  });

  final String data;
  final bool selectable;
  final bool isStreaming;

  /// Bounded block-level LRU cache delegated to [MarkdownBlockCache] (`BF-ARCH-05`).
  static const int maxAstCacheEntries = MarkdownBlockCache.maxAstCacheEntries;
  static const int maxAstCacheChars = MarkdownBlockCache.maxAstCacheChars;

  static int get debugAstCacheLength => MarkdownBlockCache.debugAstCacheLength;

  static int get debugBlockParseCount => MarkdownBlockCache.debugBlockParseCount;

  static void clearAstCache() => MarkdownBlockCache.clearAstCache();

  static List<md.Node> parseCachedNodes(
    String normalized, {
    bool streaming = false,
  }) =>
      MarkdownBlockCache.parseCachedNodes(normalized, streaming: streaming);

  static bool isSafeUrl(String raw) {
    final String lower = raw.trim().toLowerCase();
    return lower.startsWith('https://') || lower.startsWith('http://');
  }

  static bool _isBlockTag(String tag) {
    return const <String>{
      'h1',
      'h2',
      'h3',
      'h4',
      'h5',
      'h6',
      'p',
      'pre',
      'blockquote',
      'ul',
      'ol',
      'table',
      'hr',
      'div',
    }.contains(tag);
  }

  @override
  Widget build(BuildContext context) {
    final String normalized =
        data.replaceAll('\r\n', '\n').replaceAll('\r', '\n');
    if (normalized.trim().isEmpty) {
      return const SizedBox.shrink();
    }
    try {
      final List<String> blockSources = splitMarkdownBlocks(normalized);
      if (blockSources.isEmpty) {
        return _buildPlainFallback(context, normalized);
      }
      final Map<String, int> sharedKeyCounts = <String, int>{};
      final List<Widget> children = <Widget>[];
      final int lastIdx = blockSources.length - 1;
      for (int i = 0; i < blockSources.length; i += 1) {
        final String blkSrc = blockSources[i];
        final bool isSettled = !isStreaming || i < lastIdx;
        final List<md.Node> blkNodes =
            MarkdownBlockCache.parseBlockNodes(blkSrc, cacheable: isSettled);
        final List<Widget> blkWidgets = _buildBlockList(
          context,
          blkNodes,
          listDepth: 0,
          sharedKeyCounts: sharedKeyCounts,
        );
        if (blkWidgets.isEmpty) {
          continue;
        }
        if (isSettled && blockSources.length > 1) {
          children.add(
            RepaintBoundary(
              key: ValueKey<String>('md_stable_blk_${i}_${blkSrc.length}_${blkSrc.hashCode}'),
              child: blkWidgets.length == 1
                  ? blkWidgets.first
                  : Column(
                      crossAxisAlignment: CrossAxisAlignment.start,
                      mainAxisSize: MainAxisSize.min,
                      children: blkWidgets,
                    ),
            ),
          );
        } else {
          children.addAll(blkWidgets);
        }
      }
      if (children.isEmpty) {
        return _buildPlainFallback(context, normalized);
      }
      return Column(
        key: const Key('markdown_message_view'),
        crossAxisAlignment: CrossAxisAlignment.start,
        mainAxisSize: MainAxisSize.min,
        children: children,
      );
    } on Object {
      return _buildPlainFallback(context, normalized);
    }
  }

  Widget _buildPlainFallback(BuildContext context, String text) {
    final TextStyle style =
        Theme.of(context).textTheme.bodyMedium ?? const TextStyle(fontSize: 14);
    return KeyedSubtree(
      key: const Key('markdown_message_view'),
      child: selectable
          ? SelectableText(text, style: style)
          : Text(text, style: style),
    );
  }

  List<Widget> _buildBlockList(
    BuildContext context,
    List<md.Node> nodes, {
    required int listDepth,
    Map<String, int>? sharedKeyCounts,
  }) {
    final List<Widget> widgets = <Widget>[];
    final List<md.Node> pendingInlines = <md.Node>[];
    final Map<String, int> keyCounts = sharedKeyCounts ?? <String, int>{};

    Key nextKey(String base) {
      final int idx = keyCounts[base] ?? 0;
      keyCounts[base] = idx + 1;
      return idx == 0 ? Key(base) : Key('${base}_$idx');
    }

    void flushInlines() {
      if (pendingInlines.isEmpty) {
        return;
      }
      final bool hasVisible = pendingInlines.any(
        (md.Node n) => n is! md.Text || n.text.trim().isNotEmpty,
      );
      if (hasVisible) {
        widgets.add(
          Padding(
            padding: const EdgeInsets.only(bottom: 4),
            child: _buildInlineText(context, List<md.Node>.from(pendingInlines)),
          ),
        );
      }
      pendingInlines.clear();
    }

    for (final md.Node node in nodes) {
      if (node is md.Element && _isBlockTag(node.tag)) {
        flushInlines();
        widgets.add(
          _buildBlock(
            context,
            node,
            listDepth: listDepth,
            nextKey: nextKey,
          ),
        );
      } else {
        pendingInlines.add(node);
      }
    }
    flushInlines();
    return widgets;
  }

  Widget _buildBlock(
    BuildContext context,
    md.Element node, {
    required int listDepth,
    required Key Function(String base) nextKey,
  }) {
    final ColorScheme scheme = Theme.of(context).colorScheme;
    switch (node.tag) {
      case 'h1':
      case 'h2':
      case 'h3':
      case 'h4':
      case 'h5':
      case 'h6':
        final double fontSize = switch (node.tag) {
          'h1' => 19.0,
          'h2' => 17.0,
          'h3' => 15.5,
          _ => 14.5,
        };
        return Padding(
          key: nextKey('md_heading_${node.tag}'),
          padding: const EdgeInsets.only(top: 6, bottom: 4),
          child: Text(
            node.textContent,
            style: Theme.of(context).textTheme.bodyMedium?.copyWith(
                  fontSize: fontSize,
                  fontWeight: FontWeight.w800,
                ),
          ),
        );
      case 'hr':
        return Padding(
          key: nextKey('md_hr'),
          padding: const EdgeInsets.symmetric(vertical: 8),
          child: const Divider(height: 1),
        );
      case 'blockquote':
        return Container(
          key: nextKey('md_blockquote'),
          width: double.infinity,
          margin: const EdgeInsets.symmetric(vertical: 6),
          padding: const EdgeInsets.fromLTRB(10, 6, 10, 4),
          decoration: BoxDecoration(
            color: scheme.surfaceContainerLow,
            border: Border(left: BorderSide(color: scheme.primary, width: 3)),
            borderRadius: const BorderRadius.only(
              topRight: Radius.circular(6),
              bottomRight: Radius.circular(6),
            ),
          ),
          child: Column(
            crossAxisAlignment: CrossAxisAlignment.start,
            mainAxisSize: MainAxisSize.min,
            children: _buildBlockList(
              context,
              node.children ?? const <md.Node>[],
              listDepth: listDepth,
            ),
          ),
        );
      case 'pre':
        return _buildCodeBlock(node, blockKey: nextKey('md_code_block'));
      case 'table':
        return _buildTable(context, node, tableKey: nextKey('md_table'));
      case 'ul':
      case 'ol':
        return _buildList(
          context,
          node,
          listDepth: listDepth,
          listKey: nextKey(node.tag == 'ol' ? 'md_ol' : 'md_ul'),
        );
      case 'p':
        return Padding(
          padding: const EdgeInsets.only(bottom: 5),
          child: _buildInlineText(
            context,
            node.children ?? <md.Node>[md.Text(node.textContent)],
          ),
        );
      default:
        return Padding(
          padding: const EdgeInsets.only(bottom: 4),
          child: _buildInlineText(
            context,
            node.children ?? <md.Node>[md.Text(node.textContent)],
          ),
        );
    }
  }

  Widget _buildCodeBlock(md.Element pre, {required Key blockKey}) {
    String language = '';
    String code = pre.textContent;
    final List<md.Node>? children = pre.children;
    if (children != null && children.isNotEmpty && children.first is md.Element) {
      final md.Element codeEl = children.first as md.Element;
      if (codeEl.tag == 'code') {
        code = codeEl.textContent;
        final String cls = codeEl.attributes['class'] ?? '';
        if (cls.startsWith('language-')) {
          language = cls.substring('language-'.length).trim();
        }
      }
    }
    if (code.endsWith('\n')) {
      code = code.substring(0, code.length - 1);
    }
    return _MarkdownCodeBlock(
      blockKey: blockKey,
      language: language.isEmpty ? 'code' : language,
      code: code,
      selectable: selectable,
    );
  }

  Widget _buildList(
    BuildContext context,
    md.Element listEl, {
    required int listDepth,
    required Key listKey,
  }) {
    final bool ordered = listEl.tag == 'ol';
    final List<md.Element> items = (listEl.children ?? const <md.Node>[])
        .whereType<md.Element>()
        .where((md.Element e) => e.tag == 'li')
        .toList();
    return Padding(
      key: listKey,
      padding: EdgeInsets.only(left: math.min(listDepth, 6) * 14.0, bottom: 4),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        mainAxisSize: MainAxisSize.min,
        children: <Widget>[
          for (int i = 0; i < items.length; i++)
            Padding(
              padding: const EdgeInsets.only(bottom: 3),
              child: Row(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: <Widget>[
                  SizedBox(
                    width: 20,
                    child: Text(
                      ordered ? '${i + 1}.' : '•',
                      style: Theme.of(context)
                          .textTheme
                          .bodyMedium
                          ?.copyWith(fontWeight: FontWeight.w700),
                    ),
                  ),
                  Expanded(
                    child: Column(
                      crossAxisAlignment: CrossAxisAlignment.start,
                      mainAxisSize: MainAxisSize.min,
                      children: _buildBlockList(
                        context,
                        items[i].children ?? const <md.Node>[],
                        listDepth: listDepth + 1,
                      ),
                    ),
                  ),
                ],
              ),
            ),
        ],
      ),
    );
  }

  Widget _buildTable(
    BuildContext context,
    md.Element tableEl, {
    required Key tableKey,
  }) {
    final List<List<md.Element>> headerRows = <List<md.Element>>[];
    final List<List<md.Element>> bodyRows = <List<md.Element>>[];

    void collectRows(md.Element section, List<List<md.Element>> target) {
      for (final md.Node rowNode in section.children ?? const <md.Node>[]) {
        if (rowNode is md.Element && rowNode.tag == 'tr') {
          final List<md.Element> cells = (rowNode.children ?? const <md.Node>[])
              .whereType<md.Element>()
              .where((md.Element c) => c.tag == 'th' || c.tag == 'td')
              .toList();
          if (cells.isNotEmpty) {
            target.add(cells);
          }
        }
      }
    }

    for (final md.Node child in tableEl.children ?? const <md.Node>[]) {
      if (child is md.Element && child.tag == 'thead') {
        collectRows(child, headerRows);
      } else if (child is md.Element && child.tag == 'tbody') {
        collectRows(child, bodyRows);
      }
    }

    int colCount = 0;
    for (final List<md.Element> r in <List<md.Element>>[...headerRows, ...bodyRows]) {
      colCount = math.max(colCount, r.length);
    }
    if (colCount == 0) {
      return const SizedBox.shrink();
    }

    final ColorScheme scheme = Theme.of(context).colorScheme;
    final Color borderColor = Theme.of(context).dividerColor;

    TableRow buildRow(List<md.Element> cells, {required bool isHeader}) {
      return TableRow(
        decoration: BoxDecoration(
          color: isHeader ? scheme.surfaceContainerHigh : null,
        ),
        children: List<Widget>.generate(colCount, (int idx) {
          final md.Element? cell = idx < cells.length ? cells[idx] : null;
          return Padding(
            padding: const EdgeInsets.symmetric(horizontal: 12, vertical: 7),
            child: cell == null
                ? const SizedBox.shrink()
                : _buildInlineText(
                    context,
                    cell.children ?? <md.Node>[md.Text(cell.textContent)],
                    forceBold: isHeader,
                  ),
          );
        }),
      );
    }

    return Container(
      key: tableKey,
      margin: const EdgeInsets.symmetric(vertical: 6),
      decoration: BoxDecoration(
        border: Border.all(color: borderColor),
        borderRadius: BorderRadius.circular(8),
      ),
      child: ClipRRect(
        borderRadius: BorderRadius.circular(7),
        child: SingleChildScrollView(
          scrollDirection: Axis.horizontal,
          physics: const ClampingScrollPhysics(),
          child: Table(
            defaultColumnWidth: const IntrinsicColumnWidth(),
            border: TableBorder.symmetric(inside: BorderSide(color: borderColor)),
            children: <TableRow>[
              for (final List<md.Element> r in headerRows)
                buildRow(r, isHeader: true),
              for (final List<md.Element> r in bodyRows)
                buildRow(r, isHeader: false),
            ],
          ),
        ),
      ),
    );
  }

  Widget _buildInlineText(
    BuildContext context,
    List<md.Node> nodes, {
    bool forceBold = false,
  }) {
    final TextStyle base = (Theme.of(context).textTheme.bodyMedium ??
            const TextStyle(fontSize: 14))
        .copyWith(
      fontWeight: forceBold ? FontWeight.w700 : null,
    );
    final TextSpan span = TextSpan(
      style: base,
      children: _buildInlineSpans(context, nodes, base),
    );
    if (!selectable) {
      return Text.rich(span);
    }
    return SelectableText.rich(span);
  }

  List<InlineSpan> _buildInlineSpans(
    BuildContext context,
    List<md.Node> nodes,
    TextStyle currentStyle,
  ) {
    final ColorScheme scheme = Theme.of(context).colorScheme;
    final List<InlineSpan> spans = <InlineSpan>[];
    for (final md.Node node in nodes) {
      if (node is md.Text) {
        spans.add(TextSpan(text: node.text, style: currentStyle));
        continue;
      }
      if (node is! md.Element) {
        continue;
      }
      switch (node.tag) {
        case 'strong':
          final TextStyle bold = currentStyle.copyWith(fontWeight: FontWeight.w700);
          spans.addAll(
            _buildInlineSpans(context, node.children ?? const <md.Node>[], bold),
          );
        case 'em':
          final TextStyle italic = currentStyle.copyWith(fontStyle: FontStyle.italic);
          spans.addAll(
            _buildInlineSpans(context, node.children ?? const <md.Node>[], italic),
          );
        case 'del':
          final TextStyle del =
              currentStyle.copyWith(decoration: TextDecoration.lineThrough);
          spans.addAll(
            _buildInlineSpans(context, node.children ?? const <md.Node>[], del),
          );
        case 'code':
          spans.add(
            TextSpan(
              text: ' ${node.textContent} ',
              style: currentStyle.copyWith(
                fontFamily: 'monospace',
                fontSize: math.max(8.0, (currentStyle.fontSize ?? 14) - 1),
                backgroundColor: scheme.surfaceContainerHigh,
              ),
            ),
          );
        case 'a':
          final String href = node.attributes['href'] ?? '';
          final bool safe = isSafeUrl(href);
          spans.add(
            TextSpan(
              text: node.textContent,
              style: currentStyle.copyWith(
                color: safe ? scheme.primary : scheme.error,
                decoration: TextDecoration.underline,
              ),
            ),
          );
        case 'br':
          spans.add(const TextSpan(text: '\n'));
        default:
          spans.addAll(
            _buildInlineSpans(
              context,
              node.children ?? <md.Node>[md.Text(node.textContent)],
              currentStyle,
            ),
          );
      }
    }
    return spans;
  }
}

class _MarkdownCodeBlock extends StatefulWidget {
  const _MarkdownCodeBlock({
    required this.blockKey,
    required this.language,
    required this.code,
    this.selectable = true,
  });

  final Key blockKey;
  final String language;
  final String code;
  final bool selectable;

  @override
  State<_MarkdownCodeBlock> createState() => _MarkdownCodeBlockState();
}

class _MarkdownCodeBlockState extends State<_MarkdownCodeBlock> {
  bool _copied = false;
  Timer? _resetTimer;

  @override
  void dispose() {
    _resetTimer?.cancel();
    super.dispose();
  }

  Future<void> _copy() async {
    await Clipboard.setData(ClipboardData(text: widget.code));
    if (!mounted) {
      return;
    }
    _resetTimer?.cancel();
    setState(() => _copied = true);
    _resetTimer = Timer(const Duration(milliseconds: 1400), () {
      if (mounted) {
        setState(() => _copied = false);
      }
    });
  }

  @override
  Widget build(BuildContext context) {
    final ColorScheme scheme = Theme.of(context).colorScheme;
    return Container(
      key: widget.blockKey,
      width: double.infinity,
      margin: const EdgeInsets.symmetric(vertical: 6),
      decoration: BoxDecoration(
        color: scheme.surfaceContainerLowest,
        borderRadius: BorderRadius.circular(8),
        border: Border.all(color: Theme.of(context).dividerColor),
      ),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          Container(
            padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 4),
            decoration: BoxDecoration(
              color: scheme.surfaceContainerHigh,
              borderRadius: const BorderRadius.vertical(top: Radius.circular(7)),
            ),
            child: Row(
              children: <Widget>[
                Expanded(
                  child: Text(
                    widget.language,
                    key: const Key('md_code_lang_label'),
                    maxLines: 1,
                    overflow: TextOverflow.ellipsis,
                    style: Theme.of(context).textTheme.labelSmall?.copyWith(
                          fontFamily: 'monospace',
                          fontWeight: FontWeight.w700,
                        ),
                  ),
                ),
                TextButton.icon(
                  key: const Key('md_code_copy_btn'),
                  style: TextButton.styleFrom(
                    visualDensity: VisualDensity.compact,
                    padding: const EdgeInsets.symmetric(horizontal: 6),
                  ),
                  onPressed: _copy,
                  icon: Icon(
                    _copied ? Icons.check_outlined : Icons.copy_outlined,
                    size: 14,
                  ),
                  label: Text(_copied ? '已复制' : '复制'),
                ),
              ],
            ),
          ),
          SingleChildScrollView(
            scrollDirection: Axis.horizontal,
            physics: const ClampingScrollPhysics(),
            padding: const EdgeInsets.all(10),
            child: widget.selectable
                ? SelectableText(
                    widget.code,
                    style: const TextStyle(
                      fontFamily: 'monospace',
                      fontSize: 12.5,
                      height: 1.45,
                    ),
                  )
                : Text(
                    widget.code,
                    style: const TextStyle(
                      fontFamily: 'monospace',
                      fontSize: 12.5,
                      height: 1.45,
                    ),
                  ),
          ),
        ],
      ),
    );
  }
}
