// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../state/chat_models.dart';
import '../state/system_notice_prefs_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'markdown_message_view.dart';
import 'plush_avatar.dart';
import 'system_mascot.dart';

enum NoticeStatusTone { info, success, warning, danger, muted }

class LocalizedNoticeStatus {
  const LocalizedNoticeStatus(this.label, this.tone);
  final String label;
  final NoticeStatusTone tone;
}

class BatchReviewTaskItem {
  BatchReviewTaskItem({
    required this.taskId, required this.botId, required this.title,
    required this.status, required this.detail,
  });
  final int taskId; final int botId; final String title; final String status; String detail;
}

class ParsedBatchReviewNotice {
  const ParsedBatchReviewNotice({
    required this.batchId, required this.doneCount, required this.totalCount,
    required this.statusNote, required this.items, required this.truncated,
  });
  final int batchId; final int doneCount; final int totalCount; final String statusNote;
  final List<BatchReviewTaskItem> items; final bool truncated;
}

final RegExp _batchHdrRe = RegExp(
  r'^\[批次提审汇总\s*#(\d+)\]\s*进度\s*(\d+)\s*\/\s*(\d+)(?:[（(]([^）)]+)[）)])?\s*$',
);
final RegExp _taskLineRe =
    RegExp(r'^-\s*#(\d+)\s+\[bot=(\d+)\]\s*(.+?)\s*\(([^)]+)\)\s*[:：]\s*(.*)$');
final RegExp _mdLinkRe = RegExp(r'\[([^\]]+)\]\([^)]+\)');
final RegExp _absPathRe = RegExp(r'(?:[A-Za-z]:\\|\/)(?:[^\s\/\\]+[\/\\])+([^\s\/\\]+)');
final RegExp _criticalNoticeContentRe = RegExp(
  r'boot_resume_breaker|暂停自动恢复|防死循环|熔断|人工审批|人工决策|待审批|决策审批|严重报错|致命错误|\[FATAL\]|\[ERROR\]',
  caseSensitive: false,
);

const Set<String> _kCriticalCardKinds = <String>{
  'approval',
  'decision',
  'task_decision',
  'takeover',
  'breaker',
  'error',
  'auth_required',
};

/// Golden cross-client safety classifier (`BF-721`): critical errors,
/// boot-resume breaker notices (`card_json.reason == 'boot_resume_breaker'`),
/// and protected `card_json.kind` / `msg_kind` cards MUST NEVER be hidden in `'hide'` mode.
bool isCriticalSystemNotice(ChatMessage msg) {
  final String cardReason = msg.cardReason.trim().toLowerCase();
  if (cardReason == 'boot_resume_breaker' || cardReason.contains('breaker')) {
    return true;
  }
  if (msg.abortReason.trim().isNotEmpty) {
    return true;
  }
  final String ms = msg.msgStatus.trim().toLowerCase();
  if (ms == 'error' || ms == 'aborted' || ms == 'interrupted' || ms == 'failed') {
    return true;
  }
  if ((msg.status ?? '').trim().toUpperCase() == 'FAILED') {
    return true;
  }
  final String mk = msg.msgKind.trim().toLowerCase();
  final String ck = msg.cardKind.trim().toLowerCase();
  if (_kCriticalCardKinds.contains(mk) || _kCriticalCardKinds.contains(ck)) {
    return true;
  }
  return _criticalNoticeContentRe.hasMatch(msg.content);
}

/// True ONLY for ordinary system notices that may be hidden in `'hide'` mode.
bool isHideableOrdinarySystemNotice(ChatMessage msg) =>
    msg.isSystemMessage && !isCriticalSystemNotice(msg);

/// Builds a concise 1-line summary for collapsed `SystemNoticeCard` bars (`BF-721`).
String buildSystemNoticeCollapsedLine(
  ChatMessage msg,
  ParsedBatchReviewNotice? batch,
) {
  if (batch != null) {
    final String note = batch.statusNote.isNotEmpty ? ' · ${batch.statusNote}' : '';
    return '批次提审汇总 · 进度 ${batch.doneCount}/${batch.totalCount}$note';
  }
  final String summary = buildNoticePlainSummary(msg.content, maxChars: 84);
  return summary.isNotEmpty ? summary : '系统通知';
}

