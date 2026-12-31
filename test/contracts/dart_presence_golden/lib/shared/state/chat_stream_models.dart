import 'dart:typed_data';

import 'stream_timeline_models.dart';
import '../widgets/tool_step_classifier.dart';

/// Embedded browser / desktop stream preview metadata inside a chat message.
class ChatAppStreamData {
  const ChatAppStreamData({
    required this.kind,
    required this.deviceId,
    required this.deviceName,
    required this.heading,
    required this.statusText,
    this.urlOrDetail = '',
    this.thumbnailBytes,
    this.isLive = false,
    this.needsAction = false,
    this.todoId,
  });

  /// `browser` | `desktop` | `takeover`
  final String kind;
  final String deviceId;
  final String deviceName;
  final String heading;
  final String statusText;
  final String urlOrDetail;
  final Uint8List? thumbnailBytes;
  final bool isLive;
  final bool needsAction;
  final String? todoId;

  bool get isBrowser => kind == 'browser';
}

/// Real-time tool execution step pushed via `BF_TOPIC_TURN_STREAM` (`kind:"tool_step"`).
class TurnToolStep {
  const TurnToolStep({
    required this.toolId,
    required this.name,
    required this.status,
    this.detail = '',
  });

  final String toolId;
  final String name;

  /// `running` | `done` | `error`
  final String status;
  final String detail;

  String get formattedLabel {
    final String displayName = formatConciseToolStepTitle(name, maxChars: 60);
    final String cleanDetail =
        dedupeToolStepSummary(displayName, sanitizeToolStepSummary(detail, maxChars: 48));
    return cleanDetail.isEmpty
        ? '$displayName ($status)'
        : '$displayName ($status): $cleanDetail';
  }
}

/// Concise single-line compact label for a [TurnToolStep] (`BF-630`).
String formatCompactToolStepLabel(TurnToolStep step, {int maxChars = 48}) =>
    formatCompactToolStepLine(
      name: step.name,
      status: step.status,
      detail: step.detail,
      maxChars: maxChars,
    );

/// Authoritative live turn stream state driven by `BF_TOPIC_TURN_STREAM` (topic=5).
/// Freezes `elapsedMs` and clears `active` immediately on `done` / `error` / `cancelled`.
class TurnStreamSnapshot {
  const TurnStreamSnapshot({
    required this.convId,
    required this.botId,
    required this.turnId,
    this.turnUid = '',
    required this.active,
    required this.phase,
    required this.startedAtMs,
    this.elapsedMs = 0,
    this.content = '',
    this.thinkingText = '',
    this.toolSteps = const <TurnToolStep>[],
    this.blocks = const <StreamTimelineBlock>[],
    this.blockSeq = 0,
    this.finishedAtMs = 0,
    this.msgId = 0,
    this.flushedMsgIds = const <int>{},
    this.errorCode = '',
    this.errorMessage = '',
    this.customPhaseLabel = '',
    this.hasAuthoritativeStart = false,
  });

  final int convId;
  final int botId;
  final int turnId;
  final String turnUid;
  final bool active;

  /// `sending` | `starting` | `waking` | `connecting` | `session` | `configuring` | `ready` |
  /// `thinking` | `streaming` | `done` | `error` | `cancelled`
  final String phase;
  final int startedAtMs;
  final int elapsedMs;
  final String content;
  final String thinkingText;
  final List<TurnToolStep> toolSteps;
  final List<StreamTimelineBlock> blocks;
  final int blockSeq;
  final int finishedAtMs;
  final int msgId;
  final Set<int> flushedMsgIds;
  final String errorCode;
  final String errorMessage;
  final String customPhaseLabel;
  final bool hasAuthoritativeStart;

  bool get isTerminal =>
      !active && (phase == 'done' || phase == 'error' || phase == 'cancelled');

  String get phaseLabel => customPhaseLabel.trim().isNotEmpty
      ? customPhaseLabel.trim()
      : switch (phase) {
          'sending' => '发送至主电脑…',
          'starting' => '正在启动引擎…',
          'waking' => '正在唤醒引擎…',
          'connecting' => '正在连接 AI 引擎…',
          'session' || 'configuring' || 'ready' => '引擎已就绪，等待回复',
          'tool_calling' => '执行工具中…',
          'thinking' => '思考中…',
          'streaming' => '正在生成回复…',
          'done' => '已完成',
          'cancelled' => '已取消',
          'error' => errorMessage.isNotEmpty ? '执行失败：$errorMessage' : '执行失败',
          _ => active ? '处理中…' : '已完成',
        };

  TurnStreamSnapshot copyWith({
    int? botId,
    int? turnId,
    String? turnUid,
    bool? active,
    String? phase,
    int? startedAtMs,
    int? elapsedMs,
    String? content,
    String? thinkingText,
    List<TurnToolStep>? toolSteps,
    List<StreamTimelineBlock>? blocks,
    int? blockSeq,
    int? finishedAtMs,
    int? msgId,
    Set<int>? flushedMsgIds,
    String? errorCode,
    String? errorMessage,
    String? customPhaseLabel,
    bool? hasAuthoritativeStart,
  }) {
    return TurnStreamSnapshot(
      convId: convId,
      botId: botId ?? this.botId,
      turnId: turnId ?? this.turnId,
      turnUid: turnUid ?? this.turnUid,
      active: active ?? this.active,
      phase: phase ?? this.phase,
      startedAtMs: startedAtMs ?? this.startedAtMs,
      elapsedMs: elapsedMs ?? this.elapsedMs,
      content: content ?? this.content,
      thinkingText: thinkingText ?? this.thinkingText,
      toolSteps: toolSteps ?? this.toolSteps,
      blocks: blocks ?? this.blocks,
      blockSeq: blockSeq ?? this.blockSeq,
      finishedAtMs: finishedAtMs ?? this.finishedAtMs,
      msgId: msgId ?? this.msgId,
      flushedMsgIds: flushedMsgIds ?? this.flushedMsgIds,
      errorCode: errorCode ?? this.errorCode,
      errorMessage: errorMessage ?? this.errorMessage,
      customPhaseLabel: customPhaseLabel ?? this.customPhaseLabel,
      hasAuthoritativeStart: hasAuthoritativeStart ?? this.hasAuthoritativeStart,
    );
  }
}
