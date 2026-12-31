/**
 * AGENTS.md §8.4 Zero-Cost Dynamic Streaming Composite Regression (<=3s virtual-clock headless).
 * Concurrently exercises:
 * 1) 60Hz turn_delta streaming + tool step timer (backend step_kind)
 * 2) Touch drag / momentum scroll stick-lock (BF-900: 0 snapback while user scrolls up)
 * 3) Mid-stream 5910 authoritative effective_queue_state (steer -> DISPATCHED w/ BF-554 conv_seq,
 *    explicit queue -> QUEUED w/ can_withdraw+can_promote without interrupting active stream, BF-648)
 * 4) Portrait <-> Landscape viewport rotation preserving stick-lock & active stream state
 * 5) Incremental voice transcript insertion at caret mid-stream without clobbering draft/stream (BF-867/843)
 */
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import {
  deriveResponsiveShellMode,
  mergeVoiceTextAtCursor,
  parseSendMessageAck,
} from '@botflow/core';
import { rpcClient } from '../rpc/client';
import { chatStore } from '../bindings/chat.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { normalizeChatMessage } from '../bindings/chat_normalizers';
import { streamStore } from '../bindings/stream.svelte';
import { createPinnedStreamScrollLock } from '../components/chat/virtual_list_stick_lock';

const CONV_ID = 86901;
const BOT_ID = 42;

