import 'dart:convert';
import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../widgets/desktop_modal_frame.dart';

import 'chat_models.dart';
import 'todos_tasks_models.dart';

/// Canonical interaction kind keys (`BF-402`).
/// Additional custom kinds can be self-registered at runtime without touching shell flows.
class InteractionKinds {
  const InteractionKinds._();

  static const String takeover = 'takeover';
  static const String secureInput = 'secure_input';
  static const String acpPerm = 'acp_perm';
  static const String taskDecision = 'task_decision';
  static const String elicitation = 'elicitation';
  static const String reviewChecklist = 'review_checklist';

  static const List<String> builtinOrder = <String>[
    takeover,
    secureInput,
    acpPerm,
    taskDecision,
    elicitation,
    reviewChecklist,
  ];

  /// Normalizes wire / legacy todo kinds onto canonical registry keys.
  static String normalize(String raw) {
    final String low = raw.trim().toLowerCase();
    switch (low) {
      case 'takeover':
      case 'browser_takeover':
      case 'cua_takeover':
      case 'remote_takeover':
        return takeover;
      case 'secure_input':
      case 'secure_store':
      case 'vault_input':
        return secureInput;
      case 'acp_perm':
      case 'tool_exec':
      case 'approval':
      case 'permission':
        return acpPerm;
      case 'task_decision':
      case 'decision':
        return taskDecision;
      case 'elicitation':
      case 'question':
      case 'user_input':
        return elicitation;
      case 'review_checklist':
      case 'checklist':
      case 'review_table':
      case 'review_list':
        return reviewChecklist;
      default:
        return low.isEmpty ? acpPerm : low;
    }
  }
}

/// Presentation surface preference for a registered interaction handler.
enum InteractionDisplayMode {
  inlineCard,
  modalDialog,
  bannerOverlay,
}

/// Unified interaction payload normalized from `ApprovalTodoItem`, `PendingDecisionItem`,
/// `ChatAppStreamData`, or arbitrary wire envelopes (`BF-402`).
class InteractionRequest {
  const InteractionRequest({
    required this.id,
    required this.kind,
    required this.title,
    this.decisionUid = '',
    this.detail = '',
    this.botName = 'Bot',
    this.projId = 0,
    this.convId = 0,
    this.isHighRisk = false,
    this.allowAlwaysDisabled = false,
    this.targetDeviceId,
    this.targetDeviceName = '',
    this.isBrowser = false,
    this.options = const <String>[],
    this.metadata = const <String, Object?>{},
  });

  final String id;
  final String kind;
  final String title;
  final String decisionUid;
  final String detail;
  final String botName;
  final int projId;
  final int convId;
  final bool isHighRisk;
  final bool allowAlwaysDisabled;
  final String? targetDeviceId;
  final String targetDeviceName;
  final bool isBrowser;
  final List<String> options;
  final Map<String, Object?> metadata;

  String get canonicalKind => InteractionKinds.normalize(kind);
  bool get allowAlwaysGrant => !isHighRisk && !allowAlwaysDisabled;

  static List<String> _parseRequestOptions(Object? raw) {
    Object? source = raw;
    if (source is String && source.trim().isNotEmpty) {
      try {
        source = jsonDecode(source.trim());
      } on Object {
        source = null;
      }
    }
    if (source is Map<Object?, Object?>) {
      source = source['options'] ?? source['choices'];
    }
    if (source is! List<Object?>) {
      return const <String>[];
    }
    final List<String> out = <String>[];
    for (final Object? entry in source) {
      if (entry is String && entry.trim().isNotEmpty) {
        out.add(entry.trim());
      } else if (entry is Map<Object?, Object?>) {
        final String label = (entry['label'] ??
                entry['title'] ??
                entry['value'] ??
                entry['text'] ??
                entry['id'] ??
                '')
            .toString()
            .trim();
        if (label.isNotEmpty) {
          out.add(label);
        }
      }
    }
    return out;
  }

  factory InteractionRequest.fromApprovalTodo(ApprovalTodoItem todo) {
    final Map<String, Object?> meta = <String, Object?>{
      ...todo.payload,
      if (todo.optionsJson.isNotEmpty) 'options_json': todo.optionsJson,
      if (todo.dangerSummary.isNotEmpty) 'danger_summary': todo.dangerSummary,
    };
    final String uid = (todo.payload['decision_uid'] ?? '').toString().trim();
    List<String> parsedOptions = _parseRequestOptions(
      todo.payload['options'] ?? todo.payload['choices'],
    );
    if (parsedOptions.isEmpty && todo.optionsJson.trim().isNotEmpty) {
      parsedOptions = _parseRequestOptions(todo.optionsJson);
    }
    return InteractionRequest(
      id: todo.todoId,
      kind: InteractionKinds.normalize(todo.kind),
      title: todo.title,
      decisionUid: uid,
      detail: todo.detail,
      botName: todo.botName,
      projId: todo.projId,
      convId: todo.convId,
      isHighRisk: todo.isRiskLocked,
      allowAlwaysDisabled: todo.allowAlwaysDisabled,
      targetDeviceId: todo.targetDeviceId,
      targetDeviceName: todo.targetDeviceId ?? '',
      options: parsedOptions,
      metadata: meta,
    );
  }

