import '../state/tool_path_format.dart';

/// Desktop-aligned tool step category (`BF-493` / `BF-630`: strict subagent,
/// terminal-first & MCP-aware classification aligned 1:1 with `turn-process-model.ts`).
enum TurnToolCategory {
  subagent,
  terminal,
  mcp,
  editFile,
  readFile,
  searchCode,
  listDir,
  browser,
  web,
  approval,
  compact,
  other,
}

class TurnToolClassification {
  const TurnToolClassification(this.category, this.badgeLabel);

  final TurnToolCategory category;
  final String badgeLabel;

  bool get isSubagent => category == TurnToolCategory.subagent;
}

final RegExp _strictSubagentToolNameRe = RegExp(
  r'\b(invoke_subagent|define_subagent|manage_subagents|spawn_agent|subagent|agent_call)\b',
  caseSensitive: false,
);
final RegExp _explicitTerminalToolRe = RegExp(
  r'(?:command_execution|exec_command|run_command|powershell|pwsh|terminal|命令|\b(?:command|exec|execute|shell|bash|zsh|cmd|term)\b)',
  caseSensitive: false,
);
final RegExp _explicitMcpToolRe = RegExp(
  r'(?:^mcp[_:\-/]|^botflow_[a-z0-9_]+$|\bcall_mcp_tool\b|\blist_resources\b|\bread_resource\b|\bmcp\b)',
  caseSensitive: false,
);
final RegExp _shellEnvAssignRe = RegExp(r'(?:^|\s)[A-Za-z_][A-Za-z0-9_]*=\S');
final RegExp _shellPureEnvLineRe = RegExp(r'^[A-Za-z_][A-Za-z0-9_]*=.*$');
final RegExp _shellOperatorOrVarRe = RegExp(
  r'(?:&&|\|\||\||;|2>&1|>>|<<|\$\(|\$\{|\$[A-Za-z0-9_!?@#*])',
);
final RegExp _shellCliLeadRe = RegExp(
  r'^(?:xcrun|git|python3?|node|pnpm|npm|flutter|dart|cmake|cargo|curl|ssh|scp|adb|xcodebuild|cd|mkdir|rm|cp|mv|cat|echo|sed|awk|find|kill|ps|lsof|wait|pwsh|powershell|base64)\b',
  caseSensitive: false,
);
final RegExp _shellHeredocOrPsRe = RegExp(
  r'''(?:@['"]|<<-?\s*['"]?[A-Za-z_]|^(?:Get|Set|Select|Invoke|New|Remove|Test|Out|Format|Where|ForEach|Write|Start|Stop)-[A-Za-z]+\b|\b(?:pwsh|powershell|base64)\b|\b(?:sh|bash|zsh)\s+-[cs]\b)''',
  caseSensitive: false,
);
final RegExp _explicitEditToolRe = RegExp(
  r'^(?:edit_file|write_file|apply_patch|file_change|replace_file_content|multi_replace_file_content)\b',
  caseSensitive: false,
);
final RegExp _explicitReadToolRe = RegExp(
  r'^(?:read_file|view_file|get-content)\b',
  caseSensitive: false,
);
final RegExp _filePrefixRe = RegExp(
  r'^(?:file|read_file|view_file|get-content|读取|查看文件|查看图像|查看图片)(?:\s*[:：]\s*|\s+)(.+)$',
  caseSensitive: false,
);
final RegExp _explicitSearchToolRe = RegExp(
  r'^(?:grep|grep_search|find_by_name|select-string)\b',
  caseSensitive: false,
);
final RegExp _explicitListDirToolRe = RegExp(
  r'^(?:list_dir|get-childitem)\b',
  caseSensitive: false,
);
final RegExp _explicitWebToolRe = RegExp(
  r'^(?:search_web|web_search|read_url_content|fetch)\b',
  caseSensitive: false,
);
final RegExp _whitespaceRunRe = RegExp(r'\s+');
final RegExp _rawJsonObjectPrefixRe = RegExp(r'^\{\s*"');
final RegExp _rawJsonArrayPrefixRe = RegExp(r'^\[\s*[\{"\d]');
final RegExp _rawShowingLinesPrefixRe = RegExp(
  r'^Showing lines\b',
  caseSensitive: false,
);
final RegExp _rawCommandExitedPrefixRe = RegExp(
  r'^Command exited\b',
  caseSensitive: false,
);
final RegExp _inlineRawOutputSuffixRe = RegExp(
  r'(?:\s*[:：]\s*)(?:\{\s*"|\[\s*[\{"\d]|Showing lines\b|Command exited\b).*$',
  caseSensitive: false,
);