/// Localizes raw task enum status into natural Chinese label + tone (never leaks uppercase English).
LocalizedNoticeStatus localizeNoticeTaskStatus(String rawStatus) => switch (rawStatus.trim().toUpperCase()) {
      'REVIEW' || 'IN_REVIEW' => const LocalizedNoticeStatus('待验收', NoticeStatusTone.warning),
      'ACCEPTED' || 'DONE' || 'COMPLETED' || 'PASSED' => const LocalizedNoticeStatus('已通过', NoticeStatusTone.success),
      'REJECTED' || 'FAILED' => const LocalizedNoticeStatus('已驳回', NoticeStatusTone.danger),
      'TODO' || 'OPEN' || 'PENDING' => const LocalizedNoticeStatus('待处理', NoticeStatusTone.muted),
      'IN_PROGRESS' || 'RUNNING' || 'WORKING' => const LocalizedNoticeStatus('进行中', NoticeStatusTone.info),
      'BLOCKED' => const LocalizedNoticeStatus('已阻塞', NoticeStatusTone.danger),
      'CANCELLED' || 'ABORTED' => const LocalizedNoticeStatus('已取消', NoticeStatusTone.muted),
      _ => const LocalizedNoticeStatus('已更新', NoticeStatusTone.muted),
    };

/// Strips Markdown syntax and long absolute paths into a concise 1-2 line plain summary.
String buildNoticePlainSummary(String detail, {int maxChars = 140}) {
  String s = detail.replaceAll('```', ' ');
  s = s.replaceAllMapped(_mdLinkRe, (Match m) => m.group(1) ?? '');
  s = s.replaceAllMapped(_absPathRe, (Match m) => m.group(1) ?? '');
  s = s.replaceAll(RegExp(r'^[ \t]*#{1,6}\s+', multiLine: true), '');
  s = s.replaceAll(RegExp(r'^[ \t]*[-*+]\s+', multiLine: true), '');
  s = s.replaceAll(RegExp(r'[*_`~]+'), '');
  s = s.replaceAll(RegExp(r'\s+'), ' ').trim();
  return s.length <= maxChars ? s : '${s.substring(0, maxChars).trimRight()}…';
}

/// Resolves Bot display name for system notices; falls back to `协作成员` (never exposes `Bot #99999`).
String resolveSystemNoticeBotName(int botId, String? Function(int id) lookupName) {
  final String? found = lookupName(botId)?.trim();
  return (found != null && found.isNotEmpty) ? found : '协作成员';
}

/// Parses `[批次提审汇总 #N]` structured system notices (1:1 aligned with Desktop `system-notice-parser.ts`).
ParsedBatchReviewNotice? parseBatchReviewNotice(String content) {
  final String raw = content.trim();
  if (!raw.startsWith('[批次提审汇总')) return null;
  final List<String> lines = raw.split(RegExp(r'\r?\n'));
  final RegExpMatch? hdr = _batchHdrRe.firstMatch(lines.first.trim());
  if (hdr == null) return null;
  final List<BatchReviewTaskItem> items = <BatchReviewTaskItem>[];
  bool truncated = false;
  BatchReviewTaskItem? current;
  for (int i = 1; i < lines.length; i += 1) {
    final String line = lines[i];
    final String trimmed = line.trim();
    if (trimmed == '...(已截断)' || trimmed == '…(已截断)') { truncated = true; continue; }
    final RegExpMatch? m = _taskLineRe.firstMatch(line);
    if (m != null) {
      current = BatchReviewTaskItem(
        taskId: int.tryParse(m.group(1) ?? '') ?? 0, botId: int.tryParse(m.group(2) ?? '') ?? 0,
        title: (m.group(3) ?? '').trim(), status: (m.group(4) ?? '').trim(), detail: (m.group(5) ?? '').trim(),
      );
      items.add(current);
    } else if (current != null && trimmed.isNotEmpty) {
      current.detail = current.detail.isNotEmpty ? '${current.detail}\n$line' : trimmed;
    }
  }
  return ParsedBatchReviewNotice(
    batchId: int.tryParse(hdr.group(1) ?? '') ?? 0, doneCount: int.tryParse(hdr.group(2) ?? '') ?? 0,
    totalCount: int.tryParse(hdr.group(3) ?? '') ?? 0, statusNote: (hdr.group(4) ?? '').trim(),
    items: items, truncated: truncated,
  );
}

