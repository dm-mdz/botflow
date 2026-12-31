import { describe, expect, it } from 'vitest';
import {
  createDraftVersionState,
  findConfirmedMessageByClientMsgId,
  settleInFlightSendAgainstDraft,
  updateDraftText,
  createChatReadingAnchorStore,
  deriveResponsiveShellMode,
} from '@botflow/core';

describe('T4-S1 Q4c Pending-Disconnect Rotation & Separate 5910/5926 Reconciliation Contract', () => {
  it('preserves user draft edit and non-tail reading anchor across 5910 pre-ACK disconnect & rotation', () => {
    const anchorStore = createChatReadingAnchorStore();
    anchorStore.save({
      convId: 10,
      msgKey: 'msg:101',
      msgId: 101,
      topOffsetPx: 42,
      offsetRatio: 0.12,
      pinnedToBottom: false,
    });

    const initialDraft = updateDraftText(createDraftVersionState(1, 5, 10), 'pending-5910-payload');
    const inFlight5910 = {
      kind: 'send' as const,
      connEpoch: 1,
      projId: 5,
      convId: 10,
      reqVersion: 1,
      draftRev: initialDraft.draftRev,
      clientMsgId: 'cmid-5910-pre-ack',
    };

    const modes = [
      deriveResponsiveShellMode({ width: 390, height: 844, orientation: 'portrait' }, true),
      deriveResponsiveShellMode({ width: 844, height: 390, orientation: 'landscape' }, true),
      deriveResponsiveShellMode({ width: 390, height: 844, orientation: 'portrait' }, true),
    ];
    expect(modes).toEqual(['phone_portrait', 'three_pane', 'phone_portrait']);
    expect(anchorStore.get(10)?.msgKey).toBe('msg:101');

    const editedDraft = updateDraftText(initialDraft, 'user-edit-during-core-restart');
    const sameEpochLateAck = settleInFlightSendAgainstDraft(editedDraft, inFlight5910, { ok: true });
    expect(sameEpochLateAck.clearDraft).toBe(false);
    expect(sameEpochLateAck.preserveNewDraft).toBe(true);
    expect(sameEpochLateAck.staleReason).toBe('draft_rev_advanced');
    expect(sameEpochLateAck.nextState.text).toBe('user-edit-during-core-restart');

    const nextEpochLateAck = settleInFlightSendAgainstDraft(
      { ...editedDraft, connEpoch: 2 },
      inFlight5910,
      { ok: true },
    );
    expect(nextEpochLateAck.clearDraft).toBe(false);
    expect(nextEpochLateAck.staleReason).toBe('conn_epoch_mismatch');
    expect(nextEpochLateAck.nextState.text).toBe('user-edit-during-core-restart');
  });

  it('reconciles uncertain 5910 strictly by client_msg_id and isolates separate 5926 slash drafts', () => {
    const history = [
      { id: 1, convSeq: 1, clientMsgId: 'seed-1' },
      { id: 2, convSeq: 2, clientMsgId: 'cmid-5910-pre-ack' },
    ];
    expect(findConfirmedMessageByClientMsgId(history, 'cmid-5910-pre-ack')?.id).toBe(2);
    expect(findConfirmedMessageByClientMsgId(history, 'cmid-missing')).toBeNull();

    const slashDraft = updateDraftText(createDraftVersionState(2, 5, 10), '/history');
    const inFlight5926 = {
      kind: 'slash' as const,
      connEpoch: 2,
      projId: 5,
      convId: 10,
      reqVersion: 2,
      draftRev: slashDraft.draftRev,
      clientMsgId: 'cmid-slash-5926',
    };
    const editedAfterSlash = updateDraftText(slashDraft, 'new-text-after-slash-disconnect');
    const settleSlash = settleInFlightSendAgainstDraft(
      { ...editedAfterSlash, connEpoch: 3 },
      inFlight5926,
      { ok: true },
    );
    expect(settleSlash.clearDraft).toBe(false);
    expect(settleSlash.preserveNewDraft).toBe(true);
    expect(settleSlash.staleReason).toBe('conn_epoch_mismatch');
    expect(settleSlash.nextState.text).toBe('new-text-after-slash-disconnect');
  });
});