/// Returns `true` ONLY when the tool name itself matches an explicit subagent tool
/// (`BF-493`: file paths/args containing `agent` never trigger subagent classification).
bool isSubagentToolStep(String rawToolName) {
  final String title = rawToolName.trim();
  if (title.isEmpty) {
    return false;
  }
  return _strictSubagentToolNameRe.hasMatch(title) || title.contains('子代理');
}

/// Returns `true` when [rawToolName] represents a terminal/shell command invocation
/// (explicit command tool name, multi-line shell script, shell env/pipe/variable syntax,
/// or leading CLI invocation). Checked BEFORE loose `ls`/`dir`/`grep` matching so shell
/// scripts are never misclassified as `[目录]` or `[搜索]` (`BF-630`).
bool isTerminalCommandStep(String rawToolName) {
  final String trimmed = rawToolName.trim();
  if (trimmed.isEmpty) {
    return false;
  }
  if (trimmed.contains('\n') || trimmed.contains('\r')) {
    return true;
  }
  if (_explicitTerminalToolRe.hasMatch(trimmed)) {
    return true;
  }
  if (_shellEnvAssignRe.hasMatch(trimmed) ||
      _shellOperatorOrVarRe.hasMatch(trimmed) ||
      _shellHeredocOrPsRe.hasMatch(trimmed) ||
      _shellCliLeadRe.hasMatch(trimmed)) {
    return true;
  }
  return false;
}

/// Classifies a tool step aligned 1:1 with Desktop `turn-process-model.ts` (`BF-493`/`BF-630` Rev3 §2.2):
/// 1) explicit subagent -> `[子代理]`
/// 2) explicit shell/exec/terminal or multi-line/pipeline/PowerShell/heredoc script -> `[终端]`
/// 3) MCP tools -> `[MCP]`
/// 4) explicit edit/read/search/listDir/web -> corresponding badge
/// 5) single-line loose heuristics (browser/web/approval/compact).
TurnToolClassification classifyToolStep(String rawToolName, {String detail = ''}) {
  final String trimmed = rawToolName.trim();
  final String nameLow = trimmed.toLowerCase();
  final String combinedLow = '$nameLow ${detail.toLowerCase()}';
  final bool isSingleLine = !trimmed.contains('\n') && !trimmed.contains('\r');
  final bool hasShellSyntax = !isSingleLine ||
      _shellEnvAssignRe.hasMatch(trimmed) ||
      _shellOperatorOrVarRe.hasMatch(trimmed) ||
      _shellHeredocOrPsRe.hasMatch(trimmed);

  if (isSubagentToolStep(trimmed)) {
    return const TurnToolClassification(TurnToolCategory.subagent, '子代理');
  }
  if (hasShellSyntax || _explicitTerminalToolRe.hasMatch(trimmed)) {
    return const TurnToolClassification(TurnToolCategory.terminal, '终端');
  }
  if (_explicitMcpToolRe.hasMatch(trimmed)) {
    return const TurnToolClassification(TurnToolCategory.mcp, 'MCP');
  }
  if (_explicitEditToolRe.hasMatch(trimmed)) {
    return const TurnToolClassification(TurnToolCategory.editFile, '编辑');
  }
  if (_explicitReadToolRe.hasMatch(trimmed) || _filePrefixRe.hasMatch(trimmed)) {
    return const TurnToolClassification(TurnToolCategory.readFile, '读取');
  }
  if (_explicitSearchToolRe.hasMatch(trimmed)) {
    return const TurnToolClassification(TurnToolCategory.searchCode, '搜索');
  }
  if (_explicitListDirToolRe.hasMatch(trimmed)) {
    return const TurnToolClassification(TurnToolCategory.listDir, '目录');
  }
  if (_explicitWebToolRe.hasMatch(trimmed)) {
    return const TurnToolClassification(TurnToolCategory.web, '网页');
  }
  if (_shellCliLeadRe.hasMatch(trimmed)) {
    return const TurnToolClassification(TurnToolCategory.terminal, '终端');
  }
  if (nameLow.contains('edit') ||
      nameLow.contains('write') ||
      nameLow.contains('patch') ||
      nameLow.contains('replace') ||
      nameLow.contains('编辑') ||
      nameLow.contains('修改文件') ||
      nameLow.contains('写入')) {
    return const TurnToolClassification(TurnToolCategory.editFile, '编辑');
  }
  if (nameLow.contains('read_file') ||
      nameLow.contains('view_file') ||
      RegExp(r'\bread\b').hasMatch(nameLow) ||
      nameLow.contains('读取') ||
      nameLow.contains('查看文件')) {
    return const TurnToolClassification(TurnToolCategory.readFile, '读取');
  }
  if (nameLow.contains('grep') ||
      nameLow.contains('find_by_name') ||
      nameLow.contains('search') ||
      nameLow.contains('搜索')) {
    return const TurnToolClassification(TurnToolCategory.searchCode, '搜索');
  }
  if (nameLow.contains('list_dir') ||
      RegExp(r'\b(ls|dir)\b').hasMatch(nameLow) ||
      nameLow.contains('列出')) {
    return const TurnToolClassification(TurnToolCategory.listDir, '目录');
  }
  if (nameLow.contains('browser') || nameLow.contains('chrome') || nameLow.contains('浏览器')) {
    return const TurnToolClassification(TurnToolCategory.browser, '浏览器');
  }
  if (nameLow.contains('search_web') ||
      nameLow.contains('web_search') ||
      nameLow.contains('http://') ||
      nameLow.contains('https://') ||
      nameLow.contains('fetch') ||
      nameLow.contains('网页')) {
    return const TurnToolClassification(TurnToolCategory.web, '网页');
  }
  if (nameLow.contains('approval') || nameLow.contains('permission') || nameLow.contains('批准')) {
    return const TurnToolClassification(TurnToolCategory.approval, '审批');
  }
  if (nameLow.contains('compact') || combinedLow.contains('压缩')) {
    return const TurnToolClassification(TurnToolCategory.compact, '压缩');
  }
  return const TurnToolClassification(TurnToolCategory.other, '');
}

