import 'package:flutter_riverpod/flutter_riverpod.dart';

import 'approvals_state.dart';
import 'interaction_registry.dart';
import 'todos_tasks_models.dart';

/// Session-scoped set of interaction/todo IDs dismissed by the user in [InteractionHost].
///
/// Dismissing hides the floating overlay for that specific ID across subsequent
/// `sec.todo.list` refreshes without resolving the underlying todo (so it remains
/// actionable in the Approvals tab), while any newly pushed todo ID still surfaces.
final StateProvider<Set<String>> dismissedInteractionOverlayIdsProvider =
    StateProvider<Set<String>>((Ref ref) => const <String>{});

/// Records [id] in [dismissedInteractionOverlayIdsProvider] so the floating overlay
/// stays dismissed for this session without resolving the backend todo.
void markInteractionOverlayDismissed(WidgetRef ref, String id) {
  final String trimmed = id.trim();
  if (trimmed.isEmpty) {
    return;
  }
  final Set<String> current = ref.read(dismissedInteractionOverlayIdsProvider);
  if (current.contains(trimmed)) {
    return;
  }
  ref.read(dismissedInteractionOverlayIdsProvider.notifier).state = <String>{
    ...current,
    trimmed,
  };
}

/// Pure selector deriving the single highest-priority live interaction overlay
/// from [approvals].todos (`TOPIC_TODO` / `sec.todo.list`).
///
/// Suppression rules:
/// - Returns `null` while fullscreen remote takeover is active.
/// - Returns `null` on the Approvals tab (`activeTabIndex == 1`) when not inside
///   fullscreen chat, because the user is already viewing the full approval list.
/// - Skips todos with empty IDs, dismissed IDs, empty kinds, or unregistered kinds.
///
/// Ordering:
/// - Highest registered [InteractionHandler.priority] descending
///   (`secure_input` 100 > `takeover` 95 > `acp_perm` 85 > others).
/// - Tie-break: todos matching the active [fullScreenConvId] win over other convs.
/// - Remaining ties keep original [approvals].todos list order.
InteractionRequest? selectPendingInteractionOverlay({
  required ApprovalsState approvals,
  required InteractionRegistry registry,
  required Set<String> dismissedIds,
  required int activeTabIndex,
  required int? fullScreenConvId,
  bool remoteTakeoverActive = false,
}) {
  if (remoteTakeoverActive) {
    return null;
  }
  final bool inFullscreenChat =
      fullScreenConvId != null && fullScreenConvId > 0;
  if (!inFullscreenChat && activeTabIndex == 1) {
    return null;
  }

  ApprovalTodoItem? best;
  int bestPriority = -1;
  bool bestMatchesConv = false;

  for (final ApprovalTodoItem todo in approvals.todos) {
    final String id = todo.todoId.trim();
    if (id.isEmpty || dismissedIds.contains(id) || dismissedIds.contains(todo.todoId)) {
      continue;
    }
    final String rawKind = todo.kind.trim();
    if (rawKind.isEmpty) {
      continue;
    }
    final InteractionHandler? handler =
        registry.resolve(InteractionKinds.normalize(rawKind));
    if (handler == null) {
      continue;
    }
    final int priority = handler.priority;
    final bool matchesConv = inFullscreenChat && todo.convId == fullScreenConvId;
    final bool better = best == null ||
        priority > bestPriority ||
        (priority == bestPriority && matchesConv && !bestMatchesConv);
    if (better) {
      best = todo;
      bestPriority = priority;
      bestMatchesConv = matchesConv;
    }
  }

  return best == null ? null : InteractionRequest.fromApprovalTodo(best);
}
