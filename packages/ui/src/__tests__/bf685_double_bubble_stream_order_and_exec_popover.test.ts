import { fireEvent, render, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { findExistingMessageForPush } from '../bindings/chat_store_reset';
import { compareOrderedChatMessages as compare, isSameOrderedMessage, upsertOrderedMessage } from '../bindings/chat_stream_merge';
import { normalizeSendMessageAck } from '../bindings/chat_send_actions';
import { mergeHistoryWithLiveStreamingInList as history } from '../bindings/chat_stream_merge';
import type { ChatMessage } from '../bindings/chat_types';
import { clusterStore } from '../bindings/cluster.svelte';
import { normalizeClusterNode } from '../bindings/cluster_helpers';
import { normalizeBot } from '../bindings/workspace_normalizers';
import { workspaceStore } from '../bindings/workspace.svelte';
import { buildConvTimeline } from '../components/chat/chat_timeline_merge';
import ComposerModelPopover from '../components/chat/ComposerModelPopover.svelte';

const time = 1_700_000_000_000;
function row(fields: Partial<ChatMessage> = {}): ChatMessage {
  return { id: 0, convSeq: 0, convId: 5, content: 'ok', createdAtMs: time,
    senderName: 'user', senderRole: 'user', status: 'SENT', msgStatus: 'done', ...fields };
}
const local = row({ id: 7, convSeq: 2, msgUid: ' shared ', clientMsgId: 'c1' });
const opt = row({ clientMsgId: 'c1' });
const ack = (existingList: ChatMessage[]) => normalizeSendMessageAck({
  convId: 5, clientMsgId: 'c1', trimmed: 'ok', existingList, activeStream: null,
  res: { msg_id: 1007, msg_uid: 'shared', client_msg_id: 'c1', conv_seq: 2 },
}).sent;
const stream = row({ id: 11, convSeq: 4, senderRole: 'assistant', content: 'partial',
  turnId: 8, msgStatus: 'streaming' });

describe('BF685 local and primary identities', () => {
  it('retains follower ID for ack after sync and promotes it when sync arrives last', () => {
    const early = ack([opt, local]);
    expect(early.id).toBe(7);
    expect(early.msgUid).toBe('shared');
    expect(upsertOrderedMessage([opt, local], early).list.map(m => m.id)).toEqual([7]);
    const primary = ack([opt]);
    expect(primary.id).toBe(1007);
    const noCid = { ...local, clientMsgId: undefined };
    expect(upsertOrderedMessage([primary], noCid).list.map(m => m.id)).toEqual([7]);
    expect(findExistingMessageForPush([primary], { msg_uid: ' shared ' }, 7, 2)).toBe(primary);
    expect(findExistingMessageForPush([primary], { client_msg_id: ' c1 ' }, 7, 2)).toBe(primary);
    expect(history([primary], [noCid], { active: true }).map(m => m.id)).toEqual([7]);
    expect(isSameOrderedMessage(row({ id: 4, msgUid: ' ' }), row({ id: 5, msgUid: ' ' }))).toBe(false);
  });

  it('claims at most one FIFO optimistic user per unkeyed push and never consumes a second send', () => {
    const a = row({ clientMsgId: 'z1' });
    const b = row({ clientMsgId: 'a2', createdAtMs: time + 20 });
    const server = row({ id: 9, convSeq: 3, createdAtMs: time + 30 });
    const first = upsertOrderedMessage([b, a], server);
    expect(first.merged.clientMsgId).toBe('z1');
    expect(first.list.map(m => m.clientMsgId)).toEqual(['z1', 'a2']);
    expect(upsertOrderedMessage([server], b).list).toHaveLength(2);
    expect(upsertOrderedMessage(first.list, server).list).toHaveLength(2);
    expect(upsertOrderedMessage(first.list, { ...server, id: 10, convSeq: 4 }).list.map(m => m.id)).toEqual([9, 10]);
    expect(history([a, b], [server]).map(m => m.id)).toEqual([9, 0]);
    expect(history([server, b], [server])).toHaveLength(2);
    expect(history([a, b], [{ ...server, clientMsgId: 'a2' }]).map(m => m.clientMsgId)).toEqual(['a2', 'z1']);
  });

  it('rejects stale, withdrawn, cross-conversation, mismatched-key and older-sequence fallback', () => {
    const server = row({ id: 12, convSeq: 4 });
    for (const patch of [{ createdAtMs: time - 60001 }, { createdAtMs: 0 }, { convId: 6 },
      { status: 'WITHDRAWN' as const }, { content: 'other' }, { senderRole: 'assistant' as const }]) {
      expect(upsertOrderedMessage([{ ...opt, ...patch }], server).list).toHaveLength(2);
    }
    expect(upsertOrderedMessage([opt], { ...server, clientMsgId: 'c2' }).list).toHaveLength(2);
    expect(upsertOrderedMessage([row({ id: 13, convSeq: 5 }), opt], server).list).toHaveLength(3);
    expect(upsertOrderedMessage([opt, row({ id: 13, convSeq: 5, status: 'QUEUED' })], server).list).toHaveLength(3);
    expect(upsertOrderedMessage([stream, opt], row({ id: 10, convSeq: 3 })).list.map(m => m.id)).toEqual([10, 11]);
    expect(upsertOrderedMessage([row({ content: '' })], { ...server, content: '' }).list).toHaveLength(2);
  });

  it('keeps longer streaming content across a reconnect with different local IDs', () => {
    const merged = history([{ ...stream, id: 1001, msgUid: ' xyz ' }],
      [{ ...stream, msgUid: 'xyz', content: 'pa' }], { active: true });
    expect(merged).toHaveLength(1);
    expect(merged[0]).toMatchObject({ id: 11, content: 'partial' });
  });

  it('orders optimistic, unsequenced placeholder and queued rows transitively', () => {
    const placeholder = { ...stream, id: 0, convSeq: 0, clientMsgId: 'active-stream-5' };
    const queued = row({ id: 3, convSeq: 1, status: 'QUEUED' });
    const rows = [queued, opt, stream, placeholder, local, row({ id: -1 }), row({ senderRole: 'system' })];
    expect([queued, placeholder, opt, stream].sort(compare)).toEqual([stream, opt, placeholder, queued]);
    for (const a of rows) for (const b of rows) {
      expect(Math.sign(compare(a, b)) + Math.sign(compare(b, a))).toBe(0);
      for (const c of rows) if (compare(a, b) <= 0 && compare(b, c) <= 0) {
        expect(compare(a, c)).toBeLessThanOrEqual(0);
      }
    }
    const active = { active: true, turnId: 8, convId: 5, activeMsgId: 11, activeConvSeq: 4,
      botId: 1, phase: 'thinking' as const, phaseLabel: '', startedAtMs: time, plan: [],
      contextUsed: 0, contextSize: 0, contextRatio: 0, ttftMs: 0, tps: 0, cacheHitRate: 0 };
    expect(buildConvTimeline([stream, opt, queued], active).map(m => m.id)).toEqual([0, 11]);
    expect(buildConvTimeline([stream, row({ id: 12, convSeq: 5, status: 'DISPATCHED' })], active)
      .map(m => m.id)).toEqual([11, 12]);
  });
});

describe('BF685 device list recovery', () => {
  afterEach(() => { vi.restoreAllMocks(); });
  const props = { open: true, botId: 31, catalog: [], currentVendor: null, selectedVendor: 'claude' as const,
    selectedModel: '', selectedTier: '', onPickModel: () => {} };
  it('displays a managed-only current computer without enabling it or hiding retry', async () => {
    workspaceStore.bots = [normalizeBot({ id: 31, proj_id: 1, name: 'Worker' })];
    clusterStore.status.localDeviceId = 'local';
    clusterStore.nodes = [normalizeClusterNode({
      device_id: 'local', online: true, bot_cap: 'managed_only', role_tier: 30,
    }, 'local', 'local')];
    vi.spyOn(clusterStore, 'refreshCluster').mockResolvedValue(undefined);
    const view = render(ComposerModelPopover, props);
    await fireEvent.click(view.getByTestId('composer-exec-device-toggle'));
    expect((view.getByTestId('composer-exec-device-item-local') as HTMLButtonElement).disabled).toBe(true);
    expect(view.getByTestId('composer-exec-device-refresh-btn')).toBeTruthy();
  });

  it('keeps refresh reachable after failure and ignores a late completion for a previous bot', async () => {
    workspaceStore.bots = [31, 32].map(id => normalizeBot({ id, proj_id: 1, name: 'Worker' }));
    clusterStore.nodes = [];
    let first!: () => void, second!: () => void;
    const refresh = vi.spyOn(clusterStore, 'refreshCluster')
      .mockImplementationOnce(() => new Promise<void>(r => { first = r; }))
      .mockImplementationOnce(() => new Promise<void>(r => { second = r; }))
      .mockRejectedValueOnce(new Error('offline'));
    const view = render(ComposerModelPopover, props);
    await fireEvent.click(view.getByTestId('composer-exec-device-toggle'));
    const button = () => view.getByTestId('composer-exec-device-refresh-btn') as HTMLButtonElement;
    expect(button().disabled).toBe(true);
    await view.rerender({ ...props, botId: 32 });
    first();
    await Promise.resolve();
    await Promise.resolve();
    expect(button().disabled).toBe(true);
    second();
    await waitFor(() => expect(button().disabled).toBe(false));
    await fireEvent.click(button());
    await waitFor(() => expect(button().disabled).toBe(false));
    expect(refresh).toHaveBeenCalledTimes(3);
    expect(refresh).toHaveBeenLastCalledWith(32);
  });
});
