import 'package:flutter_riverpod/flutter_riverpod.dart';

import 'app_providers.dart';
import 'workspace_state.dart';

/// Lightweight unread-seq tracker for `dm_human` conversations (`BF-678-MOBILE`).
/// Seeds `lastReadSeqByConvId` on first observation so cold launches start clean.
class ConvUnreadState {
  const ConvUnreadState({
    this.lastReadSeqByConvId = const <int, int>{},
  });

  final Map<int, int> lastReadSeqByConvId;

  bool hasUnreadForConv(ConversationItem? conv, {int? activeConvId}) {
    if (conv == null || !conv.isHumanDirect || conv.id <= 0) {
      return false;
    }
    if (activeConvId != null && activeConvId == conv.id) {
      return false;
    }
    final int? lastRead = lastReadSeqByConvId[conv.id];
    if (lastRead == null) {
      return false;
    }
    return conv.lastSeq > lastRead;
  }

  ConvUnreadState copyWith({Map<int, int>? lastReadSeqByConvId}) =>
      ConvUnreadState(
        lastReadSeqByConvId: lastReadSeqByConvId ?? this.lastReadSeqByConvId,
      );
}

class ConvUnreadNotifier extends StateNotifier<ConvUnreadState> {
  ConvUnreadNotifier() : super(const ConvUnreadState());

  void syncConversations(List<ConversationItem> convs, {int? activeConvId}) {
    Map<int, int>? updated;
    for (final ConversationItem c in convs) {
      if (!c.isHumanDirect || c.id <= 0) continue;
      final int? existing = state.lastReadSeqByConvId[c.id];
      if (existing == null || (activeConvId == c.id && c.lastSeq > existing)) {
        updated ??= Map<int, int>.from(state.lastReadSeqByConvId);
        updated[c.id] = c.lastSeq;
      }
    }
    if (updated != null) {
      state = state.copyWith(
        lastReadSeqByConvId: Map<int, int>.unmodifiable(updated),
      );
    }
  }

  void markRead(int convId, int seq) {
    if (convId <= 0) return;
    final int prev = state.lastReadSeqByConvId[convId] ?? 0;
    final int next = seq > prev ? seq : prev;
    if (state.lastReadSeqByConvId[convId] == next) return;
    final Map<int, int> copy = Map<int, int>.from(state.lastReadSeqByConvId)
      ..[convId] = next;
    state = state.copyWith(lastReadSeqByConvId: Map<int, int>.unmodifiable(copy));
  }
}

final StateNotifierProvider<ConvUnreadNotifier, ConvUnreadState>
    convUnreadProvider =
    StateNotifierProvider<ConvUnreadNotifier, ConvUnreadState>((Ref ref) {
  final ConvUnreadNotifier notifier = ConvUnreadNotifier();
  notifier.syncConversations(
    ref.read(workspaceProvider).conversations,
    activeConvId: ref.read(phoneFullScreenConvIdProvider),
  );
  ref.listen<WorkspaceState>(workspaceProvider, (_, WorkspaceState next) {
    notifier.syncConversations(
      next.conversations,
      activeConvId: ref.read(phoneFullScreenConvIdProvider),
    );
  });
  ref.listen<int?>(phoneFullScreenConvIdProvider, (_, int? activeConvId) {
    if (activeConvId != null && activeConvId > 0) {
      final ConversationItem? c =
          ref.read(workspaceProvider).conversationById(activeConvId);
      if (c != null && c.isHumanDirect) {
        notifier.markRead(c.id, c.lastSeq);
      }
    }
  });
  return notifier;
});
