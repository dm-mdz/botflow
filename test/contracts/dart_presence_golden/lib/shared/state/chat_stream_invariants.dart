import 'dart:math' as math;

import 'chat_models.dart';
import 'chat_ordered_pipe.dart';
import 'stream_timeline_models.dart';

/// Pure `BF-706` + `S1223-151609` streaming invariants extracted out of
/// `chat_ordered_pipe.dart` so `chat_ordered_pipe.dart` stays strictly `<= 758L`.

/// Returns `true` ONLY when [incoming] represents a strictly newer assistant turn
/// or message than [existing] (`BF-706 P1-2`: older `5911` history rows NEVER
/// interrupt a newer live Turn 2).
bool isNewerAssistantTurn(ChatMessage incoming, ChatMessage existing) {
  final int inTurn = incoming.turnId ?? 0;
  final int exTurn = existing.turnId ?? 0;
  if (inTurn > 0 && exTurn > 0) {
    return inTurn > exTurn;
  }
  if (incoming.convSeq > 0 && existing.convSeq > 0) {
    return incoming.convSeq > existing.convSeq;
  }
  if (incoming.msgId > 0 && existing.msgId > 0) {
    return incoming.msgId > existing.msgId && incoming.convSeq >= existing.convSeq;
  }
  return false;
}

int _totalBlockChars(List<StreamTimelineBlock> blocks) {
  int sum = 0;
  for (final StreamTimelineBlock b in blocks) {
    sum += b.text.length + b.summary.length + b.detail.length + b.name.length;
  }
  return sum;
}

