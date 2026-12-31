import { fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { copyTextToClipboard } from '../lib/clipboard';
import { chatStore } from '../bindings/chat.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot } from '../bindings/workspace_normalizers';
import ChatPane from '../components/chat/ChatPane.svelte';
import MessageBubble from '../components/chat/MessageBubble.svelte';
import SelectionQuotePill from '../components/chat/SelectionQuotePill.svelte';
import { clampPillPosition, extractBubbleSelection } from '../components/chat/selection_quote';
import { mockHostBridge, resetTestHarness } from './test_harness';

const CONV_ID = 71601;
const BOT_ID = 7161;

function findTextNodeContaining(root: HTMLElement, needle: string): Text {
  const walker = document.createTreeWalker(root, NodeFilter.SHOW_TEXT);
  let cur = walker.nextNode();
  while (cur) {
    if (cur.textContent && cur.textContent.includes(needle)) return cur as Text;
    cur = walker.nextNode();
  }
  throw new Error(`Text node containing "${needle}" not found`);
}

function selectSubstring(bubbleEl: HTMLElement, substring: string): void {
  const textNode = findTextNodeContaining(bubbleEl, substring);
  const start = textNode.textContent!.indexOf(substring);
  const range = document.createRange();
  range.setStart(textNode, start);
  range.setEnd(textNode, start + substring.length);
  range.getBoundingClientRect = () =>
    ({
      top: 160, bottom: 184, left: 180, right: 360, width: 180, height: 24, x: 180, y: 160,
      toJSON: () => ({}),
    }) as DOMRect;
  const sel = window.getSelection()!;
  sel.removeAllRanges();
  sel.addRange(range);
}

function seedTabletChat(): void {
  routerStore.activePane = 'chat';
  routerStore.projId = 1;
  routerStore.convId = CONV_ID;
  routerStore.selectedBotId = BOT_ID;
  workspaceStore.projects = [
    {
      id: 1, projUid: 'proj-bf716', name: 'BF716', description: '', workspacePath: '/ws',
      managerBotId: BOT_ID, archived: false, stages: [], homeModulesOrder: [],
    },
  ];
  workspaceStore.bots = [
    normalizeBot({ id: BOT_ID, proj_id: 1, name: 'TabletBot', vendor: 'claude', model: 'claude-sonnet-4-5' }),
  ];
  chatStore.conversations = [
    { id: CONV_ID, projId: 1, title: 'TabletBot', isGroup: false, memberBotIds: [BOT_ID], pinned: false, dissolved: false },
  ];
  chatStore.messagesByConv = {
    [CONV_ID]: [
      {
        id: 71610, convId: CONV_ID, convSeq: 1, senderRole: 'assistant', senderBotId: BOT_ID,
        senderName: 'TabletBot', content: 'Prefix PARTIAL_IPAD_TOKEN suffix full body text.',
        status: 'SENT', createdAtMs: 1_700_000_000_000,
      },
    ],
  };
}

describe('BF-716: iPad non-hijacking text selection, dual-action SelectionQuotePill, full-message footer copy & strict native clipboard ACK', () => {
  beforeEach(() => {
    resetTestHarness();
    vi.restoreAllMocks();
    window.getSelection()?.removeAllRanges();
    draftsStore.clearAll();
    streamStore.clearConv(CONV_ID);
  });

  afterEach(() => {
    vi.useRealTimers();
    vi.restoreAllMocks();
    window.getSelection()?.removeAllRanges();
  });

  it('clipboard.ts calls native window.bfHost.writeClipboardText first and returns false immediately on reject with ZERO navigator.clipboard / execCommand fallthrough', async () => {
    const execSpy = vi.fn(() => true);
    const navWriteSpy = vi.fn().mockResolvedValue(undefined);
    Object.defineProperty(document, 'execCommand', { configurable: true, value: execSpy });
    Object.defineProperty(navigator, 'clipboard', { configurable: true, value: { writeText: navWriteSpy } });

    const nativeWrite = vi
      .fn()
      .mockResolvedValueOnce({ ok: true })
      .mockResolvedValueOnce({ ok: false, error: 'pasteboard write rejected' })
      .mockRejectedValueOnce(new Error('bridge error'));
    mockHostBridge({ hostPlatform: 'ipad', isControlOnly: true, writeClipboardText: nativeWrite });

    expect(await copyTextToClipboard('hello-ok')).toBe(true);
    expect(nativeWrite).toHaveBeenCalledWith('hello-ok');
    expect(navWriteSpy).not.toHaveBeenCalled();
    expect(execSpy).not.toHaveBeenCalled();

    // Native {ok:false} MUST return false immediately — 0 fallthrough!
    expect(await copyTextToClipboard('hello-fail')).toBe(false);
    expect(navWriteSpy).not.toHaveBeenCalled();
    expect(execSpy).not.toHaveBeenCalled();

    // Native throw MUST return false immediately — 0 fallthrough!
    expect(await copyTextToClipboard('hello-throw')).toBe(false);
    expect(navWriteSpy).not.toHaveBeenCalled();
    expect(execSpy).not.toHaveBeenCalled();
  });

  it('MessageBubble skips 450ms long-press ContextMenu on touch/pen/iPad, and msg-quick-copy copies FULL message even when partial text is selected', async () => {
    vi.useFakeTimers();
    const nativeWrite = vi.fn().mockResolvedValue({ ok: true });
    mockHostBridge({ hostPlatform: 'ipad', isControlOnly: true, writeClipboardText: nativeWrite });

    const fullText = 'Full message prefix SELECTED_PARTIAL full message tail.';
    const view = render(MessageBubble, {
      msg: {
        key: 'msg-716', id: 716, convId: CONV_ID, convSeq: 1, senderRole: 'assistant',
        senderBotId: BOT_ID, senderName: 'TabletBot', content: fullText, status: 'SENT',
        createdAtMs: Date.now(), streaming: false,
      },
    });
    const article = view.container.querySelector('article') as HTMLElement;

    // Touch long-press MUST NOT open ContextMenu
    await fireEvent.pointerDown(article, { button: 0, pointerType: 'touch', clientX: 40, clientY: 50 });
    vi.advanceTimersByTime(600);
    expect(screen.queryByRole('menu')).toBeNull();

    // Partial selection active -> bottom footer quick-copy MUST still copy FULL message!
    selectSubstring(article, 'SELECTED_PARTIAL');
    await fireEvent.click(screen.getByTestId('msg-quick-copy-716'));
    await Promise.resolve();
    await tick();

    expect(nativeWrite).toHaveBeenCalledWith(fullText);
    expect(screen.getByTestId('msg-quick-copy-716').textContent).toContain('已复制');

    // When native copy fails -> NEVER show false-positive '已复制'
    vi.advanceTimersByTime(1600);
    await tick();
    nativeWrite.mockResolvedValueOnce({ ok: false, error: 'denied' });
    await fireEvent.click(screen.getByTestId('msg-quick-copy-716'));
    await Promise.resolve();
    await tick();
    expect(screen.getByTestId('msg-quick-copy-716').textContent).not.toContain('已复制');

    view.unmount();
  });

  it('iPad SelectionQuotePill hides kbd, places 26px below / 64px above kb-inset, copies ONLY selection with 0 focus theft, shows retryable error on reject, and quotes without keyboard pop', async () => {
    vi.useFakeTimers();
    const nativeWrite = vi
      .fn()
      .mockResolvedValueOnce({ ok: false, error: 'pasteboard denied' })
      .mockResolvedValueOnce({ ok: true });
    mockHostBridge({ hostPlatform: 'ipad', isControlOnly: true, writeClipboardText: nativeWrite });
    seedTabletChat();

    // Touch placement checks (26px below & 64px above when near kb-inset + composer band)
    const touchBelow = clampPillPosition(
      { top: 120, bottom: 150, left: 200, right: 380, width: 180, height: 30 },
      { width: 820, height: 1180 },
      undefined,
      { isTouch: true, kbInset: 0, safeTop: 24 },
    );
    expect(touchBelow.placement).toBe('below');
    expect(touchBelow.y).toBe(176);

    const touchAbove = clampPillPosition(
      { top: 720, bottom: 750, left: 200, right: 380, width: 180, height: 30 },
      { width: 820, height: 1180 },
      undefined,
      { isTouch: true, kbInset: 350, safeTop: 24 },
    );
    expect(touchAbove.placement).toBe('above');
    expect(touchAbove.y).toBeLessThan(720 - 64);

    const view = render(ChatPane, { projId: 1, convId: CONV_ID });
    await tick();

    const bubble = screen.getByTestId('msg-bubble-71610');
    selectSubstring(bubble, 'PARTIAL_IPAD_TOKEN');
    document.dispatchEvent(new Event('selectionchange'));
    vi.advanceTimersByTime(140);
    await tick();

    const pill = screen.getByTestId('selection-quote-pill');
    expect(pill).toBeTruthy();
    expect(screen.queryByTestId('selection-quote-kbd')).toBeNull();
    expect(screen.getByTestId('selection-copy-btn').textContent).toContain('复制选中');

    // Pointerdown on pill buttons MUST preventDefault so iPadOS doesn't collapse selection
    const copyBtn = screen.getByTestId('selection-copy-btn');
    const pdEv = new Event('pointerdown', { bubbles: true, cancelable: true });
    copyBtn.dispatchEvent(pdEv);
    expect(pdEv.defaultPrevented).toBe(true);

    // 1st click fails -> inline retryable error state, NO '已复制', pill & selection stay intact, 0 focus theft
    await fireEvent.click(copyBtn);
    await Promise.resolve();
    await tick();
    expect(nativeWrite).toHaveBeenCalledWith('PARTIAL_IPAD_TOKEN');
    expect(screen.getByTestId('selection-copy-error').textContent).toContain('复制失败 · 重试');
    expect(screen.queryByTestId('selection-quote-pill')).not.toBeNull();
    expect(window.getSelection()?.toString()).toBe('PARTIAL_IPAD_TOKEN');
    expect(document.activeElement).not.toBe(screen.getByTestId('composer-textarea'));

    // 2nd click retries & succeeds -> shows '已复制' for 900ms, 0 focus theft, then dismisses & clears selection
    await fireEvent.click(copyBtn);
    await Promise.resolve();
    await tick();
    expect(screen.getByTestId('selection-copy-btn').textContent).toContain('已复制');
    expect(document.activeElement).not.toBe(screen.getByTestId('composer-textarea'));
    vi.advanceTimersByTime(900);
    await tick();
    expect(screen.queryByTestId('selection-quote-pill')).toBeNull();
    expect(window.getSelection()?.toString()).toBe('');

    // Re-select and tap 引用 on iPad -> adds partial quote WITHOUT forcing keyboard focus onto composer textarea
    selectSubstring(bubble, 'PARTIAL_IPAD_TOKEN');
    document.dispatchEvent(new Event('touchend'));
    await tick();
    await fireEvent.click(screen.getByTestId('selection-quote-btn'));
    await tick();
    expect(draftsStore.get(CONV_ID).replyTo?.snippet).toBe('PARTIAL_IPAD_TOKEN');
    expect(draftsStore.get(CONV_ID).replyTo?.isPartial).toBe(true);
    expect(document.activeElement).not.toBe(screen.getByTestId('composer-textarea'));

    view.unmount();
  });

  it('tablet shim & Swift WebView controller implement host.clipboard_write with verified post-write ACK', async () => {
    const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as {
      readFileSync: (p: string, enc: 'utf8') => string;
    };
    const shimSrc = fsMod.readFileSync('../../clients/mobile_shells/bridge/bf_mobile_host_shim.js', 'utf8');
    const swiftSrc = fsMod.readFileSync('../../clients/mobile_shells/ios/TabletWebViewController.swift', 'utf8');
    expect(shimSrc).toContain('writeClipboardText');
    expect(shimSrc).toContain("'host.clipboard_write'");
    expect(swiftSrc).toContain('case "host.clipboard_write":');
    expect(swiftSrc).toContain('UIPasteboard.general.string = text');
    expect(swiftSrc).toContain('UIPasteboard.general.string == text');
  });

  it('portals SelectionQuotePill to document.body to escape clipped .bf-pane-slot (contain:content; overflow:hidden), preserves viewport coords & actions, and leaves 0 DOM leaks on dismiss/unmount', async () => {
    vi.useFakeTimers();
    const nativeWrite = vi
      .fn()
      .mockResolvedValueOnce({ ok: false, error: 'denied' })
      .mockResolvedValueOnce({ ok: true });
    mockHostBridge({ hostPlatform: 'desktop', isControlOnly: false, writeClipboardText: nativeWrite });
    routerStore.activePane = 'chat';

    const paneSlot = document.createElement('div');
    paneSlot.className = 'bf-pane-slot';
    paneSlot.style.cssText =
      'position: absolute; left: 321px; top: 44px; width: 526px; height: 700px; contain: content; overflow: hidden;';

    const containerEl = document.createElement('div');
    const msgEl = document.createElement('article');
    msgEl.dataset.msgId = '71620';
    msgEl.dataset.senderName = 'TabletBot';
    const bodyEl = document.createElement('div');
    bodyEl.className = 'bf-bubble-body';
    bodyEl.textContent = 'Prefix CLIPPED_PORTAL_TOKEN suffix.';
    msgEl.appendChild(bodyEl);
    containerEl.appendChild(msgEl);

    const pillHost = document.createElement('div');
    paneSlot.appendChild(containerEl);
    paneSlot.appendChild(pillHost);
    document.body.appendChild(paneSlot);

    const selRect = {
      top: 200,
      bottom: 224,
      left: 600,
      right: 780,
      width: 180,
      height: 24,
    };

    const selectPortalToken = (): void => {
      const textNode = findTextNodeContaining(bodyEl, 'CLIPPED_PORTAL_TOKEN');
      const start = textNode.textContent!.indexOf('CLIPPED_PORTAL_TOKEN');
      const range = document.createRange();
      range.setStart(textNode, start);
      range.setEnd(textNode, start + 'CLIPPED_PORTAL_TOKEN'.length);
      range.getBoundingClientRect = () =>
        ({
          ...selRect,
          x: selRect.left,
          y: selRect.top,
          toJSON: () => ({}),
        }) as DOMRect;
      const sel = window.getSelection()!;
      sel.removeAllRanges();
      sel.addRange(range);
      containerEl.dispatchEvent(new MouseEvent('mouseup', { bubbles: true }));
    };

    const onQuoted = vi.fn();
    let unmounted = false;
    const view = render(SelectionQuotePill, {
      target: pillHost,
      props: {
        containerEl,
        convId: CONV_ID,
        disabled: false,
        fallbackSender: 'TabletBot',
        onQuoted,
      },
    });

    try {
      await tick();
      selectPortalToken();
      await tick();

      // (a) Pill mounts directly under document.body, NOT inside the clipped .bf-pane-slot
      const pill = document.querySelector<HTMLElement>('[data-testid="selection-quote-pill"]');
      expect(pill).not.toBeNull();
      expect(pill!.parentElement).toBe(document.body);
      expect(paneSlot.contains(pill)).toBe(false);

      // (b) Exact viewport coordinates preserved (escaping .bf-pane-slot containing block)
      const expectedPos = clampPillPosition(selRect);
      expect(pill!.style.left).toBe(`${expectedPos.x}px`);
      expect(pill!.style.top).toBe(`${expectedPos.y}px`);

      // (c) Pointerdown/mousedown on portaled buttons preventDefault without collapsing selection or triggering outside-dismiss
      const copyBtn = screen.getByTestId('selection-copy-btn');
      const quoteBtn = screen.getByTestId('selection-quote-btn');
      const copyPd = new Event('pointerdown', { bubbles: true, cancelable: true });
      copyBtn.dispatchEvent(copyPd);
      expect(copyPd.defaultPrevented).toBe(true);
      const quoteMd = new MouseEvent('mousedown', { bubbles: true, cancelable: true });
      quoteBtn.dispatchEvent(quoteMd);
      expect(quoteMd.defaultPrevented).toBe(true);
      expect(document.querySelector('[data-testid="selection-quote-pill"]')).toBe(pill);
      expect(window.getSelection()?.toString()).toBe('CLIPPED_PORTAL_TOKEN');

      // Copy fail -> retryable error state -> retry succeeds & auto-dismisses cleanly from document.body
      await fireEvent.click(copyBtn);
      await Promise.resolve();
      await tick();
      expect(nativeWrite).toHaveBeenCalledWith('CLIPPED_PORTAL_TOKEN');
      expect(screen.getByTestId('selection-copy-error')).toBeTruthy();
      expect(document.querySelector('[data-testid="selection-quote-pill"]')).toBe(pill);
      expect(window.getSelection()?.toString()).toBe('CLIPPED_PORTAL_TOKEN');

      await fireEvent.click(copyBtn);
      await Promise.resolve();
      await tick();
      expect(copyBtn.textContent).toContain('已复制');
      vi.advanceTimersByTime(900);
      await tick();
      expect(document.querySelector('[data-testid="selection-quote-pill"]')).toBeNull();

      // Re-select & click Quote -> commits partial quote & removes portaled pill cleanly
      selectPortalToken();
      await tick();
      expect(document.querySelector<HTMLElement>('[data-testid="selection-quote-pill"]')?.parentElement).toBe(
        document.body,
      );
      await fireEvent.click(screen.getByTestId('selection-quote-btn'));
      await tick();
      expect(onQuoted).toHaveBeenCalledTimes(1);
      expect(draftsStore.get(CONV_ID).replyTo?.snippet).toBe('CLIPPED_PORTAL_TOKEN');
      expect(draftsStore.get(CONV_ID).replyTo?.isPartial).toBe(true);
      expect(document.querySelector('[data-testid="selection-quote-pill"]')).toBeNull();

      // (d) Dismiss via Escape (target = null) removes portaled pill from document.body (0 leaks)
      selectPortalToken();
      await tick();
      expect(document.querySelector('[data-testid="selection-quote-pill"]')).not.toBeNull();
      window.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true, cancelable: true }));
      await tick();
      expect(document.querySelector('[data-testid="selection-quote-pill"]')).toBeNull();

      // (d) Hide via disabled=true removes portaled pill cleanly
      selectPortalToken();
      await tick();
      expect(document.querySelector('[data-testid="selection-quote-pill"]')).not.toBeNull();
      await view.rerender({
        containerEl,
        convId: CONV_ID,
        disabled: true,
        fallbackSender: 'TabletBot',
        onQuoted,
      });
      await tick();
      expect(document.querySelector('[data-testid="selection-quote-pill"]')).toBeNull();

      // (d) Unmount while pill is open removes portaled pill cleanly from document.body (0 leaks)
      await view.rerender({
        containerEl,
        convId: CONV_ID,
        disabled: false,
        fallbackSender: 'TabletBot',
        onQuoted,
      });
      await tick();
      selectPortalToken();
      await tick();
      expect(document.querySelector<HTMLElement>('[data-testid="selection-quote-pill"]')?.parentElement).toBe(
        document.body,
      );
      view.unmount();
      unmounted = true;
      await tick();
      expect(document.querySelector('[data-testid="selection-quote-pill"]')).toBeNull();
    } finally {
      if (!unmounted) view.unmount();
      paneSlot.remove();
    }
  });

  it('auto-flips SelectionQuotePill ABOVE on Desktop & iPad when below-placement overlaps .bf-bubble-footer / .bf-bubble-actions (incl. wider error-state width), while keeping clear selections below', async () => {
    vi.useFakeTimers();
    const viewport1280 = { width: 1280, height: 844 };
    const midLineRect = {
      top: 264,
      bottom: 280,
      left: 480,
      right: 660,
      width: 180,
      height: 16,
    };
    const footerRect = {
      top: 293.9,
      bottom: 313.9,
      left: 360,
      right: 720,
      width: 360,
      height: 20,
    };

    // 1) Desktop middle-line selection colliding with footer -> auto-flips ABOVE (>=10px top margin, 0 footer overlap)
    const deskAbove = clampPillPosition(midLineRect, viewport1280, undefined, {
      isTouch: false,
      avoidRect: footerRect,
    });
    expect(deskAbove.placement).toBe('above');
    expect(deskAbove.y).toBe(222);
    expect(deskAbove.y).toBeGreaterThanOrEqual(10);
    expect(deskAbove.y + 34).toBeLessThanOrEqual(midLineRect.top);
    expect(deskAbove.y + 34).toBeLessThan(footerRect.top);

    // 2) iPad middle-line selection colliding with footer -> auto-flips ABOVE (y=158, 0 footer overlap)
    const ipadAbove = clampPillPosition(midLineRect, viewport1280, undefined, {
      isTouch: true,
      kbInset: 0,
      safeTop: 0,
      avoidRect: footerRect,
    });
    expect(ipadAbove.placement).toBe('above');
    expect(ipadAbove.y).toBe(158);
    expect(ipadAbove.y).toBeGreaterThanOrEqual(10);
    expect(ipadAbove.y + 42).toBeLessThanOrEqual(midLineRect.top);
    expect(ipadAbove.y + 42).toBeLessThan(footerRect.top);

    // 3) Conservative width (>=224px + 4px pad) catches expanded error-state '复制失败 · 重试' (~214px) encroachment on footer
    const edgeFooterRect = {
      top: 293.9,
      bottom: 313.9,
      left: 690,
      right: 840,
      width: 150,
      height: 20,
    };
    const errorWidthFlip = clampPillPosition(midLineRect, viewport1280, undefined, {
      isTouch: false,
      avoidRect: edgeFooterRect,
    });
    expect(errorWidthFlip.placement).toBe('above');
    expect(errorWidthFlip.x + 214).toBeGreaterThan(edgeFooterRect.left);
    expect(errorWidthFlip.y + 34).toBeLessThan(edgeFooterRect.top);

    // 4) Vertically clear upper-line selection & horizontally clear selection stay BELOW
    const upperLineRect = {
      top: 120,
      bottom: 136,
      left: 480,
      right: 660,
      width: 180,
      height: 16,
    };
    const clearVertDesk = clampPillPosition(upperLineRect, viewport1280, undefined, {
      isTouch: false,
      avoidRect: footerRect,
    });
    expect(clearVertDesk.placement).toBe('below');
    expect(clearVertDesk.y).toBe(144);

    const clearVertIpad = clampPillPosition(upperLineRect, viewport1280, undefined, {
      isTouch: true,
      kbInset: 0,
      safeTop: 24,
      avoidRect: footerRect,
    });
    expect(clearVertIpad.placement).toBe('below');
    expect(clearVertIpad.y).toBe(162);

    const narrowLeftFooter = {
      top: 293.9,
      bottom: 313.9,
      left: 100,
      right: 220,
      width: 120,
      height: 20,
    };
    const clearHoriz = clampPillPosition(midLineRect, viewport1280, undefined, {
      isTouch: false,
      avoidRect: narrowLeftFooter,
    });
    expect(clearHoriz.placement).toBe('below');

    // 5) End-to-end extractBubbleSelection + portaled SelectionQuotePill with real .bf-bubble-footer DOM on Desktop & iPad
    for (const mode of [
      { hostPlatform: 'desktop' as const, isControlOnly: false, expectedY: 222, pillH: 34 },
      { hostPlatform: 'ipad' as const, isControlOnly: true, expectedY: 158, pillH: 42 },
    ]) {
      const nativeWrite = vi
        .fn()
        .mockResolvedValueOnce({ ok: false, error: 'denied' })
        .mockResolvedValueOnce({ ok: true });
      mockHostBridge({
        hostPlatform: mode.hostPlatform,
        isControlOnly: mode.isControlOnly,
        writeClipboardText: nativeWrite,
      });
      routerStore.activePane = 'chat';

      const containerEl = document.createElement('div');
      const msgEl = document.createElement('article');
      msgEl.dataset.msgId = '71630';
      msgEl.dataset.senderName = 'TabletBot';
      const bodyEl = document.createElement('div');
      bodyEl.className = 'bf-bubble-body';
      bodyEl.textContent = 'Prefix FOOTER_FLIP_TOKEN suffix.';
      const footerEl = document.createElement('div');
      footerEl.className = 'bf-bubble-footer';
      const actionsEl = document.createElement('div');
      actionsEl.className = 'bf-bubble-actions';
      footerEl.appendChild(actionsEl);
      footerEl.getBoundingClientRect = () =>
        ({
          ...footerRect,
          x: footerRect.left,
          y: footerRect.top,
          toJSON: () => ({}),
        }) as DOMRect;
      msgEl.appendChild(bodyEl);
      msgEl.appendChild(footerEl);
      containerEl.appendChild(msgEl);
      document.body.appendChild(containerEl);

      const pillHost = document.createElement('div');
      containerEl.appendChild(pillHost);

      const prevW = window.innerWidth;
      const prevH = window.innerHeight;
      Object.defineProperty(window, 'innerWidth', { configurable: true, value: 1280 });
      Object.defineProperty(window, 'innerHeight', { configurable: true, value: 844 });

      let loopUnmounted = false;
      const view = render(SelectionQuotePill, {
        target: pillHost,
        props: {
          containerEl,
          convId: CONV_ID,
          disabled: false,
          fallbackSender: 'TabletBot',
        },
      });

      try {
        await tick();
        const textNode = findTextNodeContaining(bodyEl, 'FOOTER_FLIP_TOKEN');
        const start = textNode.textContent!.indexOf('FOOTER_FLIP_TOKEN');
        const range = document.createRange();
        range.setStart(textNode, start);
        range.setEnd(textNode, start + 'FOOTER_FLIP_TOKEN'.length);
        range.getBoundingClientRect = () =>
          ({
            ...midLineRect,
            x: midLineRect.left,
            y: midLineRect.top,
            toJSON: () => ({}),
          }) as DOMRect;
        const sel = window.getSelection()!;
        sel.removeAllRanges();
        sel.addRange(range);

        const extracted = extractBubbleSelection(containerEl);
        expect(extracted?.placement).toBe('above');
        expect(extracted?.y).toBe(mode.expectedY);
        expect((extracted?.y ?? 0) + mode.pillH).toBeLessThan(footerRect.top);

        containerEl.dispatchEvent(new MouseEvent('mouseup', { bubbles: true }));
        await tick();

        const pill = document.querySelector<HTMLElement>('[data-testid="selection-quote-pill"]');
        expect(pill).not.toBeNull();
        expect(pill!.parentElement).toBe(document.body);
        expect(pill!.classList.contains('is-above')).toBe(true);
        expect(pill!.style.top).toBe(`${mode.expectedY}px`);

        // Pointerdown preventDefault + copy error ('复制失败 · 重试') -> retry -> success with 0 focus theft
        const copyBtn = screen.getByTestId('selection-copy-btn');
        const pdEv = new Event('pointerdown', { bubbles: true, cancelable: true });
        copyBtn.dispatchEvent(pdEv);
        expect(pdEv.defaultPrevented).toBe(true);
        expect(window.getSelection()?.toString()).toBe('FOOTER_FLIP_TOKEN');

        await fireEvent.click(copyBtn);
        await Promise.resolve();
        await tick();
        expect(screen.getByTestId('selection-copy-error').textContent).toContain('复制失败 · 重试');
        expect(pill!.style.top).toBe(`${mode.expectedY}px`);
        expect(mode.expectedY + mode.pillH).toBeLessThan(footerRect.top);

        await fireEvent.click(copyBtn);
        await Promise.resolve();
        await tick();
        expect(copyBtn.textContent).toContain('已复制');
        vi.advanceTimersByTime(900);
        await tick();
        expect(document.querySelector('[data-testid="selection-quote-pill"]')).toBeNull();

        view.unmount();
        loopUnmounted = true;
      } finally {
        if (!loopUnmounted) view.unmount();
        Object.defineProperty(window, 'innerWidth', { configurable: true, value: prevW });
        Object.defineProperty(window, 'innerHeight', { configurable: true, value: prevH });
        containerEl.remove();
      }
    }
  });
});
