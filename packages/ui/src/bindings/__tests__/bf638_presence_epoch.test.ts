import { afterEach, describe, expect, it } from 'vitest';
import {
  comparePresenceVersion,
  isBotPresenceBusy,
  presenceStore,
  type BotPresenceState,
} from '../presence.svelte';

describe('BF-638 P0-10 & P0-5: Presence (boot_epoch, presence_seq) total order & 7 busy codes', () => {
  afterEach(() => {
    presenceStore.byBot = {};
  });

  it('higher boot_epoch with seq=1 overrides lower boot_epoch with seq=99, and lower boot_epoch is dropped', () => {
    expect(comparePresenceVersion(2000, 1, 1000, 99)).toBe(1);
    expect(comparePresenceVersion(1000, 999, 2000, 1)).toBe(-1);

    const botId = 501;
    expect(
      presenceStore.ingestTopicBot({
        bot_id: botId,
        state_name: 'THINKING',
        boot_epoch: 1000,
        presence_seq: 99,
      }),
    ).toBe(true);
    expect(presenceStore.get(botId).bootEpoch).toBe(1000);
    expect(presenceStore.get(botId).presenceSeq).toBe(99);

    // Peer restarts with newer boot_epoch=2000 and presence_seq=1 -> MUST override!
    expect(
      presenceStore.ingestTopicBot({
        bot_id: botId,
        state_name: 'STREAMING',
        boot_epoch: 2000,
        presence_seq: 1,
      }),
    ).toBe(true);
    expect(presenceStore.get(botId).state).toBe('STREAMING');
    expect(presenceStore.get(botId).bootEpoch).toBe(2000);
    expect(presenceStore.get(botId).presenceSeq).toBe(1);

    // Stale packet from old boot_epoch=1000 with higher seq=500 -> MUST be dropped!
    expect(
      presenceStore.ingestTopicBot({
        bot_id: botId,
        state_name: 'IDLE',
        boot_epoch: 1000,
        presence_seq: 500,
      }),
    ).toBe(false);
    expect(presenceStore.get(botId).state).toBe('STREAMING');
  });

  it('same boot_epoch requires > on TOPIC_BOT push and inclusive >= on applySnapshotPresence', () => {
    const botId = 502;
    presenceStore.ingestTopicBot({
      bot_id: botId,
      state_name: 'THINKING',
      boot_epoch: 500,
      presence_seq: 10,
    });

    // Same seq on push is ignored when not locally cleared
    expect(
      presenceStore.ingestTopicBot({
        bot_id: botId,
        state_name: 'IDLE',
        boot_epoch: 500,
        presence_seq: 10,
      }),
    ).toBe(false);
    expect(presenceStore.get(botId).state).toBe('THINKING');

    // Same seq on snapshot is accepted (>=)
    presenceStore.applySnapshotPresence([
      { bot_id: botId, state_name: 'TOOL_CALLING', boot_epoch: 500, presence_seq: 10 },
    ]);
    expect(presenceStore.get(botId).state).toBe('TOOL_CALLING');
  });

  it('isBotPresenceBusy covers all 7 busy codes (QUEUED..WAITING_USER) and clearLocalBusy preserves WAITING_USER/ERROR/PAUSED/OFFLINE', () => {
    const busyStates: BotPresenceState[] = [
      'QUEUED',
      'STARTING',
      'STREAMING',
      'CANCELLING',
      'THINKING',
      'TOOL_CALLING',
      'WAITING_USER',
    ];
    for (const s of busyStates) {
      expect(isBotPresenceBusy(s)).toBe(true);
    }
    for (const s of ['IDLE', 'PAUSED', 'ERROR', 'OFFLINE'] as BotPresenceState[]) {
      expect(isBotPresenceBusy(s)).toBe(false);
    }

    for (const [idx, s] of (['WAITING_USER', 'ERROR', 'PAUSED', 'OFFLINE'] as BotPresenceState[]).entries()) {
      const botId = 600 + idx;
      presenceStore.ingestTopicBot({ bot_id: botId, state_name: s, boot_epoch: 10, presence_seq: 1 });
      presenceStore.clearLocalBusy(botId);
      expect(presenceStore.get(botId).state).toBe(s);
    }
  });
});
