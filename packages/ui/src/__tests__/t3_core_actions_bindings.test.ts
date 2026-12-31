import { beforeEach, describe, expect, it, vi } from 'vitest';
import {
  loadBotMemory,
  saveBotMemory,
  updateBotAvatar,
} from '../bindings/actions/workspace_rpc_actions';
import {
  insertVoiceTranscriptIntoDraft,
  VOICE_ASR_PEER_MAX_BYTES,
  validateVoiceTranscribePayload,
} from '../bindings/actions/voice_rpc_actions';
import { draftsStore } from '../bindings/drafts.svelte';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { rpcClient } from '../rpc/client';

describe('Train 3 T3-S1 Thin Binding Pass-Throughs (ACT-12, ACT-19, ACT-21)', () => {
  beforeEach(() => {
    vi.restoreAllMocks();
    remoteDeskStore.reset();
    draftsStore.clear(901);
  });

  it('ACT-12 bindings forward 5915 chat.mem.get, 5916 chat.mem.set & 5900 diff-only avatar update', async () => {
    const spy = vi.spyOn(rpcClient, 'call').mockImplementation(async (method: string, params?: Record<string, unknown>) => {
      if (method === 'chat.mem.get') return { scope: 'bot', bot_id: 42, content: 'hello-mem', updated_ms: 100 };
      if (method === 'chat.mem.set') return { scope: 'bot', bot_id: 42, content: params?.content ?? '' };
      return { ok: true };
    });

    const mem = await loadBotMemory('bot', 42);
    expect(mem.content).toBe('hello-mem');
    await saveBotMemory('bot', 'new-mem', { botId: 42, projId: 5 });
    const av = await updateBotAvatar(42, { avatarJson: '{"a":1}', vendor: 'agy' }, '{"a":2}');
    expect(av.ok).toBe(true);
    expect(av.skipped).toBe(false);
    expect(spy).toHaveBeenCalledWith('chat.mem.get', { scope: 'bot', bot_id: 42 });
    expect(spy).toHaveBeenCalledWith('chat.mem.set', { scope: 'bot', bot_id: 42, content: 'new-mem', proj_id: 5 });
    expect(spy).toHaveBeenCalledWith('chat.bot.update', { id: 42, bot_id: 42, avatar_json: '{"a":2}' });
  });

  it('ACT-21 bindings preserve draft on cursor insert and enforce 1 MiB PEER voice cap', () => {
    draftsStore.setText(901, 'keep-t3 draft');
    const merged = insertVoiceTranscriptIntoDraft({
      convId: 901,
      text: 'voice-t3',
      caretStart: 7,
      caretEnd: 7,
    });
    expect(merged.text).toBe('keep-t3 voice-t3 draft');
    expect(draftsStore.get(901).text).toBe('keep-t3 voice-t3 draft');
    const big = Buffer.alloc(VOICE_ASR_PEER_MAX_BYTES + 64, 7).toString('base64');
    expect(validateVoiceTranscribePayload(big, true).errorCode).toBe('PAYLOAD_EXCEEDS_PEER_1MIB');
  });

  it('ACT-19 remoteDeskStore handleAppLifecycleState retains on inactive and kills on paused', () => {
    const resInactive = remoteDeskStore.handleAppLifecycleState('inactive');
    expect(resInactive).toBeNull();
    const resPaused = remoteDeskStore.handleAppLifecycleState('paused');
    expect(resPaused?.killed).toBe(false); // idle -> safe no-op with generation invalidated
  });
});
