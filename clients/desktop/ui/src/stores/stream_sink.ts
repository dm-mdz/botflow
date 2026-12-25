import type { ChatMessage, MessageLifecycleStatus } from './chat_types';
import type { PendingStreamEvent } from './stream_batcher';
import type { ImmediateChatSyncAction } from './stream_event_apply';
import type { StreamToolStepLike } from './stream_metrics';
import type { ResumeMessagePayload } from './stream_transitions';

export interface StreamMessageSink {
  beginOptimisticPlaceholder(convId: number, botId: number, now?: number): void;
  removeOptimisticPlaceholder(convId: number): void;
  removeMessage(convId: number, msgId: number): void;
  ensureStreamingMessage(opts: {
    convId: number;
    msgId: number;
    msgUid?: string;
    convSeq: number;
    turnId: number;
    turnUid?: string;
    botId: number;
    now?: number;
  }): void;
  applyStreamingDelta(opts: {
    convId: number;
    msgId: number;
    msgUid?: string;
    convSeq: number;
    turnId: number;
    turnUid?: string;
    botId: number;
    events: readonly PendingStreamEvent[];
    now?: number;
  }): void;
  applyStreamingTool(opts: {
    convId: number;
    msgId: number;
    msgUid?: string;
    convSeq: number;
    turnId: number;
    turnUid?: string;
    botId: number;
    tool: StreamToolStepLike;
    blockSeq?: number;
    now?: number;
  }): void;
  finalizeStreamingMsg(
    convId: number,
    opts: {
      msgId: number;
      msgUid?: string;
      convSeq?: number;
      turnId: number;
      turnUid?: string;
      botId?: number;
      msgStatus: MessageLifecycleStatus;
      finishedAtMs?: number;
      elapsedMs?: number;
      isSegment?: boolean;
      cancelled?: boolean;
      abortReason?: string;
      errorCode?: string;
      errorMessage?: string;
    },
  ): void;
  hydrateStreamingSnapshot(snap: ResumeMessagePayload): void;
  getStreamingMessage(convId: number, activeMsgId?: number, turnId?: number): ChatMessage | null;
}

let activeSink: StreamMessageSink | null = null;

export function registerStreamMessageSink(sink: StreamMessageSink): void {
  activeSink = sink;
}

export function getStreamMessageSink(): StreamMessageSink | null {
  return activeSink;
}

export function dispatchImmediateActionToSink(
  convId: number,
  action: ImmediateChatSyncAction | null,
  now: number,
): void {
  const sink = activeSink;
  if (!sink || !action) return;
  if (action.type === 'ensure_streaming') {
    sink.ensureStreamingMessage({
      convId,
      msgId: action.msgId,
      ...(action.msgUid ? { msgUid: action.msgUid } : {}),
      convSeq: action.convSeq,
      turnId: action.turnId,
      ...(action.turnUid ? { turnUid: action.turnUid } : {}),
      botId: action.botId,
      now,
    });
  } else if (action.type === 'delta') {
    sink.applyStreamingDelta({
      convId,
      msgId: action.msgId,
      ...(action.msgUid ? { msgUid: action.msgUid } : {}),
      convSeq: action.convSeq,
      turnId: action.turnId,
      ...(action.turnUid ? { turnUid: action.turnUid } : {}),
      botId: action.botId,
      events: action.events,
      now,
    });
  } else if (action.type === 'tool') {
    sink.applyStreamingTool({
      convId,
      msgId: action.msgId,
      ...(action.msgUid ? { msgUid: action.msgUid } : {}),
      convSeq: action.convSeq,
      turnId: action.turnId,
      ...(action.turnUid ? { turnUid: action.turnUid } : {}),
      botId: action.botId,
      tool: action.tool,
      blockSeq: action.blockSeq,
      now,
    });
  } else if (action.type === 'segment_finalize') {
    if (action.prevMsgId > 0) {
      if (action.flushedKind === 'empty_discarded') {
        sink.removeMessage(convId, action.prevMsgId);
      } else {
        sink.finalizeStreamingMsg(convId, {
          msgId: action.prevMsgId,
          turnId: action.turnId,
          ...(action.turnUid ? { turnUid: action.turnUid } : {}),
          botId: action.botId,
          msgStatus: 'done',
          isSegment: true,
          finishedAtMs: now,
        });
      }
      // BF-653: Clear any stale {id:0} optimistic placeholder before starting the next segment (prevents 2+ steer duplicate bubbles).
      sink.removeOptimisticPlaceholder(convId);
    }
    // BF-643-N2: Even when nextMsgId === 0 (turn_segment_reset without next_msg_id),
    // ensure a fresh live streaming placeholder for the continuing turnUid!
    sink.ensureStreamingMessage({
      convId,
      msgId: action.nextMsgId,
      ...(action.nextMsgUid ? { msgUid: action.nextMsgUid } : {}),
      convSeq: action.nextConvSeq ?? 0,
      turnId: action.turnId,
      ...(action.turnUid ? { turnUid: action.turnUid } : {}),
      botId: action.botId,
      now,
    });
  } else if (action.type === 'terminal') {
    sink.finalizeStreamingMsg(convId, {
      msgId: action.msgId,
      ...(action.msgUid ? { msgUid: action.msgUid } : {}),
      convSeq: action.convSeq,
      turnId: action.turnId,
      ...(action.turnUid ? { turnUid: action.turnUid } : {}),
      botId: action.botId,
      msgStatus: action.msgStatus,
      finishedAtMs: action.finishedAtMs,
      elapsedMs: action.elapsedMs,
      cancelled: action.cancelled,
      ...(action.abortReason ? { abortReason: action.abortReason } : {}),
      errorCode: action.errorCode,
      errorMessage: action.errorMessage,
    });
  }
}
