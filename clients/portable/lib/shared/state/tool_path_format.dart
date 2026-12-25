final RegExp _toolFilePrefixRe = RegExp(
  r'^(?:file|read_file|view_file|get-content|读取|查看文件|查看图像|查看图片)(?:\s*[:：]\s*|\s+)(.+)$',
  caseSensitive: false,
);
final RegExp _toolUnixHomeRe = RegExp(r'^/?(?:Users|home)/[^/]+(?:/(.*))?$');
final RegExp _toolWinHomeRe =
    RegExp(r'^[A-Za-z]:/Users/[^/]+(?:/(.*))?$', caseSensitive: false);
final RegExp _toolAdjContainerRe = RegExp(
  r'^(?:projects|repos|worktrees|workspace|workspaces)$',
  caseSensitive: false,
);

/// Formats file-prefixed tool step titles (e.g. `File /Users/example/shot.png`)
/// into clean compact paths (`~/.gemini/.../shot.png`), leaving non-file titles unchanged.
String formatToolStepDisplayName(String rawName) {
  final String trimmed = rawName.trim();
  if (trimmed.isEmpty) {
    return trimmed;
  }
  final RegExpMatch? m = _toolFilePrefixRe.firstMatch(trimmed);
  final bool bareDotDot = !trimmed.contains(RegExp(r'\s')) &&
      RegExp(r'^(?:\.\.?[\\/])+').hasMatch(trimmed);
  if (m == null && !bareDotDot) {
    return trimmed;
  }
  String rawPath = (m != null ? (m.group(1) ?? '') : trimmed).trim();
  if (rawPath.isEmpty) {
    return trimmed;
  }
  rawPath = rawPath.replaceAll('\\', '/');
  final bool hadDotDot = RegExp(r'^(?:\.\./)+').hasMatch(rawPath);
  final String stripped = rawPath.replaceFirst(RegExp(r'^(?:\.\.?/)+'), '');
  if (stripped.isEmpty) {
    return trimmed;
  }
  final RegExpMatch? homeMatch =
      _toolUnixHomeRe.firstMatch(stripped) ?? _toolWinHomeRe.firstMatch(stripped);
  if (homeMatch != null) {
    final String rest = (homeMatch.group(1) ?? '').trim();
    final List<String> segs =
        rest.split('/').where((String s) => s.isNotEmpty).toList();
    if (segs.isEmpty) {
      return '~';
    }
    final String full = '~/${segs.join('/')}';
    if (full.length <= 48 && segs.length <= 3) {
      return full;
    }
    return segs.length >= 3 ? '~/${segs.first}/.../${segs.last}' : full;
  }
  List<String> segs =
      stripped.split('/').where((String s) => s.isNotEmpty).toList();
  if (hadDotDot && segs.length >= 3 && _toolAdjContainerRe.hasMatch(segs.first)) {
    segs = segs.sublist(1);
  }
  if (segs.isEmpty) {
    return stripped;
  }
  final String joined = segs.join('/');
  if (hadDotDot) {
    if (joined.length <= 48 && segs.length <= 4) {
      return joined;
    }
    if (segs.length >= 5) {
      final String tail3 =
          '${segs.first}/.../${segs.sublist(segs.length - 3).join('/')}';
      if (tail3.length <= 48) {
        return tail3;
      }
    }
    if (segs.length >= 4) {
      final String tail2 =
          '${segs.first}/.../${segs.sublist(segs.length - 2).join('/')}';
      if (tail2.length <= 48) {
        return tail2;
      }
    }
    return segs.length >= 3 ? '${segs.first}/.../${segs.last}' : joined;
  }
  return stripped.startsWith('/') ? '/$joined' : joined;
}
