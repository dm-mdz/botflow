import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { VOICE_ERR_EMPTY } from '@botflow/core/state/voice';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { draftsStore } from '../bindings/drafts.svelte';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import { createComposerAutosize } from '../components/chat/composer_autosize';
import CompactChatComposer from '../shells/compact/CompactChatComposer.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

let mockSessionId = 9130;

async function flushMicrotasks(): Promise<void> {
  for (let i = 0; i < 8; i += 1) {
    await Promise.resolve();
    await tick();
  }
}

describe('BF-913 Voice Hint Auto-Dismiss & BF-915 Voice Textarea Auto-Scroll', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    vi.useFakeTimers();
    mockSessionId = 9130;
    voiceAsrConfigStore.update({
      enabled: true,
      language: 'zh',
      formatBullets: false,
      lastError: null,
    });
    mockRpcTransport(async (req) => {
      if (req.method === 'voice.session.start') {
        return { ok: true, result: { ok: true, session_id: ++mockSessionId } };
      }
      if (req.method === 'voice.session.stop') {
        return { ok: true, result: { ok: true, session_id: mockSessionId, flushing: true } };
      }
      if (req.method === 'voice.session.cancel') {
        return { ok: true, result: { ok: true, cancelled: true } };
      }
      return { ok: true, result: { ok: true } };
    });
  });

  afterEach(() => {
    cleanup();
    vi.useRealTimers();
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('BF-913: Desktop ComposerBar auto-dismisses voice hint after 3500ms and clears early on typing or new recording', async () => {
    const view = render(ComposerBar, { convId: 9131 });
    await fireEvent.click(screen.getByTestId('composer-voice-btn'));
    await flushMicrotasks();

    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: mockSessionId, conv_id: 9131, state: 'idle', level: 0, speech_active: false, seg_seq: 0, final_text: '', warn_code: 0, err_code: VOICE_ERR_EMPTY },
    });
    await tick();
    expect(view.container.textContent).toContain('未检测到清晰人声');

    vi.advanceTimersByTime(3400);
    await tick();
    expect(view.container.textContent).toContain('未检测到清晰人声');

    vi.advanceTimersByTime(150);
    await tick();
    expect(view.container.textContent).not.toContain('未检测到清晰人声');

    // Early clear on typing
    await fireEvent.click(screen.getByTestId('composer-voice-btn'));
    await flushMicrotasks();
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: mockSessionId, conv_id: 9131, state: 'idle', level: 0, speech_active: false, seg_seq: 0, final_text: '', warn_code: 'EMPTY_TOO_SHORT', err_code: VOICE_ERR_EMPTY },
    });
    await tick();
    expect(view.container.textContent).toContain('说话时间太短');
    await fireEvent.input(screen.getByTestId('composer-textarea'), { target: { value: 'hello' } });
    await tick();
    expect(view.container.textContent).not.toContain('说话时间太短');

    // Early clear on starting new recording
    await fireEvent.click(screen.getByTestId('composer-voice-btn'));
    await flushMicrotasks();
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: mockSessionId, conv_id: 9131, state: 'idle', level: 0, speech_active: false, seg_seq: 0, final_text: '', warn_code: 0, err_code: VOICE_ERR_EMPTY },
    });
    await tick();
    expect(view.container.textContent).toContain('未检测到清晰人声');
    await fireEvent.click(screen.getByTestId('composer-voice-btn'));
    await flushMicrotasks();
    expect(view.container.textContent).not.toContain('未检测到清晰人声');
    view.unmount();
  });

  it('BF-913: Mobile CompactChatComposer & CompactVoiceCommandSheet auto-dismiss transient voice hints after 3500ms and clear on typing/tap', async () => {
    let draft = '';
    const comp = render(CompactChatComposer, {
      convId: 9132,
      draftText: draft,
      isStreaming: false,
      sending: false,
      sendError: null,
      modelChipLabel: 'GPT-5',
      permLabel: 'Default',
      onDraftChange: (v: string) => { draft = v; },
      onSend: vi.fn(),
      onStop: vi.fn(),
    });

    await fireEvent.click(screen.getByTestId('phone-composer-voice-btn'));
    await flushMicrotasks();
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: mockSessionId, conv_id: 9132, state: 'idle', level: 0, speech_active: false, seg_seq: 0, final_text: '', warn_code: 0, err_code: VOICE_ERR_EMPTY },
    });
    await tick();
    expect(screen.getByTestId('phone-composer-voice-hint').textContent).toContain('未检测到清晰人声');

    vi.advanceTimersByTime(3550);
    await tick();
    expect(screen.queryByTestId('phone-composer-voice-hint')).toBeNull();

    // Early clear on tap
    await fireEvent.click(screen.getByTestId('phone-composer-voice-btn'));
    await flushMicrotasks();
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: mockSessionId, conv_id: 9132, state: 'idle', level: 0, speech_active: false, seg_seq: 0, final_text: '', warn_code: 0, err_code: VOICE_ERR_EMPTY },
    });
    await tick();
    await fireEvent.click(screen.getByTestId('phone-composer-voice-hint'));
    await tick();
    expect(screen.queryByTestId('phone-composer-voice-hint')).toBeNull();
    comp.unmount();
  });

  it('BF-915: voice incremental & final transcript append auto-scrolls textarea to scrollHeight in Desktop ComposerBar, composer_autosize & Mobile CompactChatComposer', async () => {
    // 1. composer_autosize forceFollow overrides userScrolledUp for voice tail append
    const mockEl = document.createElement('textarea');
    mockEl.value = 'line\n'.repeat(30);
    Object.defineProperty(mockEl, 'scrollHeight', { configurable: true, value: 420 });
    Object.defineProperty(mockEl, 'clientHeight', { configurable: true, value: 120 });
    mockEl.scrollTop = 40;
    document.body.appendChild(mockEl);
    const handle = createComposerAutosize(mockEl);
    mockEl.dispatchEvent(new Event('scroll'));
    expect(handle.userScrolledUp).toBe(true);
    handle.ensureCaretVisible({ source: 'voice', caretPos: mockEl.value.length, forceFollow: true });
    expect(mockEl.scrollTop).toBe(420);
    expect(handle.userScrolledUp).toBe(false);
    handle.destroy();
    mockEl.remove();

    // 2. Desktop ComposerBar voice segment append scrolls textarea to bottom (even after user scrolled up)
    draftsStore.setText(9151, '已有长草稿内容\n'.repeat(12));
    const desk = render(ComposerBar, { convId: 9151 });
    await flushMicrotasks();
    const deskTa = screen.getByTestId('composer-textarea') as HTMLTextAreaElement;
    Object.defineProperty(deskTa, 'scrollHeight', { configurable: true, value: 360 });
    Object.defineProperty(deskTa, 'clientHeight', { configurable: true, value: 120 });
    deskTa.scrollTop = 10;

    await fireEvent.click(screen.getByTestId('composer-voice-btn'));
    await flushMicrotasks();
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: mockSessionId, conv_id: 9151, state: 'rec', level: 42, speech_active: true, seg_seq: 1, final_text: '追加语音长文本段落内容', warn_code: 0, err_code: 0 },
    });
    await flushMicrotasks();
    expect(draftsStore.get(9151).text).toContain('追加语音长文本段落内容');
    expect(deskTa.scrollTop).toBe(360);

    // Final segment also scrolls to bottom even if scrollTop was moved up
    deskTa.scrollTop = 20;
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: mockSessionId, conv_id: 9151, state: 'idle', level: 0, speech_active: false, seg_seq: 2, final_text: '最终语音收尾段落', warn_code: 0, err_code: 0 },
    });
    await flushMicrotasks();
    expect(draftsStore.get(9151).text).toContain('最终语音收尾段落');
    expect(deskTa.scrollTop).toBe(360);
    desk.unmount();

    // 3. Mobile CompactChatComposer voice transcript append scrolls textarea to bottom even when unfocused
    draftsStore.setText(9152, '手机端长草稿\n'.repeat(10));
    const mob = render(CompactChatComposer, {
      convId: 9152,
      draftText: draftsStore.get(9152).text,
      isStreaming: false,
      sending: false,
      sendError: null,
      modelChipLabel: 'GPT-5',
      permLabel: 'Default',
      onDraftChange: (v: string) => draftsStore.setText(9152, v),
      onSend: vi.fn(),
      onStop: vi.fn(),
    });
    await flushMicrotasks();
    const mobTa = screen.getByTestId('phone-composer-input') as HTMLTextAreaElement;
    Object.defineProperty(mobTa, 'scrollHeight', { configurable: true, value: 280 });
    Object.defineProperty(mobTa, 'clientHeight', { configurable: true, value: 96 });
    mobTa.scrollTop = 0;
    mobTa.blur();
    expect(document.activeElement).not.toBe(mobTa);

    await fireEvent.click(screen.getByTestId('phone-composer-voice-btn'));
    await flushMicrotasks();
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: mockSessionId, conv_id: 9152, state: 'rec', level: 45, speech_active: true, seg_seq: 1, final_text: '追加语音长文本段落内容', warn_code: 0, err_code: 0 },
    });
    await flushMicrotasks();
    expect(draftsStore.get(9152).text).toContain('追加语音长文本段落内容');
    expect(mobTa.scrollTop).toBe(280);

    // Final segment while unfocused also scrolls to bottom
    mobTa.scrollTop = 0;
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: mockSessionId, conv_id: 9152, state: 'idle', level: 0, speech_active: false, seg_seq: 2, final_text: '手机端最终收尾段落', warn_code: 0, err_code: 0 },
    });
    await flushMicrotasks();
    expect(draftsStore.get(9152).text).toContain('手机端最终收尾段落');
    expect(mobTa.scrollTop).toBe(280);
    mob.unmount();
  });
});