/// Collapses all line breaks and repeated whitespace into a single clean line
/// capped at [maxChars] characters (`BF-630`: zero multi-line raw command dumps).
String sanitizeSingleLineText(String raw, {int maxChars = 60}) {
  final String collapsed = raw.replaceAll(_whitespaceRunRe, ' ').trim();
  if (collapsed.isEmpty) {
    return '';
  }
  if (maxChars <= 1 || collapsed.length <= maxChars) {
    return collapsed;
  }
  return '${collapsed.substring(0, maxChars - 1).trimRight()}…';
}

/// Returns `true` when [raw] starts with raw JSON or stdout/command-exit payload
/// (`BF-654` parity: never dump raw MCP JSON or stdout prefixes in expanded tool steps).
bool isRawToolStdoutOrJson(String raw) {
  final String trimmed = raw.trimLeft();
  if (trimmed.isEmpty) {
    return false;
  }
  return _rawJsonObjectPrefixRe.hasMatch(trimmed) ||
      _rawJsonArrayPrefixRe.hasMatch(trimmed) ||
      _rawShowingLinesPrefixRe.hasMatch(trimmed) ||
      _rawCommandExitedPrefixRe.hasMatch(trimmed);
}

/// Strips raw JSON/stdout suffixes from an expanded tool step summary, returning
/// `''` when the entire summary is raw JSON/stdout (`BF-654` parity).
String sanitizeToolStepSummary(String raw, {int maxChars = 48}) {
  final String trimmed = raw.trim();
  if (trimmed.isEmpty || isRawToolStdoutOrJson(trimmed)) {
    return '';
  }
  final String stripped = trimmed.replaceFirst(_inlineRawOutputSuffixRe, '').trim();
  if (stripped.isEmpty || isRawToolStdoutOrJson(stripped)) {
    return '';
  }
  return sanitizeSingleLineText(stripped, maxChars: maxChars);
}

/// Strips trailing `: {"...` / `: [...` / `: Showing lines...` / `: Command exited...`
/// raw stdout suffixes from an already-formatted step line (`BF-654` parity).
String stripRawToolOutputSuffix(String raw) {
  final String collapsed = raw.replaceAll(_whitespaceRunRe, ' ').trim();
  if (collapsed.isEmpty) {
    return '';
  }
  return collapsed.replaceFirst(_inlineRawOutputSuffixRe, '').trimRight();
}

