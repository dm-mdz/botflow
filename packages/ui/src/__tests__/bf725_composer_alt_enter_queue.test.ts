import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { catalogStore } from '../bindings/catalog.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot } from '../bindings/workspace_normalizers';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import { resolveComposerEnterAction } from '../components/chat/composer_selection';

function keyEv(
  overrides: Partial<Pick<KeyboardEvent, 'key' | 'altKey' | 'shiftKey' | 'ctrlKey' | 'metaKey' | 'isComposing'>> = {},
) {
  return {
    key: 'Enter',
    altKey: false,
    shiftKey: false,
    ctrlKey: false,
    metaKey: false,
    isComposing: false,
    ...overrides,
  };
}

describe('Train-5 BF-725 (S1223-194356): Desktop FE Alt+Enter Queue Shortcut & Busy Placeholder Parity', () => {
  const convA = 7251;
  const convB = 7252;
  const groupConv = 7253;

  beforeEach(() => {
    cleanup();
    prefsStore.setLang('zh-CN');
    catalogStore.supportsSteerByVendor = { agy: true, gemini: false };
    presenceStore.byBot = {};
    workspaceStore.bots = [
      normalizeBot({ id: 725, proj_id: 1, name: 'SteerBot', vendor: 'agy', model: 'gemini-4-neon-high' }),
      normalizeBot({ id: 726, proj_id: 1, name: 'DirectBot', vendor: 'gemini', model: 'gemini-2.5-pro' }),
    ];
    chatStore.conversations = [
      { id: convA, projId: 1, title: 'Conv A', isGroup: false, dissolved: false, memberBotIds: [725], unreadCount: 0, pinned: false },
      { id: convB, projId: 1, title: 'Conv B', isGroup: false, dissolved: false, memberBotIds: [725], unreadCount: 0, pinned: false },
      { id: groupConv, projId: 1, title: 'Group', isGroup: true, dissolved: false, memberBotIds: [725, 726], unreadCount: 0, pinned: false },
    ];
  });

  afterEach(() => {
    cleanup();
    for (const cid of [convA, convB, groupConv]) {
      streamStore.clearConv(cid);
      draftsStore.clear(cid);
    }
    presenceStore.byBot = {};
    workspaceStore.bots = [];
    chatStore.conversations = [];
    catalogStore.supportsSteerByVendor = {};
    prefsStore.setLang('zh-CN');
    vi.restoreAllMocks();
  });

  it('pure resolveComposerEnterAction covers Enter, Alt+Enter (idle/busy/other), Shift/Shift+Alt, Ctrl/Meta combos, IME & non-Enter keys', () => {
    const idle = { isStreamingConv: false, isBotBusyOtherConv: false };
    const sameBusy = { isStreamingConv: true, isBotBusyOtherConv: false };
    const otherBusy = { isStreamingConv: false, isBotBusyOtherConv: true };

    // Plain Enter -> submit_default across all states
    expect(resolveComposerEnterAction(keyEv(), idle)).toBe('submit_default');
    expect(resolveComposerEnterAction(keyEv(), sameBusy)).toBe('submit_default');
    expect(resolveComposerEnterAction(keyEv(), otherBusy)).toBe('submit_default');

    // Alt+Enter -> submit_queue ONLY when busy; submit_default when idle (0 false QUEUED flash)
    expect(resolveComposerEnterAction(keyEv({ altKey: true }), sameBusy)).toBe('submit_queue');
    expect(resolveComposerEnterAction(keyEv({ altKey: true }), otherBusy)).toBe('submit_queue');
    expect(resolveComposerEnterAction(keyEv({ altKey: true }), idle)).toBe('submit_default');

    // Shift+Enter & Shift+Alt+Enter -> none (newline)
    expect(resolveComposerEnterAction(keyEv({ shiftKey: true }), sameBusy)).toBe('none');
    expect(resolveComposerEnterAction(keyEv({ shiftKey: true, altKey: true }), sameBusy)).toBe('none');
    expect(resolveComposerEnterAction(keyEv({ shiftKey: true, altKey: true }), otherBusy)).toBe('none');

    // Ctrl/Meta+Enter & Ctrl/Meta+Alt+Enter -> submit_default
    expect(resolveComposerEnterAction(keyEv({ ctrlKey: true }), sameBusy)).toBe('submit_default');
    expect(resolveComposerEnterAction(keyEv({ metaKey: true }), sameBusy)).toBe('submit_default');
    expect(resolveComposerEnterAction(keyEv({ ctrlKey: true, altKey: true }), sameBusy)).toBe('submit_default');
    expect(resolveComposerEnterAction(keyEv({ metaKey: true, altKey: true }), otherBusy)).toBe('submit_default');

    // IME composing & non-Enter -> none
    expect(resolveComposerEnterAction(keyEv({ isComposing: true }), sameBusy)).toBe('none');
    expect(resolveComposerEnterAction(keyEv({ altKey: true, isComposing: true }), sameBusy)).toBe('none');
    expect(resolveComposerEnterAction(keyEv({ altKey: true }), { ...sameBusy, autosizeComposing: true })).toBe('none');
    expect(resolveComposerEnterAction(keyEv({ key: 'a', altKey: true }), sameBusy)).toBe('none');
  });

  it('mounted ComposerBar routes Enter vs Alt+Enter & Queue/Send button clicks across idle, same-conv steer, same-conv non-steer, and cross-conv busy', async () => {
    const calls: Array<{ text: string; deliveryMode?: string }> = [];
    const onSend = vi.fn(async (payload: { text: string; deliveryMode?: string }) => {
      calls.push({ text: payload.text, deliveryMode: payload.deliveryMode });
    });

    // 1. Idle: both Enter and Alt+Enter send normal immediate (deliveryMode=undefined, 0 false QUEUED)
    draftsStore.setText(convA, 'idle-enter');
    const idleView = render(ComposerBar, { convId: convA, botId: 725, initialVendor: 'agy', initialModel: 'gemini-4-neon-high', onSend });
    const idleTa = screen.getByTestId('composer-textarea');
    expect(screen.queryByTestId('composer-queue-btn')).toBeNull();
    await fireEvent.keyDown(idleTa, { key: 'Enter' });
    await tick();
    draftsStore.setText(convA, 'idle-alt-enter');
    await tick();
    await fireEvent.keyDown(idleTa, { key: 'Enter', altKey: true });
    await tick();
    expect(calls).toEqual([
      { text: 'idle-enter', deliveryMode: undefined },
      { text: 'idle-alt-enter', deliveryMode: undefined },
    ]);
    idleView.unmount();

    // 2. Same-conv busy (supportsSteer=true): Enter->steer, Alt+Enter->queue, Queue btn->queue, Send btn->steer
    streamStore.beginOptimisticSend(convA, { botId: 725 });
    draftsStore.setText(convA, 'steer-enter');
    const steerView = render(ComposerBar, { convId: convA, botId: 725, initialVendor: 'agy', initialModel: 'gemini-4-neon-high', onSend });
    const steerTa = screen.getByTestId('composer-textarea');
    await fireEvent.keyDown(steerTa, { key: 'Enter' });
    await tick();
    draftsStore.setText(convA, 'steer-alt-enter');
    await tick();
    await fireEvent.keyDown(steerTa, { key: 'Enter', altKey: true });
    await tick();
    draftsStore.setText(convA, 'steer-btn-queue');
    await tick();
    await fireEvent.click(screen.getByTestId('composer-queue-btn'));
    await tick();
    draftsStore.setText(convA, 'steer-btn-send');
    await tick();
    await fireEvent.click(screen.getByTestId('composer-send-btn'));
    await tick();
    expect(calls.slice(2)).toEqual([
      { text: 'steer-enter', deliveryMode: 'steer' },
      { text: 'steer-alt-enter', deliveryMode: 'queue' },
      { text: 'steer-btn-queue', deliveryMode: 'queue' },
      { text: 'steer-btn-send', deliveryMode: 'steer' },
    ]);
    steerView.unmount();

    // 3. Same-conv busy (supportsSteer=false): Enter->auto, Alt+Enter->queue, Queue btn->queue, Send btn->auto
    draftsStore.setText(convA, 'direct-enter');
    const directView = render(ComposerBar, { convId: convA, botId: 726, initialVendor: 'gemini', initialModel: 'gemini-2.5-pro', onSend });
    const directTa = screen.getByTestId('composer-textarea');
    await fireEvent.keyDown(directTa, { key: 'Enter' });
    await tick();
    draftsStore.setText(convA, 'direct-alt-enter');
    await tick();
    await fireEvent.keyDown(directTa, { key: 'Enter', altKey: true });
    await tick();
    draftsStore.setText(convA, 'direct-btn-queue');
    await tick();
    await fireEvent.click(screen.getByTestId('composer-queue-btn'));
    await tick();
    draftsStore.setText(convA, 'direct-btn-send');
    await tick();
    await fireEvent.click(screen.getByTestId('composer-send-btn'));
    await tick();
    expect(calls.slice(6)).toEqual([
      { text: 'direct-enter', deliveryMode: 'auto' },
      { text: 'direct-alt-enter', deliveryMode: 'queue' },
      { text: 'direct-btn-queue', deliveryMode: 'queue' },
      { text: 'direct-btn-send', deliveryMode: 'auto' },
    ]);
    directView.unmount();
    streamStore.clearConv(convA);

    // 4. Cross-conv busy (bot busy in convA, focused in convB): Enter->interrupt, Alt+Enter->queue, buttons match
    presenceStore.ingestTopicBot({
      bot_id: 725,
      state: 3,
      state_name: 'STREAMING',
      active_conv_id: convA,
      conv_id: convA,
      turn_id: 9,
      can_stop: true,
      presence_seq: 1,
    });
    draftsStore.setText(convB, 'other-enter');
    const otherView = render(ComposerBar, { convId: convB, botId: 725, initialVendor: 'agy', initialModel: 'gemini-4-neon-high', onSend });
    const otherTa = screen.getByTestId('composer-textarea');
    await fireEvent.keyDown(otherTa, { key: 'Enter' });
    await tick();
    draftsStore.setText(convB, 'other-alt-enter');
    await tick();
    await fireEvent.keyDown(otherTa, { key: 'Enter', altKey: true });
    await tick();
    draftsStore.setText(convB, 'other-btn-queue');
    await tick();
    await fireEvent.click(screen.getByTestId('composer-queue-btn'));
    await tick();
    draftsStore.setText(convB, 'other-btn-send');
    await tick();
    await fireEvent.click(screen.getByTestId('composer-send-btn'));
    await tick();
    expect(calls.slice(10)).toEqual([
      { text: 'other-enter', deliveryMode: 'interrupt' },
      { text: 'other-alt-enter', deliveryMode: 'queue' },
      { text: 'other-btn-queue', deliveryMode: 'queue' },
      { text: 'other-btn-send', deliveryMode: 'interrupt' },
    ]);
    otherView.unmount();
  });

  it('preserves Shift+Enter / Shift+Alt+Enter newline, Ctrl/Meta+Enter default send, IME composition guard, empty-draft Stop safety & @mention precedence', async () => {
    const calls: Array<{ text: string; deliveryMode?: string }> = [];
    const onSend = vi.fn(async (payload: { text: string; deliveryMode?: string }) => {
      calls.push({ text: payload.text, deliveryMode: payload.deliveryMode });
    });

    streamStore.beginOptimisticSend(convA, { botId: 725 });
    const view = render(ComposerBar, { convId: convA, botId: 725, initialVendor: 'agy', initialModel: 'gemini-4-neon-high', onSend });
    const ta = screen.getByTestId('composer-textarea') as HTMLTextAreaElement;

    // Empty draft + Alt+Enter -> 0 submit & Stop button untouched
    expect(screen.getByTestId('composer-stop-btn')).toBeTruthy();
    await fireEvent.keyDown(ta, { key: 'Enter', altKey: true });
    await tick();
    expect(calls).toHaveLength(0);
    expect(screen.getByTestId('composer-stop-btn')).toBeTruthy();

    // Non-empty draft: Shift+Enter, Shift+Alt+Enter, IME isComposing -> 0 submit & not prevented
    draftsStore.setText(convA, 'line1');
    await tick();
    const shiftEv = new KeyboardEvent('keydown', { key: 'Enter', shiftKey: true, cancelable: true });
    ta.dispatchEvent(shiftEv);
    expect(shiftEv.defaultPrevented).toBe(false);
    const shiftAltEv = new KeyboardEvent('keydown', { key: 'Enter', shiftKey: true, altKey: true, cancelable: true });
    ta.dispatchEvent(shiftAltEv);
    expect(shiftAltEv.defaultPrevented).toBe(false);
    await fireEvent.keyDown(ta, { key: 'Enter', isComposing: true });
    await fireEvent.keyDown(ta, { key: 'Enter', altKey: true, isComposing: true });
    await tick();
    expect(calls).toHaveLength(0);

    // Ctrl+Enter, Meta+Enter, Ctrl+Alt+Enter, Meta+Alt+Enter -> default submit ('steer'), NOT 'queue'
    for (const mods of [
      { ctrlKey: true },
      { metaKey: true },
      { ctrlKey: true, altKey: true },
      { metaKey: true, altKey: true },
    ]) {
      draftsStore.setText(convA, 'mod-send');
      await tick();
      await fireEvent.keyDown(ta, { key: 'Enter', ...mods });
      await tick();
    }
    expect(calls.map((c) => c.deliveryMode)).toEqual(['steer', 'steer', 'steer', 'steer']);
    view.unmount();

    // @mention menu precedence: Enter & Alt+Enter pick mention instead of submitting
    streamStore.beginOptimisticSend(groupConv, { botId: 725 });
    const grpView = render(ComposerBar, { convId: groupConv, botId: 725, initialVendor: 'agy', initialModel: 'gemini-4-neon-high', onSend });
    const grpTa = screen.getByTestId('composer-textarea') as HTMLTextAreaElement;
    await fireEvent.input(grpTa, { target: { value: '@Steer' } });
    await tick();
    await fireEvent.keyDown(grpTa, { key: 'Enter', altKey: true });
    await tick();
    expect(calls).toHaveLength(4);
    expect(draftsStore.get(groupConv).text).toContain('@SteerBot ');
    grpView.unmount();
  });

  it('enforces zh-CN / en-US placeholder parity across all 4 states and PRODUCT_UI_REDLINES pure-icon buttons + outside-bar busy hint', async () => {
    // State 1: Idle
    const idleZh = render(ComposerBar, { convId: convA, botId: 725, initialVendor: 'agy', initialModel: 'gemini-4-neon-high' });
    expect((screen.getByTestId('composer-textarea') as HTMLTextAreaElement).placeholder).toBe(
      '输入消息，Enter 发送，Shift+Enter 换行…',
    );
    idleZh.unmount();

    // State 2: Same-conv steer busy (zh-CN + en-US + pure-icon redlines)
    streamStore.beginOptimisticSend(convA, { botId: 725 });
    draftsStore.setText(convA, 'draft');
    const steerZh = render(ComposerBar, { convId: convA, botId: 725, initialVendor: 'agy', initialModel: 'gemini-4-neon-high' });
    expect((screen.getByTestId('composer-textarea') as HTMLTextAreaElement).placeholder).toBe(
      '输入补充指示，Enter 立即插队介入，Alt+Enter 本轮后排队…',
    );
    const qBtn = screen.getByTestId('composer-queue-btn');
    const sBtn = screen.getByTestId('composer-send-btn');
    expect(qBtn.querySelector('svg[data-icon="corner-down-left"]')).toBeTruthy();
    expect(qBtn.textContent?.trim()).toBe('');
    expect(qBtn.getAttribute('title')).toBeNull();
    expect(sBtn.querySelector('svg[data-icon="arrow-up"]')).toBeTruthy();
    expect(sBtn.textContent?.trim()).toBe('');
    expect(sBtn.getAttribute('title')).toBeNull();

    prefsStore.setLang('en-US');
    await tick();
    const enSteerPh = (screen.getByTestId('composer-textarea') as HTMLTextAreaElement).placeholder;
    expect(enSteerPh).toContain('Enter');
    expect(enSteerPh).toContain('Alt+Enter');
    expect(enSteerPh.match(/[\u4e00-\u9fff]+/g)).toBeNull();
    steerZh.unmount();

    // State 3: Same-conv non-steer busy (zh-CN + en-US)
    prefsStore.setLang('zh-CN');
    const directZh = render(ComposerBar, { convId: convA, botId: 726, initialVendor: 'gemini', initialModel: 'gemini-2.5-pro' });
    expect((screen.getByTestId('composer-textarea') as HTMLTextAreaElement).placeholder).toBe(
      'Bot 运行中，Enter 直接发送（安全打断），Alt+Enter 本轮后排队…',
    );
    prefsStore.setLang('en-US');
    await tick();
    const enDirectPh = (screen.getByTestId('composer-textarea') as HTMLTextAreaElement).placeholder;
    expect(enDirectPh).toContain('Enter');
    expect(enDirectPh).toContain('Alt+Enter');
    expect(enDirectPh.match(/[\u4e00-\u9fff]+/g)).toBeNull();
    directZh.unmount();
    streamStore.clearConv(convA);

    // State 4: Cross-conv busy (zh-CN + en-US + hint strictly outside .bf-cp-bar)
    prefsStore.setLang('zh-CN');
    presenceStore.ingestTopicBot({
      bot_id: 725,
      state: 3,
      state_name: 'STREAMING',
      active_conv_id: convA,
      conv_id: convA,
      turn_id: 10,
      can_stop: true,
      presence_seq: 2,
    });
    draftsStore.setText(convB, 'draft-b');
    const otherZh = render(ComposerBar, { convId: convB, botId: 725, initialVendor: 'agy', initialModel: 'gemini-4-neon-high' });
    expect((screen.getByTestId('composer-textarea') as HTMLTextAreaElement).placeholder).toBe(
      'Bot 在其他会话运行中，Enter 直接发送打断，Alt+Enter 排队等待…',
    );
    const hint = screen.getByTestId('composer-busy-other-conv-hint');
    expect(hint.closest('.bf-cp-bar')).toBeNull();
    prefsStore.setLang('en-US');
    await tick();
    const enOtherPh = (screen.getByTestId('composer-textarea') as HTMLTextAreaElement).placeholder;
    expect(enOtherPh).toContain('Enter');
    expect(enOtherPh).toContain('Alt+Enter');
    expect(enOtherPh.match(/[\u4e00-\u9fff]+/g)).toBeNull();
    otherZh.unmount();
  });
});
