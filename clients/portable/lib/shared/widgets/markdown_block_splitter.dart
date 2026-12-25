/// Top-level Markdown block splitter aligned 1:1 with Desktop
/// `clients/desktop/ui/src/view/common/markdown-block-helpers.ts` (`P-3` / `BF-623`).
///
/// Splits a normalized (`\n`-only) Markdown document at safe top-level blank-line
/// boundaries outside fenced code blocks, preserving loose lists, multi-line
/// blockquotes, indented continuations, and reference link definitions.
///
/// This enables O(1) block-level LRU AST caching for all settled prefix blocks
/// while only incrementally re-parsing the small active trailing block during streaming.

final RegExp _refLinkDefRe = RegExp(r'(?:^|\n)[ \t]{0,3}\[[^\]\n]+\]:[ \t]*\S');
final RegExp _fenceOpenRe = RegExp(r'^[ ]{0,3}(`{3,}|~{3,})');
final RegExp _listItemRe = RegExp(r'^[ ]{0,3}(?:[-*+]|\d+[.)])[ \t]');
final RegExp _blockquoteRe = RegExp(r'^[ ]{0,3}>');
final RegExp _indentedLineRe = RegExp(r'^(?:\t| {4})');

enum _PrevLineKind { none, list, quote, other }

/// Splits [normalized] Markdown into top-level blocks.
///
/// All elements before the last (`blocks[0 .. length - 2]`) are closed/settled
/// blocks whose raw text is immutable as tokens append to the tail; the final
/// element (`blocks.last`) is the active trailing block.
List<String> splitMarkdownBlocks(String normalized) {
  if (normalized.isEmpty) {
    return const <String>[];
  }
  if (!normalized.contains('\n\n') || _refLinkDefRe.hasMatch(normalized)) {
    return <String>[normalized];
  }

  final List<String> blocks = <String>[];
  bool inFence = false;
  String fenceChar = '';
  int fenceLen = 0;
  _PrevLineKind prevKind = _PrevLineKind.none;
  bool sawBlank = false;
  int candidateBoundary = 0;
  int blockStart = 0;

  int pos = 0;
  final int total = normalized.length;
  while (pos < total) {
    final int nlIdx = normalized.indexOf('\n', pos);
    final int lineEnd = nlIdx == -1 ? total : nlIdx;
    final String rawLine = normalized.substring(pos, lineEnd);
    final int nextPos = nlIdx == -1 ? total : nlIdx + 1;

    if (inFence) {
      final RegExpMatch? m = _fenceOpenRe.firstMatch(rawLine);
      if (m != null) {
        final String marker = m.group(1)!;
        if (marker[0] == fenceChar &&
            marker.length >= fenceLen &&
            rawLine.substring(m.end).trim().isEmpty) {
          inFence = false;
          fenceChar = '';
          fenceLen = 0;
        }
      }
      prevKind = _PrevLineKind.other;
      sawBlank = false;
      pos = nextPos;
      continue;
    }

    if (rawLine.trim().isEmpty) {
      if (prevKind != _PrevLineKind.none) {
        sawBlank = true;
        candidateBoundary = nextPos;
      }
      pos = nextPos;
      continue;
    }

    if (sawBlank && candidateBoundary > blockStart) {
      final bool isIndented = _indentedLineRe.hasMatch(rawLine);
      final bool isQuoteCont =
          prevKind == _PrevLineKind.quote && _blockquoteRe.hasMatch(rawLine);
      final bool isListCont =
          prevKind == _PrevLineKind.list && _listItemRe.hasMatch(rawLine);
      if (!isIndented && !isQuoteCont && !isListCont) {
        final String closed =
            normalized.substring(blockStart, candidateBoundary).trim();
        if (closed.isNotEmpty) {
          blocks.add(closed);
        }
        blockStart = candidateBoundary;
      }
      sawBlank = false;
    }

    final RegExpMatch? fenceMatch = _fenceOpenRe.firstMatch(rawLine);
    if (fenceMatch != null) {
      final String marker = fenceMatch.group(1)!;
      inFence = true;
      fenceChar = marker[0];
      fenceLen = marker.length;
      prevKind = _PrevLineKind.other;
    } else if (_blockquoteRe.hasMatch(rawLine)) {
      prevKind = _PrevLineKind.quote;
    } else if (_listItemRe.hasMatch(rawLine)) {
      prevKind = _PrevLineKind.list;
    } else {
      prevKind = _PrevLineKind.other;
    }

    pos = nextPos;
  }

  final String tail = normalized.substring(blockStart).trim();
  if (tail.isNotEmpty) {
    blocks.add(tail);
  }
  return blocks.isEmpty ? <String>[normalized] : blocks;
}
