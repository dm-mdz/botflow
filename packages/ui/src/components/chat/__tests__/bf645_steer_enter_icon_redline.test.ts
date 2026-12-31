import { cleanup, render, screen } from '@testing-library/svelte';
import { afterEach, describe, expect, it } from 'vitest';
import { catalogStore } from '../../../bindings/catalog.svelte';
import { draftsStore } from '../../../bindings/drafts.svelte';
import { prefsStore } from '../../../bindings/prefs.svelte';
import { presenceStore } from '../../../bindings/presence.svelte';
import { streamStore } from '../../../bindings/stream.svelte';
import ComposerBar from '../ComposerBar.svelte';

describe('Owner 2026-12-20 01:00 UI Redline (P1-A / BF-624): Desktop ComposerBar pure arrow-up icon, zero visible text', () => {
  const CONV_ID = 64501;

  afterEach(() => {
    cleanup();
    streamStore.clearConv(CONV_ID);
    draftsStore.clear(CONV_ID);
    presenceStore.byBot = {};
    catalogStore.supportsSteerByVendor = {};
    prefsStore.setLang('zh-CN');
  });

  it('renders pure arrow-up SVG (0 corner-down-left, 0 visible text) on steer & direct-send during active stream + draft', () => {
    streamStore.ingestStreamDelta({
      conv_id: CONV_ID,
      turn_id: 901,
      turn_uid: 'turn_bf645_1',
      bot_id: 11,
      kind: 'phase',
      phase: 'thinking',
    });
    catalogStore.supportsSteerByVendor = { agy: true, gemini: false };
    draftsStore.setText(CONV_ID, '插队补充指令');

    const steerView = render(ComposerBar, {
      convId: CONV_ID,
      botId: 11,
      initialVendor: 'agy',
      initialModel: 'gemini-4-neon-high',
    });

    const sendBtn = screen.getByTestId('composer-send-btn');
    expect(sendBtn.querySelector('svg[data-icon="arrow-up"]')).toBeTruthy();
    expect(sendBtn.querySelector('svg[data-icon="corner-down-left"]')).toBeNull();
    expect(sendBtn.querySelector('svg[data-icon="arrow-right"]')).toBeNull();
    expect(sendBtn.classList.contains('is-steer')).toBe(true);
    expect(sendBtn.textContent?.trim()).toBe('');
    expect(sendBtn.getAttribute('aria-label')).toContain('插队');
    expect(sendBtn.getAttribute('title')).toBeNull();

    expect(screen.queryByTestId('composer-busy-mode-hint')).toBeNull();
    expect(screen.queryByTestId('composer-direct-send-hint')).toBeNull();
    const actionBar = steerView.container.querySelector('.bf-cp-bar');
    expect(actionBar?.textContent ?? '').not.toContain('插队介入');
    expect(actionBar?.textContent ?? '').not.toContain('直接发送');
    // Active hasQueueBtn guard (BF-648 / Owner 2026-12-21 Option A): real DB-backed queue button
    // renders corner-down-left with zero text & title=null, never swapped with steer/send arrow-up.
    const queueBtns = steerView.container.querySelectorAll('[data-testid*="queue"]');
    const hasQueueBtn = queueBtns.length > 0;
    expect(hasQueueBtn).toBe(true);
    if (hasQueueBtn) {
      const qBtn = queueBtns[0]!;
      expect(qBtn.querySelector('svg[data-icon="corner-down-left"]')).toBeTruthy();
      expect(qBtn.querySelector('svg[data-icon="arrow-up"]')).toBeNull();
      expect(qBtn.textContent?.trim()).toBe('');
      expect(qBtn.getAttribute('title')).toBeNull();
    }
    steerView.unmount();

    // Non-steer vendor direct send also uses pure arrow-up icon with 0 visible text
    const directView = render(ComposerBar, {
      convId: CONV_ID,
      botId: 11,
      initialVendor: 'gemini',
      initialModel: 'gemini-2.5-pro',
    });
    const directBtn = screen.getByTestId('composer-send-btn');
    expect(directBtn.querySelector('svg[data-icon="arrow-up"]')).toBeTruthy();
    expect(directBtn.querySelector('svg[data-icon="corner-down-left"]')).toBeNull();
    expect(directBtn.textContent?.trim()).toBe('');
    expect(directBtn.getAttribute('aria-label')).toContain('直接发送');
    expect(directBtn.getAttribute('title')).toBeNull();
    expect(screen.queryByTestId('composer-direct-send-hint')).toBeNull();
    directView.unmount();
  });

  it('uses pure arrow-up SVG icon (0 arrow-right, 0 corner-down-left) on normal idle send', () => {
    draftsStore.setText(CONV_ID, '普通消息');

    const view = render(ComposerBar, {
      convId: CONV_ID,
      botId: 11,
      initialVendor: 'agy',
      initialModel: 'gemini-4-neon-high',
    });

    const sendBtn = screen.getByTestId('composer-send-btn');
    expect(sendBtn.querySelector('svg[data-icon="arrow-up"]')).toBeTruthy();
    expect(sendBtn.querySelector('svg[data-icon="arrow-right"]')).toBeNull();
    expect(sendBtn.querySelector('svg[data-icon="corner-down-left"]')).toBeNull();
    expect(sendBtn.textContent?.trim()).toBe('');
    expect(sendBtn.getAttribute('title')).toBeNull();
    expect(screen.queryByTestId('composer-queue-btn')).toBeNull();
    expect(screen.queryByTestId('composer-direct-send-hint')).toBeNull();
    view.unmount();
  });

  it('swaps in-place to ComposerStopButton when streaming with empty draft', () => {
    streamStore.ingestStreamDelta({
      conv_id: CONV_ID,
      turn_id: 902,
      turn_uid: 'turn_bf645_2',
      bot_id: 11,
      kind: 'phase',
      phase: 'streaming',
    });
    draftsStore.clear(CONV_ID);

    const view = render(ComposerBar, {
      convId: CONV_ID,
      botId: 11,
      initialVendor: 'agy',
      initialModel: 'gemini-4-neon-high',
    });

    expect(screen.getByTestId('composer-stop-btn')).toBeTruthy();
    expect(screen.queryByTestId('composer-send-btn')).toBeNull();
    expect(screen.queryByTestId('composer-queue-btn')).toBeNull();
    expect(screen.queryByTestId('composer-direct-send-hint')).toBeNull();
    view.unmount();
  });
});
