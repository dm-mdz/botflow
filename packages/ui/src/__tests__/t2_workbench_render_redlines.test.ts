import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { flushSync, tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { ModalShell } from '../components/common';
import { presenceStore } from '../bindings/presence.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import NotificationDrawer from '../shells/wide/sidebar/NotificationDrawer.svelte';
import BoundaryIsolationHost from './BoundaryIsolationHost.svelte';

describe('T2-M04 v2.2 render redlines: svelte:boundary isolation, Esc focus restore & PRODUCT_UI_REDLINES', () => {
  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('isolates child render crash inside <svelte:boundary> with local retry card while sibling region stays live and recovers on retry', async () => {
    const errSpy = vi.spyOn(console, 'error').mockImplementation(() => undefined);
    render(BoundaryIsolationHost);
    flushSync();

    // Failed pane renders ErrorFallback alert card with panel name & error detail
    const fallback = screen.getByTestId('error-fallback');
    expect(fallback.getAttribute('role')).toBe('alert');
    expect(fallback.getAttribute('data-panel')).toBe('主工作区');
    expect(fallback.textContent).toContain('panel render boom');
    expect(screen.queryByTestId('healthy-child')).toBeNull();

    // Sibling region remains completely live and interactive
    const siblingBtn = screen.getByTestId('sibling-counter-btn');
    expect(siblingBtn.textContent?.trim()).toBe('sibling:0');
    await fireEvent.click(siblingBtn);
    expect(siblingBtn.textContent?.trim()).toBe('sibling:1');

    // Clicking local retry recovers ONLY the failed boundary while keeping sibling state intact
    const retryBtn = fallback.querySelector('.bf-error-retry') as HTMLButtonElement | null;
    expect(retryBtn).toBeTruthy();
    await fireEvent.click(retryBtn!);
    flushSync();
    await tick();

    expect(screen.queryByTestId('error-fallback')).toBeNull();
    expect(screen.getByTestId('healthy-child').textContent).toBe('主面板正常内容');
    expect(screen.getByTestId('sibling-counter-btn').textContent?.trim()).toBe('sibling:1');
    expect(errSpy).toHaveBeenCalled();
  });

  it('ModalShell closes on Escape and restores focus to the trigger element', async () => {
    const trigger = document.createElement('button');
    trigger.type = 'button';
    trigger.textContent = 'Open modal';
    document.body.appendChild(trigger);
    trigger.focus();
    expect(document.activeElement).toBe(trigger);

    let open = true;
    const onClose = vi.fn(() => {
      open = false;
    });
    const view = render(ModalShell, {
      open,
      title: '测试弹窗',
      onClose,
      children: (() => {}) as unknown as import('svelte').Snippet,
    });
    flushSync();
    await Promise.resolve();

    const dialog = screen.getByRole('dialog', { name: '测试弹窗' });
    await waitFor(() => expect(document.activeElement).toBe(dialog));

    window.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape' }));
    expect(onClose).toHaveBeenCalledTimes(1);

    await view.rerender({
      open: false,
      title: '测试弹窗',
      onClose,
      children: (() => {}) as unknown as import('svelte').Snippet,
    });
    flushSync();
    await waitFor(() => expect(document.activeElement).toBe(trigger));

    view.unmount();
    trigger.remove();
  });

  it('NotificationDrawer closes on Escape and restores focus to the trigger element', async () => {
    const trigger = document.createElement('button');
    trigger.type = 'button';
    trigger.textContent = 'Open notifications';
    document.body.appendChild(trigger);
    trigger.focus();
    expect(document.activeElement).toBe(trigger);

    const onClose = vi.fn();
    const view = render(NotificationDrawer, { open: true, onClose });
    flushSync();
    await Promise.resolve();

    window.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape' }));
    expect(onClose).toHaveBeenCalledTimes(1);

    await view.rerender({ open: false, onClose });
    flushSync();
    expect(document.activeElement).toBe(trigger);

    view.unmount();
    trigger.remove();
  });

  it('preserves PRODUCT_UI_REDLINES on ComposerBar (pure icon queue=corner-down-left, send/steer=arrow-up, 0 text, 0 zZ)', async () => {
    presenceStore.ingestTopicBot({
      bot_id: 99,
      presence_seq: 1,
      state: 'THINKING',
      active_conv_id: 42,
    });
    const view = render(ComposerBar, {
      convId: 42,
      botId: 99,
      initialVendor: 'agy',
      initialModel: 'gemini-4-neon-high',
      initialTier: 'high',
    });
    flushSync();

    const textarea = view.container.querySelector('textarea') as HTMLTextAreaElement | null;
    expect(textarea).toBeTruthy();
    await fireEvent.input(textarea!, { target: { value: 'hello queue/steer' } });
    flushSync();

    const queueBtn = screen.getByTestId('composer-queue-btn') as HTMLButtonElement;
    const sendBtn = screen.getByTestId('composer-send-btn') as HTMLButtonElement;
    expect(queueBtn.textContent?.trim()).toBe('');
    expect(sendBtn.textContent?.trim()).toBe('');
    expect(queueBtn.querySelector('svg')).toBeTruthy();
    expect(sendBtn.querySelector('svg')).toBeTruthy();
    expect(view.container.textContent).not.toContain('zZ');
    view.unmount();
  });
});
