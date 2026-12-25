import 'dart:async';

import '../diag/client_diag_ring.dart';
import '../proto/primary_connector.dart';
import 'chat_state.dart';
import 'presence_state.dart';
import 'stream_handoff_state.dart';
import 'workspace_state.dart';

/// Bounded concurrency & fanout caps for `BF-666` M4 (`5911` & `5929` decoupling).
const int kBotPerspectiveMaxHistoryConcurrency = 4;
const int kBotPerspectiveHistoryTtlMs = 15000;
const int kBotPerspectiveMaxResumeConvs = 3;
const int kBotPerspectiveHumanHistoryLimit = 100;
const int kBotPerspectivePeerHistoryLimit = 40;

typedef BotHistoryLoader = Future<bool> Function({
  required int convId,
  required int limit,
  required String botDisplayName,
});

typedef BotStreamResumer = Future<List<ResumedStreamRecord>> Function({
  required int convId,
});

/// Decouples passive push whitelists (`ChatVisibilityGate`) from active RPC pull
/// sets (`5911 chat.msg.history` bounded concurrency <=4 + 15s TTL dedup, and
/// `5929 chat.stream.resume` strictly capped <=3 per `BF-666` M4 / `R1220-070749`).
class BotPerspectiveHydrator {
  BotPerspectiveHydrator({
    DateTime Function()? clock,
    ClientDiagRing? diagRing,
  })  : _clock = clock ?? DateTime.now,
        _diagRing = diagRing ?? clientDiagRing;

  final DateTime Function() _clock;
  final ClientDiagRing _diagRing;
  final Map<int, int> _lastHistoryFetchMsByConv = <int, int>{};
  final Set<int> _inFlightHistoryConvs = <int>{};

  /// Selects non-empty conversations eligible for `5911` auto-hydration,
  /// skipping `lastSeq == 0 && !hasMessages && !hasActiveStream` empty convs,
  /// deduplicating via 15s TTL, and ordering `activeConvId` + `lastMsgMs DESC`.
  List<ConversationItem> selectHistoryCandidates({
    required List<ConversationItem> ownedConvs,
    required int activeConvId,
    required bool forceLoadPrimaryHistory,
    bool skipEmptyPrimary = true,
    required bool Function(int convId) hasMessagesFor,
    required bool Function(int convId) hasActiveStreamFor,
    required bool Function(int convId) needsHydrateFor,
  }) {
    final int nowMs = _clock().millisecondsSinceEpoch;
    final List<ConversationItem> candidates = <ConversationItem>[];
    final Set<int> seen = <int>{};

    for (final ConversationItem c in ownedConvs) {
      if (c.id <= 0 || !seen.add(c.id)) {
        continue;
      }
      if (_inFlightHistoryConvs.contains(c.id)) {
        continue;
      }
      final bool isPrimary = c.id == activeConvId;
      final bool force = forceLoadPrimaryHistory && isPrimary;
      final bool hasMsgs = hasMessagesFor(c.id);
      final bool hasStream = hasActiveStreamFor(c.id);
      final bool needsHydrate = needsHydrateFor(c.id);

      // Skip provably empty convs (`lastSeq == 0`) unless primary force or active stream.
      final bool allowEmptyPrimary = !skipEmptyPrimary && isPrimary;
      if (!force &&
          !allowEmptyPrimary &&
          c.lastSeq == 0 &&
          !hasMsgs &&
          !hasStream &&
          !needsHydrate) {
        continue;
      }
      final int? lastMs = _lastHistoryFetchMsByConv[c.id];
      final bool withinTtl =
          lastMs != null && (nowMs - lastMs) < kBotPerspectiveHistoryTtlMs;
      if (!force && !needsHydrate && hasMsgs && withinTtl) {
        continue;
      }
      if (!force && !needsHydrate && withinTtl) {
        continue;
      }
      candidates.add(c);
    }

    candidates.sort((ConversationItem a, ConversationItem b) {
      final int aPri = a.id == activeConvId ? 0 : 1;
      final int bPri = b.id == activeConvId ? 0 : 1;
      if (aPri != bPri) return aPri.compareTo(bPri);
      final int byTime = b.lastMsgMs.compareTo(a.lastMsgMs);
      if (byTime != 0) return byTime;
      return a.id.compareTo(b.id);
    });
    return candidates;
  }