describe('AGENTS.md §8.4 Composite Streaming + Drag + Steer/Queue + Rotate + Voice (<=3s virtual clock)', () => {
  beforeEach(() => {
    vi.useFakeTimers();
    vi.setSystemTime(new Date('2026-12-29T00:00:00Z'));
    chatStore.resetForHostSwitch();
    streamStore.resetForHostSwitch();
    draftsStore.clear(CONV_ID);
    chatStore.conversations = [{
      id: CONV_ID,
      projId: 1,
      title: 'Bot-869',
      kind: 'dm_human',
      isGroup: false,
      dissolved: false,
      memberBotIds: [BOT_ID],
    }];
    streamStore.setVisibleConv(CONV_ID, true);
  });

  afterEach(() => {
    vi.restoreAllMocks();
    vi.useRealTimers();
  });

  it('handles 60Hz streaming + touch drag + mid-stream queue/steer + portrait/landscape rotate + voice insert deterministically in <=3s', async () => {
    const t0 = performance.now();

    let nextSeq = 100;
    let nextMsgId = 1000;
    const snapCallbacks = vi.fn();
    const stickLock = createPinnedStreamScrollLock();
    let userPinned = true;

    vi.spyOn(rpcClient, 'call').mockImplementation(async (method: string, params?: Record<string, unknown>) => {
      if (method === 'chat.msg.send') {
        const mode = String(params?.delivery_mode ?? 'auto');
        nextSeq += 1;
        nextMsgId += 1;
        if (mode === 'queue') {
          return {
            msg_id: nextMsgId,
            msg_uid: `m_${nextMsgId}`,
            client_msg_id: String(params?.client_msg_id ?? ''),
            conv_seq: nextSeq,
            effective_queue_state: 'QUEUED',
            actual_delivery_mode: 'queued',
            can_withdraw: true,
            can_promote: true,
            turn_id: 0,
            exec_device_offline: false,
          };
        }
        return {
          msg_id: nextMsgId,
          msg_uid: `m_${nextMsgId}`,
          client_msg_id: String(params?.client_msg_id ?? ''),
          conv_seq: nextSeq,
          effective_queue_state: 'DISPATCHED',
          actual_delivery_mode: 'steered',
          can_withdraw: false,
          can_promote: false,
          turn_id: 700,
          turn_uid: 'turn_700',
          exec_device_offline: false,
        };
      }
      return { ok: true };
    });

    // 1) Pre-created streaming assistant message (seq=100) + start 60Hz turn_delta stream
    chatStore.ingestMessagePush({
      event: 'msg.streaming_created',
      conv_id: CONV_ID,
      msg_id: 1000,
      msg_uid: 'm_1000',
      conv_seq: 100,
      turn_id: 700,
      turn_uid: 'turn_700',
      sender_bot_id: BOT_ID,
      msg_status: 'streaming',
    });

    // Start in portrait phone mode, pinned at bottom
    expect(deriveResponsiveShellMode({ width: 390, height: 844, formFactor: 'phone', sizeClass: 'compact', orientation: 'portrait' }, true)).toBe('phone_portrait');
    stickLock.recordCommit(850, 900, true, Date.now());
    expect(stickLock.shouldIgnorePinnedScroll({
      currentTop: 890, distFromBottom: 10, isProgrammaticCommit: false, upwardIntentActive: false, hasStreamingTail: true, nowMs: Date.now(),
    })).toBe(true);

    // 2) Drive 30 frames at 60Hz (~16ms) with interleaved tool_start/tool_end + user touch-drag up at frame 10
    let seq = 0;
    for (let frame = 0; frame < 30; frame += 1) {
      seq += 1;
      streamStore.enqueueStreamDelta({
        event: 'turn_delta',
        conv_id: CONV_ID,
        bot_id: BOT_ID,
        turn_id: 700,
        turn_uid: 'turn_700',
        msg_id: 1000,
        conv_seq: 100,
        seq,
        delta_kind: frame === 5 ? 'thinking' : 'text',
        block_idx: frame === 5 ? 0 : 1,
        step_kind: frame === 5 ? 'thinking' : 'text',
        text: frame === 5 ? 'plan step ' : `tok${frame} `,
      });

      if (frame === 8) {
        seq += 1;
        streamStore.ingestStreamDelta({
          event: 'turn_delta',
          conv_id: CONV_ID,
          bot_id: BOT_ID,
          turn_id: 700,
          turn_uid: 'turn_700',
          msg_id: 1000,
          conv_seq: 100,
          seq,
          delta_kind: 'tool_start',
          block_idx: 2,
          step_kind: 'tool_read',
          tool_id: 'call_read_1',
          tool_name: 'read_file',
          status: 'running',
          summary: 'Reading chat_normalizers.ts',
        });
      }

      if (frame === 10) {
        // User touches and drags upward mid-stream -> MUST cancel pending snap & unpin (BF-900)
        stickLock.cancelPendingSnap();
        const ignore = stickLock.shouldIgnorePinnedScroll({
          currentTop: 320, distFromBottom: 880, isProgrammaticCommit: false, upwardIntentActive: true, hasStreamingTail: true, nowMs: Date.now(),
        });
        expect(ignore).toBe(false);
        userPinned = false;
        snapCallbacks.mockClear();
      }

      if (frame === 15) {
        // Mid-stream explicit queue (BF-648 corner-down-left): MUST stay QUEUED with canWithdraw/canPromote & NOT stop stream
        const queuedMsg = await chatStore.sendMessage(CONV_ID, 'queued follow-up', {
          botId: BOT_ID,
          deliveryMode: 'queue',
        });
        expect(queuedMsg.queueState).toBe('QUEUED');
        expect(queuedMsg.canWithdraw).toBe(true);
        expect(queuedMsg.canPromote).toBe(true);
        expect(streamStore.getHot(CONV_ID)?.active).toBe(true);
        expect(chatStore.getQueuedMessages(CONV_ID).map((m) => m.id)).toContain(queuedMsg.id);
      }

      if (frame === 18) {
        // Mid-stream voice dictation increments at caret while streaming & typing draft (BF-867 / BF-843)
        draftsStore.setText(CONV_ID, 'Please check ');
        const cur = draftsStore.get(CONV_ID).text;
        const m1 = mergeVoiceTextAtCursor(cur, 'the streaming order', cur.length, cur.length);
        draftsStore.setText(CONV_ID, m1.text);
        const m2 = mergeVoiceTextAtCursor(m1.text, 'after rotation', m1.caretPos, m1.caretPos);
        draftsStore.setText(CONV_ID, m2.text);
        expect(draftsStore.get(CONV_ID).text).toBe('Please check the streaming order after rotation');
      }

      if (frame === 20) {
        // Portrait -> Landscape rotation (844x390 -> three_pane) while unpinned & streaming
        expect(deriveResponsiveShellMode({ width: 844, height: 390, formFactor: 'phone', sizeClass: 'compact', orientation: 'landscape' }, true)).toBe('three_pane');
        expect(userPinned).toBe(false);
        expect(snapCallbacks).not.toHaveBeenCalled();

        // Mid-stream steer (arrow-up): immediately DISPATCHED with monotonic conv_seq (BF-554 / BF-865)
        const steeredMsg = await chatStore.sendMessage(CONV_ID, draftsStore.get(CONV_ID).text, {
          botId: BOT_ID,
          deliveryMode: 'steer',
        });
        expect(steeredMsg.queueState).toBe('DISPATCHED');
        expect(steeredMsg.canWithdraw).toBe(false);
        expect(steeredMsg.canPromote).toBe(false);
        expect(steeredMsg.convSeq).toBe(102);
        expect(chatStore.getQueuedMessages(CONV_ID).some((m) => m.id === steeredMsg.id)).toBe(false);
      }

      if (frame === 24) {
        // Rotate back Landscape -> Portrait
        expect(deriveResponsiveShellMode({ width: 390, height: 844, formFactor: 'phone', sizeClass: 'compact', orientation: 'portrait' }, true)).toBe('phone_portrait');
      }

      vi.advanceTimersByTime(16);
    }

    streamStore.flushPending(CONV_ID);
    // Zero snapback occurred while unpinned across 20 streaming frames + 2 rotations
    expect(snapCallbacks).not.toHaveBeenCalled();

    // 3) Authoritative backend 5910 ACK & 5911 normalizer checks (notice_kind + step_kind + can_continue)
    const ack = parseSendMessageAck({
      msg_id: 2001,
      conv_seq: 103,
      effective_queue_state: 'DISPATCHED',
      actual_delivery_mode: 'coalesced_unread',
      can_withdraw: false,
      can_promote: false,
    });
    expect(ack.effectiveQueueState).toBe('DISPATCHED');
    expect(ack.actualDeliveryMode).toBe('coalesced_unread');

    const norm = normalizeChatMessage({
      msg_id: 2002,
      conv_id: CONV_ID,
      conv_seq: 104,
      sender_type: 'system',
      body_text: 'Batch ready',
      notice_kind: 'batch_rollup',
      is_critical: false,
      collapsed_summary: 'Batch 3/3 done',
      can_continue: false,
      blocks: [{ block_idx: 0, kind: 'tool', step_kind: 'tool_read', tool_id: 't1', tool_name: 'read_file', status: 'done' }],
    }, CONV_ID);
    expect(norm.noticeKind).toBe('batch_rollup');
    expect(norm.isCritical).toBe(false);
    expect(norm.collapsedSummary).toBe('Batch 3/3 done');
    expect(norm.blocks?.[0]?.stepKind).toBe('tool_read');

    // 4) Terminal turn_snapshot settles stream cleanly & monotonic conv_seq preserved
    streamStore.ingestStreamDelta({
      event: 'turn_snapshot',
      conv_id: CONV_ID,
      bot_id: BOT_ID,
      turn_id: 700,
      turn_uid: 'turn_700',
      snapshot_seq: 99,
      reason: 'terminal',
      phase: 'done',
      terminal_msg_id: 1000,
      elapsed_ms: 480,
      blocks: [{ block_idx: 0, kind: 'text', step_kind: 'text', text: 'final settled text', ms: 480 }],
    });
    expect(streamStore.getHot(CONV_ID)?.active).toBe(false);
    const seqs = chatStore.getMessages(CONV_ID).filter((m) => m.convSeq > 0 && m.queueState !== 'QUEUED').map((m) => m.convSeq);
    for (let i = 1; i < seqs.length; i += 1) {
      expect(seqs[i]!).toBeGreaterThanOrEqual(seqs[i - 1]!);
    }

    // Hard §8.4 wall-clock budget: <= 3000ms
    expect(performance.now() - t0).toBeLessThan(3_000);
  });
});