  factory InteractionRequest.fromPendingDecision(PendingDecisionItem item) {
    final String trimmedId = item.id.trim();
    final String uid = int.tryParse(trimmedId) == null ? trimmedId : '';
    return InteractionRequest(
      id: item.id,
      kind: InteractionKinds.taskDecision,
      title: item.title,
      decisionUid: uid,
      detail: item.prompt,
      botName: item.botName,
      projId: item.projId,
      options: item.options,
    );
  }

  factory InteractionRequest.fromAppStream(ChatAppStreamData stream) {
    return InteractionRequest(
      id: stream.todoId ?? 'stream_${stream.deviceId}',
      kind: InteractionKinds.takeover,
      title: stream.heading.isNotEmpty
          ? stream.heading
          : (stream.isBrowser ? '浏览器接管' : '远程电脑接管'),
      detail: stream.statusText,
      targetDeviceId: stream.deviceId,
      targetDeviceName: stream.deviceName,
      isBrowser: stream.isBrowser,
      metadata: <String, Object?>{'url': stream.urlOrDetail},
    );
  }
}

/// Decoupled action callbacks injected by [InteractionHost] into registered handlers.
class InteractionActions {
  const InteractionActions({
    this.onEnterTakeoverFullscreen,
    this.onHandBackTakeoverToAi,
    this.onSubmitSecureVault,
    this.onAnswerAcpPerm,
    this.onAnswerDecision,
    this.onSubmitElicitation,
    this.onSubmitReviewChecklist,
    this.onDismiss,
  });

  final Future<void> Function(InteractionRequest req)? onEnterTakeoverFullscreen;
  final Future<void> Function(InteractionRequest req)? onHandBackTakeoverToAi;
  final Future<bool> Function(
    InteractionRequest req,
    String label,
    Uint8List secretBytes,
  )? onSubmitSecureVault;
  final Future<bool> Function(
    InteractionRequest req,
    String action, {
    String? reason,
  })? onAnswerAcpPerm;
  final Future<bool> Function(
    InteractionRequest req,
    String option, {
    String note,
  })? onAnswerDecision;
  final Future<bool> Function(
    InteractionRequest req,
    String answerText,
  )? onSubmitElicitation;
  final Future<bool> Function(
    InteractionRequest req, {
    required String action,
    String? answerJson,
    String? note,
  })? onSubmitReviewChecklist;
  final VoidCallback? onDismiss;
}

/// Plugin contract for any interactive popup or inline card registered in [InteractionRegistry].
abstract class InteractionHandler {
  const InteractionHandler();

  String get kind;
  InteractionDisplayMode get displayMode => InteractionDisplayMode.inlineCard;
  int get priority => 50;

  Widget buildInlineCard(
    BuildContext context,
    InteractionRequest request,
    InteractionActions actions,
  );

  Future<void> openModal(
    BuildContext context,
    InteractionRequest request,
    InteractionActions actions,
  ) async {
    await showBfDesktopDialog<void>(
      context: context,
      builder: (BuildContext dialogContext) => BfDesktopModalFrame(
        title: request.title.isNotEmpty ? request.title : '交互确认',
        maxWidth: 440,
        child: buildInlineCard(dialogContext, request, actions),
      ),
    );
  }
}

/// Plugin-based unified portable interaction registry (`BF-402`).
/// Adding a new interaction popup/card only calls [register] — ZERO changes to main shell flows.
class InteractionRegistry {
  InteractionRegistry();

  final Map<String, InteractionHandler> _handlers =
      <String, InteractionHandler>{};

  void register(InteractionHandler handler) {
    final String key = InteractionKinds.normalize(handler.kind);
    _handlers[key] = handler;
  }

  void unregister(String kind) {
    _handlers.remove(InteractionKinds.normalize(kind));
  }

  bool hasHandler(String kind) =>
      _handlers.containsKey(InteractionKinds.normalize(kind));

  InteractionHandler? resolve(String kind) =>
      _handlers[InteractionKinds.normalize(kind)];

  List<String> get registeredKinds =>
      List<String>.unmodifiable(_handlers.keys);

  Widget? buildInlineCard(
    BuildContext context,
    InteractionRequest request,
    InteractionActions actions,
  ) {
    final InteractionHandler? handler = resolve(request.canonicalKind);
    if (handler == null) {
      return null;
    }
    return handler.buildInlineCard(context, request, actions);
  }

  Future<bool> openModal(
    BuildContext context,
    InteractionRequest request,
    InteractionActions actions,
  ) async {
    final InteractionHandler? handler = resolve(request.canonicalKind);
    if (handler == null) {
      return false;
    }
    await handler.openModal(context, request, actions);
    return true;
  }
}