/// Reconciles payload fields when merging an incoming wire message with an existing
/// same-identity row (`S1223-151609` #1, #2, #3 + `BF-706 R3 P1.2`):
/// - #1 Terminal-row payload dominance: when `prev` is already terminal (`!prev.isStreamingStatus`)
///   and a delayed `fromHistorySnapshot` streaming checkpoint (`incoming.isStreamingStatus`) arrives,
///   NEVER overwrite `prev` content/blocks/thinkingSummary/processSteps/elapsedMs/finishedAtMs/status.
/// - #2 Same-size live-block precedence: when `fromHistorySnapshot && incoming.isStreamingStatus`
///   and `prev` is active (or matched by `activeStream`), preserve `prev` content/blocks/steps/thinking/elapsed
///   whenever `prev` is at least as rich (including equal `blocks.length`!).
/// - #3 Authoritative incoming terminal `5911` (`!incoming.isStreamingStatus`) settles an active
///   streaming row normally.
({
  String content,
  List<StreamTimelineBlock> blocks,
  String? thinkingSummary,
  List<String> processSteps,
  int? elapsedMs,
  int finishedAtMs,
  String msgStatus,
}) reconcileSameMessageFreshness(
  ChatMessage prev,
  ChatMessage incoming, {
  required bool fromHistorySnapshot,
  TurnStreamSnapshot? activeStream,
}) {
  final String nextStatus = mergeMsgStatus(prev.msgStatus, incoming.msgStatus);

  // S1223-151609 #1: Terminal prev dominates delayed 5911 streaming checkpoint completely.
  if (fromHistorySnapshot &&
      !incoming.isUser &&
      !prev.isUser &&
      !prev.isStreamingStatus &&
      incoming.isStreamingStatus) {
    return (
      content: prev.content,
      blocks: prev.blocks,
      thinkingSummary: prev.thinkingSummary,
      processSteps: prev.processSteps,
      elapsedMs: prev.elapsedMs,
      finishedAtMs: prev.finishedAtMs,
      msgStatus: prev.msgStatus,
    );
  }

  final bool matchedActiveStream = activeStream != null &&
      activeStream.active &&
      isMessageMatchedByLiveStream(incoming, activeStream);

  // S1223-151609 #2: Active prev / live 5929 stream dominates stale 5911 streaming checkpoint.
  if (fromHistorySnapshot &&
      !incoming.isUser &&
      incoming.isStreamingStatus &&
      (prev.isStreamingStatus || matchedActiveStream)) {
    final String liveContent = matchedActiveStream ? activeStream.content : '';
    final String bestPrevContent =
        liveContent.length > prev.content.length ? liveContent : prev.content;
    final String chosenContent = bestPrevContent.length >= incoming.content.length
        ? bestPrevContent
        : incoming.content;

    final List<StreamTimelineBlock> liveBlocks =
        matchedActiveStream ? activeStream.blocks : const <StreamTimelineBlock>[];
    final List<StreamTimelineBlock> bestPrevBlocks =
        liveBlocks.length > prev.blocks.length ? liveBlocks : prev.blocks;
    final List<StreamTimelineBlock> chosenBlocks;
    if (bestPrevBlocks.isNotEmpty &&
        (bestPrevBlocks.length > incoming.blocks.length ||
            (bestPrevBlocks.length == incoming.blocks.length &&
                _totalBlockChars(bestPrevBlocks) >= _totalBlockChars(incoming.blocks)) ||
            bestPrevBlocks.length == incoming.blocks.length)) {
      // Equal blocks.length ALWAYS keeps prev/live blocks per S1223-151609 #2.
      chosenBlocks = bestPrevBlocks;
    } else {
      chosenBlocks = incoming.blocks.isNotEmpty ? incoming.blocks : bestPrevBlocks;
    }

    final String prevThink = prev.thinkingSummary ?? '';
    final String liveThink = matchedActiveStream ? activeStream.thinkingText : '';
    final String bestPrevThink =
        liveThink.length > prevThink.length ? liveThink : prevThink;
    final String inThink = incoming.thinkingSummary ?? '';
    final String? chosenThink = bestPrevThink.length >= inThink.length
        ? (bestPrevThink.isNotEmpty ? bestPrevThink : null)
        : (inThink.isNotEmpty ? inThink : null);

    final List<String> chosenSteps =
        prev.processSteps.isNotEmpty && prev.processSteps.length >= incoming.processSteps.length
            ? prev.processSteps
            : (incoming.processSteps.isNotEmpty ? incoming.processSteps : prev.processSteps);

    final int prevEl = prev.elapsedMs ?? 0;
    final int liveEl = matchedActiveStream ? activeStream.elapsedMs : 0;
    final int inEl = incoming.elapsedMs ?? 0;
    final int maxEl = math.max(math.max(prevEl, liveEl), inEl);

    return (
      content: chosenContent,
      blocks: chosenBlocks,
      thinkingSummary: chosenThink,
      processSteps: chosenSteps,
      elapsedMs: maxEl > 0 ? maxEl : null,
      finishedAtMs: incoming.finishedAtMs > 0 ? incoming.finishedAtMs : prev.finishedAtMs,
      msgStatus: nextStatus,
    );
  }

  // S1223-151609 #3 & live pushes: authoritative incoming payload (with non-empty fallbacks).
  return (
    content: incoming.content.isNotEmpty ? incoming.content : prev.content,
    blocks: incoming.blocks.isNotEmpty ? incoming.blocks : prev.blocks,
    thinkingSummary: (incoming.thinkingSummary?.isNotEmpty == true)
        ? incoming.thinkingSummary
        : prev.thinkingSummary,
    processSteps: incoming.processSteps.isNotEmpty ? incoming.processSteps : prev.processSteps,
    elapsedMs: (incoming.elapsedMs != null && incoming.elapsedMs! > 0)
        ? incoming.elapsedMs
        : prev.elapsedMs,
    finishedAtMs: incoming.finishedAtMs > 0 ? incoming.finishedAtMs : prev.finishedAtMs,
    msgStatus: nextStatus,
  );
}

/// Transitions strictly older/superseded streaming assistant rows in [list] to
/// [terminalStatus] (`'interrupted'`) while preserving their content/blocks/steps
/// and removing unpersisted superseded placeholders (`msgId <= 0`).
List<ChatMessage> finalizeSupersededStreamingMessages(
  List<ChatMessage> list, {
  int? keepMsgId,
  int? keepTurnId,
  int? minSupersededSeq,
  String terminalStatus = 'interrupted',
  int? nowMs,
}) {
  if (list.isEmpty) return list;
  final int effectiveNow = nowMs ?? DateTime.now().millisecondsSinceEpoch;
  bool changed = false;
  final List<ChatMessage> out = <ChatMessage>[];

  for (final ChatMessage m in list) {
    if (m.isUser || !m.isStreamingStatus) {
      out.add(m);
      continue;
    }
    final int mTurn = m.turnId ?? 0;
    final bool keepByMsg = keepMsgId != null && keepMsgId > 0 && m.msgId == keepMsgId;
    final bool keepByTurn = keepTurnId != null &&
        keepTurnId > 0 &&
        mTurn == keepTurnId &&
        (keepMsgId == null || keepMsgId <= 0 || m.msgId <= 0 || m.msgId == keepMsgId);
    final bool keepNewerTurn = keepTurnId != null && keepTurnId > 0 && mTurn > keepTurnId;
    final bool keepNewerSeq =
        minSupersededSeq != null && minSupersededSeq > 0 && m.convSeq > minSupersededSeq;
    if (keepByMsg || keepByTurn || keepNewerTurn || keepNewerSeq) {
      out.add(m);
      continue;
    }
    changed = true;
    if (m.msgId <= 0) {
      continue;
    }
    out.add(
      m.copyWith(
        msgStatus: terminalStatus,
        status: terminalStatus,
        isStreaming: false,
        finishedAtMs: m.finishedAtMs > 0 ? m.finishedAtMs : effectiveNow,
      ),
    );
  }
  return changed ? out : list;
}

