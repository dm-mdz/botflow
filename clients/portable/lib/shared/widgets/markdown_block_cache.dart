import 'package:markdown/markdown.dart' as md;

import 'markdown_block_splitter.dart';

export 'markdown_block_splitter.dart' show splitMarkdownBlocks;

/// Bounded block-level LRU AST cache (`BF-630` / `P-3`, aligned 1:1 with Desktop
/// `markdown-blocks.ts` & `BF-ARCH-05` split plan):
/// - Settled prefix blocks hit O(1) bounded LRU (`<= 128` entries, `<= 16 KiB` each).
/// - Active trailing streaming block parses uncached so token deltas never evict
///   settled prefix blocks or bloat memory beyond BF-648 `<= 154 MiB` bounds.
abstract final class MarkdownBlockCache {
  static const int maxAstCacheEntries = 128;
  static const int maxAstCacheChars = 16384;

  static final Map<String, List<md.Node>> _astLruCache =
      <String, List<md.Node>>{};
  static int _blockParseCounter = 0;

  static int get debugAstCacheLength => _astLruCache.length;

  static int get debugBlockParseCount => _blockParseCounter;

  static void clearAstCache() {
    _astLruCache.clear();
    _blockParseCounter = 0;
  }

  /// Parses a single top-level Markdown block, hitting/updating the bounded LRU
  /// only when [cacheable] is `true` and [blockSource] fits within [maxAstCacheChars].
  static List<md.Node> parseBlockNodes(
    String blockSource, {
    required bool cacheable,
  }) {
    final bool canCache = cacheable && blockSource.length <= maxAstCacheChars;
    if (canCache) {
      final List<md.Node>? hit = _astLruCache.remove(blockSource);
      if (hit != null) {
        _astLruCache[blockSource] = hit;
        return hit;
      }
    }
    _blockParseCounter += 1;
    final md.Document doc = md.Document(
      extensionSet: md.ExtensionSet.gitHubFlavored,
      encodeHtml: false,
    );
    final List<md.Node> parsed = doc.parseLines(blockSource.split('\n'));
    if (canCache) {
      _astLruCache[blockSource] = parsed;
      while (_astLruCache.length > maxAstCacheEntries) {
        _astLruCache.remove(_astLruCache.keys.first);
      }
    }
    return parsed;
  }

  /// Parses [normalized] Markdown using block-level LRU caching for all settled
  /// prefix blocks; when [streaming] is `true`, only the trailing active block
  /// is parsed uncached. Finalized docs (`streaming == false`) also hit the
  /// bounded LRU directly so repeated builds return identical cached AST lists in O(1).
  static List<md.Node> parseCachedNodes(
    String normalized, {
    bool streaming = false,
  }) {
    if (!streaming && normalized.length <= maxAstCacheChars) {
      final List<md.Node>? docHit = _astLruCache.remove(normalized);
      if (docHit != null) {
        _astLruCache[normalized] = docHit;
        return docHit;
      }
    }
    final List<String> blocks = splitMarkdownBlocks(normalized);
    if (blocks.isEmpty) {
      return const <md.Node>[];
    }
    if (blocks.length == 1) {
      return parseBlockNodes(blocks.first, cacheable: !streaming);
    }
    final List<md.Node> allNodes = <md.Node>[];
    final int lastIdx = blocks.length - 1;
    for (int i = 0; i < blocks.length; i += 1) {
      final bool isSettled = !streaming || i < lastIdx;
      allNodes.addAll(parseBlockNodes(blocks[i], cacheable: isSettled));
    }
    final List<md.Node> result = List<md.Node>.unmodifiable(allNodes);
    if (!streaming && normalized.length <= maxAstCacheChars) {
      _astLruCache[normalized] = result;
      while (_astLruCache.length > maxAstCacheEntries) {
        _astLruCache.remove(_astLruCache.keys.first);
      }
    }
    return result;
  }
}