/// Refined system notice card (`BF-567`): orange cloud mascot, zero raw `#id`,
/// localized Chinese status pills, 2-line plain summary & expandable Markdown details.
class SystemNoticeCard extends StatefulWidget {
  const SystemNoticeCard({
    super.key,
    required this.message,
    required this.lookupBotName,
    this.timeLabel = '',
    this.highlighted = false,
    this.displayMode = SystemNoticeDisplayMode.expand,
    this.onLongPress,
    this.onSecondaryTapUp,
  });
  final ChatMessage message;
  final String? Function(int botId) lookupBotName;
  final String timeLabel;
  final bool highlighted;
  final SystemNoticeDisplayMode displayMode;
  final VoidCallback? onLongPress;
  final GestureTapUpCallback? onSecondaryTapUp;

  @override
  State<SystemNoticeCard> createState() => _SystemNoticeCardState();
}

class _SystemNoticeCardState extends State<SystemNoticeCard> {
  final Set<int> _expandedTaskIds = <int>{};
  bool _manualExpanded = false;

  @override
  void didUpdateWidget(covariant SystemNoticeCard oldWidget) {
    super.didUpdateWidget(oldWidget);
    if (oldWidget.displayMode != widget.displayMode &&
        widget.displayMode != SystemNoticeDisplayMode.collapse) {
      _manualExpanded = false;
    } else if (oldWidget.message.clientMsgId != widget.message.clientMsgId) {
      _manualExpanded = false;
    }
  }

  Color _toneColor(NoticeStatusTone tone, bool isDark) => switch (tone) {
        NoticeStatusTone.info => BfPalette.sky,
        NoticeStatusTone.success => BfPalette.emeraldBright,
        NoticeStatusTone.warning => BfPalette.amber,
        NoticeStatusTone.danger => BfPalette.rose,
        NoticeStatusTone.muted => BfPalette.textSecondary(isDark),
      };

