import { afterEach, describe, expect, it } from 'vitest';
import { pushRouter, TOPICS } from '../../rpc/push_router';
import { chatStore } from '../chat.svelte';
import { findExistingMessageForPush } from '../chat_store_reset';
import { projectQueuedMessages, upsertOrderedMessage } from '../chat_stream_merge';
import { ensureStreamingMessageInList, finalizeStreamingMsgInList, insertOptimisticPlaceholderInList } from '../chat_stream_merge';
import type { ChatMessage } from '../chat_types';
import { draftsStore } from '../drafts.svelte';
import { streamStore } from '../stream.svelte';
import { buildConvTimeline } from '../../components/chat/chat_timeline_merge';
import { mockRpcTransport } from '../../__tests__/test_harness';

function makeMsg(overrides: Partial<ChatMessage>): ChatMessage {
  return {
    id: 0,
    convId: 9101,
    convSeq: 0,
    senderRole: 'user',
    senderName: '我',
    content: 'hello',
    queueState: 'SENT',
    msgStatus: 'done',
    status: 'SENT',
    createdAtMs: 1_700_000_000_000,
    ...overrides,
  };
}

describe('BF-643 P0 each_key_duplicate: upsertOrderedMessage multi-match dedup', () => {
  afterEach(() => {
    draftsStore.clearAll();
    streamStore.clearConv(9101);
    chatStore.messagesByConv = {};
    chatStore.queuedByConv = {};
    mockRpcTransport(null);
  });

  it('merges optimistic {id:0, clientMsgId} and early TOPIC_MSG {id:N, clientMsgId:""} into a single entry on RPC ack without clobbering server status', () => {
    const serverFirst = makeMsg({
      id: 501,
      convSeq: 1,
      msgUid: 'msg_u501',
      clientMsgId: '',
      queueState: 'DISPATCHED',
      status: 'DISPATCHED',
      fedTurnId: 42,
      content: '首条消息',
    });
    const optimistic = makeMsg({
      id: 0,
      convSeq: 0,
      clientMsgId: 'cli-first-1',
      queueState: 'SENT',
      status: 'SENT',
      steered: true,
      attachments: [{ id: 'att-1', kind: 'image', name: 'a.png', mime: 'image/png', size: 128 }],
      content: '首条消息',
    });
    const rpcAck = makeMsg({
      id: 501,
      convSeq: 1,
      clientMsgId: 'cli-first-1',
      queueState: 'SENT',
      status: 'SENT',
      content: '首条消息',
    });

    const { list, merged } = upsertOrderedMessage([serverFirst, optimistic], rpcAck, {
      explicitStatus: false,
    });
    expect(list).toHaveLength(1);
    expect(merged.id).toBe(501);
    expect(merged.convSeq).toBe(1);
    expect(merged.msgUid).toBe('msg_u501');
    expect(merged.clientMsgId).toBe('cli-first-1');
    expect(merged.queueState).toBe('DISPATCHED');
    expect(merged.fedTurnId).toBe(42);
    expect(merged.steered).toBe(true);
    expect(merged.attachments).toHaveLength(1);

    const rows = buildConvTimeline(list);
    expect(rows.map((r) => r.key)).toEqual(['msg:501']);
  });

  it('eliminates duplicate id:N even when optimistic entry precedes server entry in existingList (each_key_duplicate root repro)', () => {
    const optimisticFirst = makeMsg({
      id: 0,
      convSeq: 0,
      clientMsgId: 'cli-race-2',
      content: 'hi',
    });
    const serverSecond = makeMsg({
      id: 502,
      convSeq: 0,
      clientMsgId: '',
      queueState: 'QUEUED',
      status: 'QUEUED',
      content: 'hi',
    });
    const rpcAck = makeMsg({
      id: 502,
      convSeq: 2,
      clientMsgId: 'cli-race-2',
      queueState: 'SENT',
      status: 'SENT',
      content: 'hi',
    });

    const { list } = upsertOrderedMessage([optimisticFirst, serverSecond], rpcAck, {
      explicitStatus: false,
    });
    expect(list).toHaveLength(1);
    expect(list[0]?.id).toBe(502);
    expect(list[0]?.convSeq).toBe(2);
    expect(list[0]?.clientMsgId).toBe('cli-race-2');
    expect(list[0]?.queueState).toBe('QUEUED');

    // BF-661-FE: QUEUED messages live exclusively in ChatOfflinePendingBar (0 duplicate timeline bubble)
    // and appear once in buildConvTimeline after transitioning to DISPATCHED.
    expect(projectQueuedMessages(list).map((m) => m.id)).toEqual([502]);
    expect(buildConvTimeline(list)).toEqual([]);
    const dispatchedRows = buildConvTimeline([{ ...list[0]!, queueState: 'DISPATCHED', status: 'DISPATCHED' }]);
    const keys = dispatchedRows.map((r) => r.key);
    expect(keys).toEqual(['msg:502']);
    expect(new Set(keys).size).toBe(keys.length);
  });

  it('collapses transitive multi-match chains across msgUid/id/clientMsgId/convSeq without dropping unrelated messages', () => {
    const unrelated = makeMsg({ id: 499, convSeq: 1, clientMsgId: 'cli-other', content: 'other' });
    const stubOpt = makeMsg({ id: 0, convSeq: 0, clientMsgId: 'cli-chain', content: 'chain' });
    const serverById = makeMsg({ id: 503, convSeq: 0, msgUid: 'u-503', clientMsgId: '', content: 'chain' });
    const serverByUid = makeMsg({ id: 0, convSeq: 3, msgUid: 'u-503', clientMsgId: '', content: 'chain' });
    const incoming = makeMsg({ id: 503, convSeq: 0, clientMsgId: 'cli-chain', content: 'chain' });

    const { list } = upsertOrderedMessage([unrelated, stubOpt, serverById, serverByUid], incoming);
    expect(list).toHaveLength(2);
    expect(list.map((m) => m.id)).toEqual([499, 503]);
    expect(list[1]?.convSeq).toBe(3);
    expect(list[1]?.msgUid).toBe('u-503');
    expect(list[1]?.clientMsgId).toBe('cli-chain');
  });

  it('end-to-end sendMessage race: early TOPIC_MSG without client_msg_id + RPC ack yields 1 user row and 0 duplicate timeline keys', async () => {
    const convId = 9101;
    chatStore.init();
    chatStore.conversations = [
      {
        id: convId,
        projId: 1,
        title: 'PureFastlaneQC',
        isGroup: false,
        dissolved: false,
        memberBotIds: [88],
        unreadCount: 0,
        pinned: false,
      },
    ];

    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.send') {
        // Server broadcasts TOPIC_MSG before RPC ack, omitting client_msg_id (empty string)
        await pushRouter.handleMessage({
          topic: TOPICS.TOPIC_MSG,
          seq: 1,
          payload: {
            event: 'msg_created',
            kind: 'msg_created',
            id: 601,
            msg_id: 601,
            conv_id: convId,
            conv_seq: 1,
            sender_type: 'human',
            client_msg_id: '',
            body_text: '首条实测消息',
            queue_state: 'DISPATCHED',
          },
        });
        return {
          ok: true,
          result: {
            msg_id: 601,
            conv_seq: 1,
            turn_id: 77,
          },
        };
      }
      return { ok: true, result: { ok: true } };
    });

    const sent = await chatStore.sendMessage(convId, '首条实测消息', { botId: 88 });
    expect(sent.id).toBe(601);

    const msgs = chatStore.getMessages(convId);
    const userMsgs = msgs.filter((m) => m.senderRole === 'user');
    expect(userMsgs).toHaveLength(1);
    expect(userMsgs[0]?.id).toBe(601);
    expect(userMsgs[0]?.convSeq).toBe(1);
    expect(userMsgs[0]?.clientMsgId).toBeTruthy();

    const rows = buildConvTimeline(msgs, streamStore.get(convId));
    const keys = rows.map((r) => r.key);
    expect(new Set(keys).size).toBe(keys.length);
    expect(keys.filter((k) => k === 'msg:601')).toHaveLength(1);

    // Empty client_msg_id must NOT match unrelated messages whose clientMsgId is ""
    const existingOther = makeMsg({ id: 600, convSeq: 1, clientMsgId: '' });
    const hit = findExistingMessageForPush([existingOther], { client_msg_id: '' }, 602, 2);
    expect(hit).toBeUndefined();
  });

  it('commitStreamingUpdate deduplicates when streaming placeholder upgrades to an already-present msgId', () => {
    const convId = 9101;
    let list = insertOptimisticPlaceholderInList([], { convId, botId: 88 });
    // Pre-existing persisted assistant entry with same id: 701
    list = [
      ...list,
      makeMsg({
        id: 701,
        convId,
        convSeq: 2,
        senderRole: 'assistant',
        senderBotId: 88,
        senderName: 'Bot',
        content: 'streamed',
        msgStatus: 'streaming',
        turnId: 90,
      }),
    ];
    list = ensureStreamingMessageInList(list, {
      convId,
      msgId: 701,
      convSeq: 2,
      turnId: 90,
      botId: 88,
    });
    list = finalizeStreamingMsgInList(list, {
      convId,
      msgId: 701,
      convSeq: 2,
      turnId: 90,
      botId: 88,
      msgStatus: 'done',
    });
    const rows = buildConvTimeline(list);
    const keys = rows.map((r) => r.key);
    expect(keys).toEqual(['msg:701']);
    expect(new Set(keys).size).toBe(keys.length);
  });
});