/// Formats a tool step name into a concise single-line title (`<= maxChars`,
/// default 60, zero newlines). Multi-line shell scripts skip pure `VAR=...` / `#`
/// setup lines to surface the primary command line concisely.
String formatConciseToolStepTitle(String rawName, {int maxChars = 60}) {
  final String trimmed = rawName.trim();
  if (trimmed.isEmpty) {
    return 'tool';
  }
  if (!trimmed.contains('\n') && !trimmed.contains('\r')) {
    final String withoutRawSuffix =
        trimmed.replaceFirst(_inlineRawOutputSuffixRe, '').trim();
    final String effective = withoutRawSuffix.isEmpty ? trimmed : withoutRawSuffix;
    final String pathFormatted = formatToolStepDisplayName(effective);
    return sanitizeSingleLineText(pathFormatted, maxChars: maxChars);
  }
  final List<String> lines = trimmed
      .split(RegExp(r'\r?\n'))
      .map((String l) => l.trim())
      .where((String l) => l.isNotEmpty && !l.startsWith('#'))
      .toList(growable: false);
  if (lines.isEmpty) {
    return sanitizeSingleLineText(trimmed, maxChars: maxChars);
  }
  String primary = lines.first;
  for (final String line in lines) {
    if (!_shellPureEnvLineRe.hasMatch(line)) {
      primary = line;
      break;
    }
  }
  final String clean = sanitizeSingleLineText(primary, maxChars: maxChars);
  return clean.isEmpty ? '执行命令' : clean;
}

/// Suppresses duplicate tool step summary when [conciseSummary] merely repeats
/// [displayName] (preventing `BF-630` double-echo lines in expanded timelines).
String dedupeToolStepSummary(String displayName, String conciseSummary) {
  final String s = conciseSummary.trim();
  if (s.isEmpty) return '';
  final String n = displayName.trim().toLowerCase();
  final String lowS = s.toLowerCase();
  final String normN = n.replaceAll('…', '').trim();
  final String normS = lowS.replaceAll('…', '').trim();
  if (normS.isEmpty) return '';
  if (normN == normS || normN.contains(normS) || normS.contains(normN)) {
    return '';
  }
  return s;
}

/// Formats a single-line compact tool step label (`<= maxChars` title, deduplicated
/// summary, zero newlines/heredocs/JSON dumps) for expanded streaming & timeline rows.
String formatCompactToolStepLine({
  required String name,
  required String status,
  String detail = '',
  int maxChars = 48,
}) {
  final String rawName = name.trim().isNotEmpty ? name.trim() : 'tool';
  final String effectiveStatus = status.trim().isNotEmpty ? status.trim() : 'done';
  final TurnToolClassification cls = classifyToolStep(rawName, detail: detail);
  final String displayName = formatConciseToolStepTitle(rawName, maxChars: maxChars);
  final String rawConciseSummary = sanitizeToolStepSummary(detail, maxChars: maxChars);
  final String conciseSummary = dedupeToolStepSummary(displayName, rawConciseSummary);
  final String core = conciseSummary.isEmpty
      ? '$displayName ($effectiveStatus)'
      : '$displayName ($effectiveStatus): $conciseSummary';
  return cls.badgeLabel.isNotEmpty ? '[${cls.badgeLabel}] $core' : core;
}

/// Rev3 §2.2 alias for single-line tool command summary extraction (`<= 48` chars).
String summarizeToolCommandLine(String rawCommand, {int maxChars = 48}) =>
    formatConciseToolStepTitle(rawCommand, maxChars: maxChars);

/// Desktop-aligned concise action phrase for live status headers (`正在处理 · Xs · <动作摘要>`).
String conciseActionSummaryForCategory(
  TurnToolCategory category, {
  String fallbackTitle = '',
}) {
  switch (category) {
    case TurnToolCategory.terminal:
      return '执行终端命令';
    case TurnToolCategory.mcp:
      return '调用 MCP 工具';
    case TurnToolCategory.readFile:
      return '读取文件';
    case TurnToolCategory.editFile:
      return '编辑文件';
    case TurnToolCategory.searchCode:
      return '搜索代码';
    case TurnToolCategory.listDir:
      return '列出目录';
    case TurnToolCategory.subagent:
      return '子代理处理';
    case TurnToolCategory.browser:
      return '操作浏览器';
    case TurnToolCategory.web:
      return '检索网页';
    case TurnToolCategory.approval:
      return '等待审批';
    case TurnToolCategory.compact:
      return '压缩上下文';
    case TurnToolCategory.other:
      final String concise = formatConciseToolStepTitle(fallbackTitle, maxChars: 24);
      return (concise.isEmpty || concise == 'tool') ? '执行工具' : concise;
  }
}