  @override
  Widget build(BuildContext context) {
    final bool critical = isCriticalSystemNotice(widget.message);
    final SystemNoticeDisplayMode effectiveMode =
        critical ? SystemNoticeDisplayMode.expand : widget.displayMode;
    if (effectiveMode == SystemNoticeDisplayMode.hide) {
      return const SizedBox.shrink();
    }
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final ParsedBatchReviewNotice? batch = parseBatchReviewNotice(widget.message.content);
    if (effectiveMode == SystemNoticeDisplayMode.collapse && !_manualExpanded) {
      return GestureDetector(
        behavior: HitTestBehavior.opaque,
        onTap: () => setState(() => _manualExpanded = true),
        onLongPress: widget.onLongPress,
        onSecondaryTapUp: widget.onSecondaryTapUp,
        child: Container(
          key: Key('system_notice_collapsed_${widget.message.clientMsgId}'),
          margin: const EdgeInsets.only(bottom: 8),
          padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 7),
          decoration: BoxDecoration(
            color: widget.highlighted
                ? BfPalette.sky.withValues(alpha: isDark ? 0.16 : 0.12)
                : BfPalette.card(isDark),
            borderRadius: BorderRadius.circular(10),
            border: Border.all(
              color: widget.highlighted ? BfPalette.sky : BfPalette.border(isDark),
            ),
          ),
          child: Row(
            children: <Widget>[
              PlushAvatar(
                accentColor: systemMascotColor,
                label: 'BotFlow 系统',
                avatarJson: systemMascotAvatarJson(),
                size: 18,
                showStatus: false,
              ),
              const SizedBox(width: 7),
              Container(
                padding: const EdgeInsets.symmetric(horizontal: 6, vertical: 1.5),
                decoration: BoxDecoration(
                  color: BfPalette.brandOrange.withValues(alpha: isDark ? 0.20 : 0.12),
                  borderRadius: BorderRadius.circular(999),
                ),
                child: const Text(
                  '系统通知',
                  style: TextStyle(
                    fontSize: 10,
                    fontWeight: FontWeight.w600,
                    color: BfPalette.brandOrange,
                  ),
                ),
              ),
              const SizedBox(width: 7),
              Expanded(
                child: Text(
                  buildSystemNoticeCollapsedLine(widget.message, batch),
                  maxLines: 1,
                  overflow: TextOverflow.ellipsis,
                  style: TextStyle(fontSize: 12, color: secondaryFg),
                ),
              ),
              if (widget.timeLabel.isNotEmpty) ...<Widget>[
                const SizedBox(width: 6),
                Text(
                  widget.timeLabel,
                  style: TextStyle(fontSize: 10.5, color: secondaryFg),
                ),
              ],
              const SizedBox(width: 4),
              BfLinearIcon(BfIconKind.chevronDown, size: 13, color: secondaryFg),
            ],
          ),
        ),
      );
    }
    final String sender = widget.message.senderName.isNotEmpty ? widget.message.senderName : 'BotFlow 系统';
    return GestureDetector(
      behavior: HitTestBehavior.opaque,
      onLongPress: widget.onLongPress,
      onSecondaryTapUp: widget.onSecondaryTapUp,
      child: Container(
        key: Key('system_notice_card_${widget.message.clientMsgId}'),
        margin: const EdgeInsets.only(bottom: 14), padding: const EdgeInsets.all(12),
        decoration: BoxDecoration(
          color: widget.highlighted ? BfPalette.sky.withValues(alpha: isDark ? 0.16 : 0.12) : BfPalette.card(isDark),
          borderRadius: BorderRadius.circular(14),
          border: Border.all(color: widget.highlighted ? BfPalette.sky : BfPalette.border(isDark)),
        ),
        child: Column(crossAxisAlignment: CrossAxisAlignment.start, children: <Widget>[
          Row(children: <Widget>[
            PlushAvatar(
              key: Key('system_mascot_avatar_${widget.message.clientMsgId}'),
              accentColor: systemMascotColor, label: 'BotFlow 系统', avatarJson: systemMascotAvatarJson(), size: 24, showStatus: false,
            ),
            const SizedBox(width: 8),
            Text(sender, style: TextStyle(fontSize: 12.5, fontWeight: FontWeight.w700, color: primaryFg)),
            if (widget.timeLabel.isNotEmpty) ...<Widget>[const SizedBox(width: 6), Text(widget.timeLabel, style: TextStyle(fontSize: 10.5, color: secondaryFg))],
            if (batch != null) ...<Widget>[
              const SizedBox(width: 8),
              Flexible(
                child: Align(
                  alignment: Alignment.centerRight,
                  child: Container(
                    key: const Key('system_notice_batch_badge'),
                    padding: const EdgeInsets.symmetric(horizontal: 8, vertical: 2),
                    decoration: BoxDecoration(color: BfPalette.brandOrange.withValues(alpha: isDark ? 0.20 : 0.12), borderRadius: BorderRadius.circular(999)),
                    child: Text(
                      '批次提审汇总 · 进度 ${batch.doneCount}/${batch.totalCount}${batch.statusNote.isNotEmpty ? ' · ${batch.statusNote}' : ''}',
                      maxLines: 1,
                      overflow: TextOverflow.ellipsis,
                      style: const TextStyle(fontSize: 10.5, fontWeight: FontWeight.w600, color: BfPalette.brandOrange),
                    ),
                  ),
                ),
              ),
            ] else if (effectiveMode == SystemNoticeDisplayMode.collapse && _manualExpanded)
              const Spacer(),
            if (effectiveMode == SystemNoticeDisplayMode.collapse && _manualExpanded) ...<Widget>[
              const SizedBox(width: 6),
              GestureDetector(
                key: Key('system_notice_collapse_btn_${widget.message.clientMsgId}'),
                onTap: () => setState(() => _manualExpanded = false),
                child: const Padding(
                  padding: EdgeInsets.symmetric(horizontal: 4, vertical: 2),
                  child: Text(
                    '收起',
                    style: TextStyle(
                      fontSize: 11,
                      fontWeight: FontWeight.w600,
                      color: BfPalette.sky,
                    ),
                  ),
                ),
              ),
            ],
          ]),
          const SizedBox(height: 8),
          if (batch == null) MarkdownMessageView(data: widget.message.content, selectable: false)
          else ...<Widget>[
            for (final BatchReviewTaskItem item in batch.items) _buildTaskItem(item, isDark, primaryFg, secondaryFg),
            if (batch.truncated) Text('更多条目已省略', style: TextStyle(fontSize: 11, color: secondaryFg)),
          ],
        ]),
      ),
    );
  }

  Widget _buildTaskItem(BatchReviewTaskItem item, bool isDark, Color primaryFg, Color secondaryFg) {
    final LocalizedNoticeStatus st = localizeNoticeTaskStatus(item.status);
    final Color stColor = _toneColor(st.tone, isDark);
    final bool expanded = _expandedTaskIds.contains(item.taskId);
    final String botName = resolveSystemNoticeBotName(item.botId, widget.lookupBotName);
    return Container(
      key: Key('system_notice_task_${item.taskId}'),
      margin: const EdgeInsets.only(bottom: 8),
      padding: const EdgeInsets.all(10),
      decoration: BoxDecoration(
        color: BfPalette.cardElevated(isDark), borderRadius: BorderRadius.circular(10),
        border: Border.all(color: BfPalette.border(isDark)),
      ),
      child: Column(crossAxisAlignment: CrossAxisAlignment.start, children: <Widget>[
        Row(children: <Widget>[
          Expanded(child: Text(item.title, maxLines: 1, overflow: TextOverflow.ellipsis,
              style: TextStyle(fontSize: 12.5, fontWeight: FontWeight.w600, color: primaryFg))),
          const SizedBox(width: 6),
          Text(botName, style: TextStyle(fontSize: 11, color: secondaryFg)),
          const SizedBox(width: 6),
          Container(
            key: Key('system_notice_task_status_${item.taskId}'),
            padding: const EdgeInsets.symmetric(horizontal: 6, vertical: 1.5),
            decoration: BoxDecoration(color: stColor.withValues(alpha: isDark ? 0.22 : 0.14), borderRadius: BorderRadius.circular(999)),
            child: Text(st.label, style: TextStyle(fontSize: 10.5, fontWeight: FontWeight.w600, color: stColor)),
          ),
        ]),
        if (item.detail.isNotEmpty) ...<Widget>[
          const SizedBox(height: 6),
          if (expanded)
            KeyedSubtree(key: Key('system_notice_task_detail_${item.taskId}'), child: MarkdownMessageView(data: item.detail, selectable: false))
          else
            Text(buildNoticePlainSummary(item.detail), key: Key('system_notice_task_detail_${item.taskId}'),
                maxLines: 2, overflow: TextOverflow.ellipsis, style: TextStyle(fontSize: 12, color: secondaryFg, height: 1.38)),
          const SizedBox(height: 4),
          GestureDetector(
            key: Key('system_notice_toggle_${item.taskId}'),
            onTap: () => setState(() => expanded ? _expandedTaskIds.remove(item.taskId) : _expandedTaskIds.add(item.taskId)),
            child: Text(expanded ? '收起详情' : '展开详情', style: const TextStyle(fontSize: 11.5, fontWeight: FontWeight.w600, color: BfPalette.sky)),
          ),
        ],
      ]),
    );
  }
}