  /// Selects conversations eligible for `5929 chat.stream.resume`, hard-capped at `<= 3`
  /// in Bot perspective (`needsHydrate || activeStream || presenceActiveConvId || activeConvId`).
  List<int> selectResumeConvIds({
    required ChatPerspective perspective,
    required Set<int> visibleConvIds,
    required int activeConvId,
    required int? presenceActiveConvId,
    required bool Function(int convId) hasActiveStreamFor,
    required bool Function(int convId) needsHydrateFor,
  }) {
    if (perspective != ChatPerspective.bot) {
      return <int>[if (activeConvId > 0) activeConvId];
    }
    final List<int> ordered = <int>[];
    void addIfValid(int? cid) {
      if (cid == null || cid <= 0 || ordered.contains(cid)) return;
      if (ordered.length >= kBotPerspectiveMaxResumeConvs) return;
      ordered.add(cid);
    }

    // Priority order: activeConvId -> presenceActiveConvId -> active streams -> needsHydrate.
    addIfValid(activeConvId);
    if (presenceActiveConvId != null &&
        visibleConvIds.contains(presenceActiveConvId)) {
      addIfValid(presenceActiveConvId);
    }
    final List<int> sortedVisible = visibleConvIds.toList()..sort();
    for (final int cid in sortedVisible) {
      if (hasActiveStreamFor(cid)) {
        addIfValid(cid);
      }
    }
    for (final int cid in sortedVisible) {
      if (needsHydrateFor(cid)) {
        addIfValid(cid);
      }
    }
    if (visibleConvIds.length <= kBotPerspectiveMaxResumeConvs) {
      for (final int cid in sortedVisible) {
        addIfValid(cid);
      }
    }
    return ordered;
  }

