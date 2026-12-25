/// Strips residual Emoji codepoints from upstream preview / error text (`BF-704`)
/// while preserving valid CJK, ASCII, numbers, and standard punctuation.
final RegExp _kLeadingWarningRe = RegExp(r'^\s*(?:\u26A0\uFE0F?|\u2757)\s*');
final RegExp _kEmojiCodepointsRe = RegExp(
  r'[\u2600-\u27BF\uFE0F\u200D]|[\uD83C-\uDBFF][\uDC00-\uDFFF]',
);
final RegExp _kMultiSpaceRe = RegExp(r'\s+');

/// Strips residual Emoji from UI text (error tooltips, status banners, previews).
String sanitizeUiTextEmoji(String raw) {
  if (raw.isEmpty) return '';
  return raw
      .replaceAll(_kEmojiCodepointsRe, ' ')
      .replaceAll(_kMultiSpaceRe, ' ')
      .trim();
}

/// Sanitizes Bot list preview text, detecting leading warning Emoji (`⚠️` / `❗`)
/// so the UI can replace it with linear `BfLinearIcon(BfIconKind.alertCircle)`.
({String text, bool hasWarningPrefix}) sanitizeBotPreviewText(String raw) {
  if (raw.isEmpty) {
    return (text: '', hasWarningPrefix: false);
  }
  final bool hasWarn = _kLeadingWarningRe.hasMatch(raw);
  final String withoutLead =
      hasWarn ? raw.replaceFirst(_kLeadingWarningRe, '') : raw;
  return (
    text: sanitizeUiTextEmoji(withoutLead),
    hasWarningPrefix: hasWarn,
  );
}