/// Enforces the hard invariant: at most ONE `!m.isUser && m.isStreamingStatus`
/// assistant row exists per conversation (`BF-706`).
List<ChatMessage> enforceSingleActiveStreamingInList(
  List<ChatMessage> list, {
  TurnStreamSnapshot? activeStream,
  int? nowMs,
}) {
  if (list.isEmpty) return list;
  final List<ChatMessage> streamingRows = list
      .where((ChatMessage m) => !m.isUser && m.isStreamingStatus)
      .toList();
  if (streamingRows.isEmpty) return list;

  if (activeStream != null && activeStream.active) {
    if (activeStream.msgId > 0) {
      return finalizeSupersededStreamingMessages(
        list,
        keepMsgId: activeStream.msgId,
        keepTurnId: activeStream.turnId > 0 ? activeStream.turnId : null,
        nowMs: nowMs,
      );
    }
    if (activeStream.turnId > 0) {
      return finalizeSupersededStreamingMessages(
        list,
        keepTurnId: activeStream.turnId,
        nowMs: nowMs,
      );
    }
  }

  if (streamingRows.length <= 1) return list;

  // Keep only the single newest streaming row (highest convSeq, then turnId, then msgId).
  ChatMessage newest = streamingRows.first;
  for (int i = 1; i < streamingRows.length; i += 1) {
    final ChatMessage m = streamingRows[i];
    final int seqCmp = m.convSeq.compareTo(newest.convSeq);
    if (seqCmp > 0) {
      newest = m;
    } else if (seqCmp == 0) {
      final int turnCmp = (m.turnId ?? 0).compareTo(newest.turnId ?? 0);
      if (turnCmp > 0 || (turnCmp == 0 && m.msgId > newest.msgId)) {
        newest = m;
      }
    }
  }
  return finalizeSupersededStreamingMessages(
    list,
    keepMsgId: newest.msgId > 0 ? newest.msgId : null,
    keepTurnId: (newest.turnId ?? 0) > 0 ? newest.turnId : null,
    nowMs: nowMs,
  );
}

/// Boundary 2 helper (`BF-706`): settles strictly older streaming assistant rows
/// in [rest] when [incoming] is a newer persisted assistant message OR a steered
/// dispatched user message belonging to a strictly newer `fedTurnId` (preserving
/// `BF-653` native same-turn steer where `m.turnId == incoming.fedTurnId`).
void finalizeSupersededByIncomingInPlace(
  List<ChatMessage> rest,
  ChatMessage incoming, {
  int? nowMs,
}) {
  final int effectiveNow = nowMs ?? DateTime.now().millisecondsSinceEpoch;
  if (!incoming.isUser && incoming.msgId > 0) {
    for (int i = 0; i < rest.length; i += 1) {
      final ChatMessage m = rest[i];
      if (!m.isUser && m.isStreamingStatus && isNewerAssistantTurn(incoming, m)) {
        rest[i] = m.copyWith(
          msgStatus: 'interrupted',
          status: 'interrupted',
          isStreaming: false,
          finishedAtMs: m.finishedAtMs > 0 ? m.finishedAtMs : effectiveNow,
        );
      }
    }
    return;
  }
  final int fedTurn = incoming.fedTurnId ?? 0;
  if (incoming.isUser &&
      incoming.steered &&
      incoming.queueState != 'WITHDRAWN' &&
      incoming.queueState != 'QUEUED' &&
      fedTurn > 0) {
    for (int i = 0; i < rest.length; i += 1) {
      final ChatMessage m = rest[i];
      final int mTurn = m.turnId ?? 0;
      if (!m.isUser && m.isStreamingStatus && mTurn > 0 && mTurn < fedTurn) {
        rest[i] = m.copyWith(
          msgStatus: 'interrupted',
          status: 'interrupted',
          isStreaming: false,
          finishedAtMs: m.finishedAtMs > 0 ? m.finishedAtMs : effectiveNow,
        );
      }
    }
  }
}