  /// Runs bounded-concurrency `5911` history loads (`<=4`) and capped `5929` stream resume (`<=3`).
  Future<void> hydrateAndResume({
    required WorkspaceState ws,
    required ChatPerspective perspective,
    required int activeConvId,
    required int anchorBotId,
    required Set<int> visibleConvIds,
    required ChatVisibilityGate gate,
    required ChatState currentChatState,
    required PresenceState presenceState,
    required BotHistoryLoader loadHistory,
    required BotStreamResumer resumeStream,
    String? botDisplayName,
    bool forceLoadPrimaryHistory = false,
  }) async {
    final Stopwatch sw = Stopwatch()..start();
    final List<ConversationItem> owned =
        (perspective == ChatPerspective.bot && anchorBotId > 0)
            ? listBotOwnedConvs(
                ws,
                ws.selectedProjectId,
                anchorBotId,
                includeDissolvedWithHistory: true,
                chatState: currentChatState,
              )
            : <ConversationItem>[
                if (ws.conversationById(activeConvId) != null)
                  ws.conversationById(activeConvId)!
                else if (activeConvId > 0)
                  ConversationItem(
                    id: activeConvId,
                    projId: ws.selectedProjectId,
                    title: botDisplayName ?? 'Bot',
                    isGroup: false,
                    memberBotIds: anchorBotId > 0
                        ? <int>[anchorBotId]
                        : const <int>[],
                    lastSeq: 1,
                  ),
              ];

    final List<ConversationItem> historyQueue = selectHistoryCandidates(
      ownedConvs: owned,
      activeConvId: activeConvId,
      forceLoadPrimaryHistory: forceLoadPrimaryHistory,
      skipEmptyPrimary: perspective == ChatPerspective.bot,
      hasMessagesFor: (int cid) =>
          (currentChatState.messagesByConv[cid]?.isNotEmpty ?? false),
      hasActiveStreamFor: (int cid) =>
          currentChatState.streamsByConv[cid]?.active == true,
      needsHydrateFor: gate.needsHydrate,
    );

    final int? presenceActiveConvId =
        anchorBotId > 0 ? presenceState.forBot(anchorBotId)?.activeConvId : null;
    final List<int> resumeIds = selectResumeConvIds(
      perspective: perspective,
      visibleConvIds: visibleConvIds,
      activeConvId: activeConvId,
      presenceActiveConvId: presenceActiveConvId,
      hasActiveStreamFor: (int cid) =>
          currentChatState.streamsByConv[cid]?.active == true,
      needsHydrateFor: gate.needsHydrate,
    );

    // Trigger capped single-flight `5929` probes without awaiting full history queue.
    final List<Future<void>> resumeFutures = <Future<void>>[];
    for (final int cid in resumeIds) {
      if (gate.tryBeginResume(cid)) {
        resumeFutures.add(
          resumeStream(convId: cid)
              .catchError((Object _) => const <ResumedStreamRecord>[])
              .whenComplete(() {
            gate.endResume(cid);
            gate.clearNeedsHydrate(cid);
          }),
        );
      }
    }

    // Bounded worker pool (max concurrency = 4), active priority first (top 12).
    if (historyQueue.isNotEmpty) {
      int cursor = 0;
      final int workerCount = historyQueue.length <
              kBotPerspectiveMaxHistoryConcurrency
          ? historyQueue.length
          : kBotPerspectiveMaxHistoryConcurrency;

      Future<void> runWorker() async {
        while (cursor < historyQueue.length) {
          final int idx = cursor++;
          final ConversationItem conv = historyQueue[idx];
          if (!_inFlightHistoryConvs.add(conv.id)) {
            continue;
          }
          final int limit = isHumanToBotConv(conv)
              ? kBotPerspectiveHumanHistoryLimit
              : kBotPerspectivePeerHistoryLimit;
          final String resolvedName =
              (conv.id == activeConvId && botDisplayName != null)
                  ? botDisplayName
                  : (ws.botForConversationId(conv.id)?.name ??
                      resolveBotNameWithConvFallback(anchorBotId, ws, conv) ??
                      'Bot');
          try {
            await loadHistory(
              convId: conv.id,
              limit: limit,
              botDisplayName: resolvedName,
            );
            gate.clearNeedsHydrate(conv.id);
            _lastHistoryFetchMsByConv[conv.id] = _clock().millisecondsSinceEpoch;
          } on Object {
            // Non-fatal: keep partial timeline hydrated.
          } finally {
            _inFlightHistoryConvs.remove(conv.id);
          }
        }
      }

      await Future.wait<void>(
        List<Future<void>>.generate(workerCount, (_) => runWorker()),
      );
    }

    if (resumeFutures.isNotEmpty) {
      await Future.wait<void>(resumeFutures);
    }

    if (perspective == ChatPerspective.bot &&
        (historyQueue.isNotEmpty || resumeIds.isNotEmpty)) {
      _diagRing.record(
        DiagMod.cliStrm,
        6,
        'BOT_PERSP_HYDRATE',
        fields: <String, Object?>{
          'bot': anchorBotId,
          'count': historyQueue.length,
          'ms': sw.elapsedMilliseconds,
          'reason': 'bot_perspective',
        },
        coalesceKey: 'BOT_PERSP_HYDRATE:$anchorBotId',
        windowMs: 60000,
      );
    }
  }

  /// Convenience adapter wired from `syncForegroundPerspectiveVisibilityAndResume`.
  Future<void> hydrateAndResumeWithNotifiers({
    required WorkspaceState ws,
    required ChatPerspective perspective,
    required int activeConvId,
    required int anchorBotId,
    required Set<int> visibleConvIds,
    required ChatVisibilityGate gate,
    required PortableRpcClient rpc,
    required ChatNotifier chatNotifier,
    required ChatState currentChatState,
    required PresenceNotifier presenceNotifier,
    required PresenceState presenceState,
    required StreamTimelineNotifier timelineNotifier,
    String? botDisplayName,
    bool forceLoadPrimaryHistory = false,
  }) =>
      hydrateAndResume(
        ws: ws,
        perspective: perspective,
        activeConvId: activeConvId,
        anchorBotId: anchorBotId,
        visibleConvIds: visibleConvIds,
        gate: gate,
        currentChatState: currentChatState,
        presenceState: presenceState,
        botDisplayName: botDisplayName,
        forceLoadPrimaryHistory: forceLoadPrimaryHistory,
        loadHistory: ({
          required int convId,
          required int limit,
          required String botDisplayName,
        }) =>
            chatNotifier.loadHistory(
          convId: convId,
          limit: limit,
          botDisplayName: botDisplayName,
        ),
        resumeStream: ({required int convId}) => resumeActiveStreamsFromCore(
          rpc: rpc,
          chatNotifier: chatNotifier,
          presenceNotifier: presenceNotifier,
          timelineNotifier: timelineNotifier,
          currentChatState: currentChatState,
          convId: convId,
        ),
      );
}
