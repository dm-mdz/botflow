import fs from 'node:fs';
import path from 'node:path';
import vm from 'node:vm';
import { fileURLToPath } from 'node:url';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { chatStore } from '../bindings/chat.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import CompactChatComposer from '../shells/compact/CompactChatComposer.svelte';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

const UI_SRC = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const REPO_ROOT = path.resolve(UI_SRC, '../../..');

function readRepoFile(relPath: string): string {
  return fs.readFileSync(path.join(REPO_ROOT, relPath), 'utf8');
}

function evalIosShimSandbox(opts?: { innerWidth?: number; innerHeight?: number }) {
  const shimSrc = readRepoFile('clients/mobile_shells/bridge/bf_mobile_host_shim.js');
  const cssProps: Record<string, string> = {};
  const dataset: Record<string, string> = {};
  const dispatched: Array<{ type: string; detail: unknown }> = [];
  let scrolledTo: [number, number] | null = null;
  let activeBlurred = false;

  const activeEl = {
    tagName: 'TEXTAREA',
    blur: () => {
      activeBlurred = true;
    },
  };
  const docEl = {
    style: { setProperty: (k: string, v: string) => { cssProps[k] = v; } },
    dataset,
    classList: { add: () => undefined, remove: () => undefined },
    scrollTop: 120,
    scrollLeft: 14,
  };
  const bodyEl = { scrollTop: 84, scrollLeft: 6 };

  const win: Record<string, unknown> = {
    innerWidth: opts?.innerWidth ?? 402,
    innerHeight: opts?.innerHeight ?? 874,
    __BF_TABLET_BOOT__: { hostPlatform: 'ios', formFactor: 'phone', sizeClass: 'compact' },
    webkit: { messageHandlers: { bfTabletBridge: { postMessage: () => undefined } } },
    scrollTo: (x: number, y: number) => {
      scrolledTo = [x, y];
    },
    addEventListener: () => undefined,
    dispatchEvent: (ev: { type: string; detail?: unknown }) => {
      dispatched.push({ type: ev.type, detail: ev.detail });
      return true;
    },
  };
  win.window = win;

  class MockCustomEvent {
    type: string;
    detail: unknown;
    constructor(type: string, init?: { detail?: unknown }) {
      this.type = type;
      this.detail = init?.detail;
    }
  }

  vm.runInNewContext(shimSrc, {
    window: win,
    globalThis: win,
    CustomEvent: MockCustomEvent,
    document: {
      documentElement: docEl,
      body: bodyEl,
      activeElement: activeEl,
      hidden: false,
    },
  });

  return {
    shimSrc,
    win,
    cssProps,
    dataset,
    dispatched,
    docEl,
    bodyEl,
    getScrolledTo: () => scrolledTo,
    getActiveBlurred: () => activeBlurred,
    bfHost: win.bfHost as { onViewportMetrics: (cb: (m: Record<string, unknown>) => void) => () => void },
    __bfHostViewportMetrics: win.__bfHostViewportMetrics as (m: Record<string, unknown>) => void,
    __bfHostRotationSettled: win.__bfHostRotationSettled as (m: Record<string, unknown>) => void,
    __bfTabletSetKeyboardInset: win.__bfTabletSetKeyboardInset as (px: number) => void,
  };
}

describe('BF-1183 (#1518): iOS Portrait <-> Landscape Rotation Composer Display & Input Recovery', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    workspaceStore.projects = [normalizeProject({ id: 1, name: 'RotProj', work_dir: '/tmp/rot', manager_bot_id: 11 })];
    workspaceStore.bots = [normalizeBot({ id: 11, proj_id: 1, name: 'RotBot', role: 'worker', vendor: 'deepseek', model: 'deepseek-chat', dm_conv_id: 101 })];
    chatStore.conversations = [
      { id: 101, projId: 1, title: 'RotBot', kind: 'dm_human', isGroup: false, dissolved: false, unreadCount: 0, memberBotIds: [11] },
    ];
    routerStore.projId = 1;
    routerStore.convId = 101;
    routerStore.selectedBotId = 11;
    routerStore.activePane = 'chat';
    mockRpcTransport(async () => ({ ok: true, result: { items: [], messages: [] } }));
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    mockHostBridge(null);
    vi.restoreAllMocks();
  });

  it('1) Shim __bfHostRotationSettled clears stale portrait kb/scroll/focus, emits bf-orientation-settled, keeps <=800L & supports native_resize', () => {
    const sb = evalIosShimSandbox({ innerWidth: 402, innerHeight: 874 });
    expect(sb.shimSrc.split('\n').length).toBeLessThanOrEqual(800);

    const metricsLog: Record<string, unknown>[] = [];
    sb.bfHost.onViewportMetrics((m) => metricsLog.push(m));

    // Portrait with keyboard open (397px)
    sb.__bfHostViewportMetrics({ width: 402, height: 874, orientation: 'portrait', keyboardHeight: 397, safeAreaTop: 62, safeAreaBottom: 34 });
    expect(sb.dataset.kbOpen).toBe('true');
    expect(sb.cssProps['--bf-kb-height']).toBe('397px');
    expect(sb.cssProps['--bf-kb-inset']).toBe('397px');

    // Rotate Portrait -> Landscape: __bfHostRotationSettled resets kb, scroll & blurs orphaned editable
    sb.win.innerWidth = 874;
    sb.win.innerHeight = 402;
    sb.__bfHostRotationSettled({
      width: 874,
      height: 402,
      orientation: 'landscape',
      safeAreaTop: 0,
      safeAreaBottom: 21,
      safeAreaLeft: 62,
      safeAreaRight: 62,
      keyboardHeight: 397,
      resetKeyboard: true,
    });

    expect(sb.getActiveBlurred()).toBe(true);
    expect(sb.getScrolledTo()).toEqual([0, 0]);
    expect(sb.docEl.scrollTop).toBe(0);
    expect(sb.bodyEl.scrollTop).toBe(0);
    expect(sb.dataset.kbOpen).toBe('false');
    expect(sb.cssProps['--bf-kb-height']).toBe('0px');
    expect(sb.cssProps['--bf-kb-inset']).toBe('0px');
    expect(metricsLog.at(-1)?.orientation).toBe('landscape');
    expect(metricsLog.at(-1)?.keyboardHeight).toBe(0);
    const settledEv = sb.dispatched.find((e) => e.type === 'bf-orientation-settled');
    expect(settledEv?.detail).toMatchObject({ width: 874, height: 402, orientation: 'landscape', resetKeyboard: true });

    // BF-1169 merge parity: imeResizeMode='native_resize' dedupes CSS lift to 0px while preserving data-kb-open='true'
    sb.__bfHostViewportMetrics({ width: 402, height: 874, orientation: 'portrait', keyboardHeight: 336, imeResizeMode: 'native_resize' });
    expect(sb.cssProps['--bf-kb-inset']).toBe('0px');
    expect(sb.cssProps['--bf-kb-height']).toBe('0px');
    expect(sb.dataset.kbOpen).toBe('true');
  });

  it('2) CompactChatComposer recovers cleanly on bf-orientation-settled: closes stale popover, resyncs height & accepts input immediately', async () => {
    let draft = 'draft-before-rot';
    const onDraftChange = vi.fn((v: string) => { draft = v; });
    const view = render(CompactChatComposer, {
      props: {
        bot: workspaceStore.bots[0],
        projId: 1,
        convId: 101,
        draftText: draft,
        isStreaming: false,
        sending: false,
        sendError: null,
        modelChipLabel: 'DeepSeek',
        permLabel: '标准审批',
        onDraftChange,
        onSend: vi.fn(),
        onStop: vi.fn(),
      },
    });
    await tick();

    // Open attach popover before rotation
    await fireEvent.click(screen.getByTestId('phone-composer-attach-btn'));
    await tick();
    expect(screen.getByTestId('phone-add-context-menu')).toBeTruthy();

    // Simulate Landscape -> Portrait rotation settle
    window.dispatchEvent(new CustomEvent('bf-orientation-settled', { detail: { width: 402, height: 874, orientation: 'portrait', resetKeyboard: true } }));
    await tick();
    expect(screen.queryByTestId('phone-add-context-menu')).toBeNull();

    // Focus & type into portrait textarea immediately without leaving/re-entering chat
    const ta = screen.getByTestId('phone-composer-input') as HTMLTextAreaElement;
    expect(ta.disabled).toBe(false);
    await fireEvent.focus(ta);
    await fireEvent.input(ta, { target: { value: 'typed-after-portrait-return' } });
    expect(onDraftChange).toHaveBeenCalledWith('typed-after-portrait-return');
    expect(Number.parseInt(ta.style.height || '0', 10)).toBeGreaterThanOrEqual(34);
    view.unmount();
  });

  it('3) ComposerBar recovers cleanly on bf-orientation-settled: closes popover, resyncs height & preserves draftsStore continuity', async () => {
    draftsStore.setText(101, 'from-portrait-draft');
    const view = render(ComposerBar, {
      props: {
        convId: 101,
        botId: 11,
        initialVendor: 'deepseek',
        initialModel: 'deepseek-chat',
      },
    });
    await tick();

    const ta = screen.getByTestId('composer-textarea') as HTMLTextAreaElement;
    expect(ta.value).toBe('from-portrait-draft');
    expect(ta.disabled).toBe(false);

    // Fire orientation settle & verify textarea stays editable and updates draftsStore
    window.dispatchEvent(new CustomEvent('bf-orientation-settled', { detail: { width: 874, height: 402, orientation: 'landscape', resetKeyboard: true } }));
    window.dispatchEvent(new Event('orientationchange'));
    await tick();

    await fireEvent.focus(ta);
    await fireEvent.input(ta, { target: { value: 'typed-in-landscape-after-rot' } });
    expect(draftsStore.get(101).text).toBe('typed-in-landscape-after-rot');
    expect(Number.parseInt(ta.style.height || '0', 10)).toBeGreaterThanOrEqual(24);
    view.unmount();
  });

  it('4) Enforces Swift, App.svelte & line-budget invariants for BF-1183 (0 CADisplayLink regression, compact_loc <= +10L, phone landscape kb TitleBar reclaim)', () => {
    const vcSrc = readRepoFile('clients/mobile_shells/ios/TabletWebViewController.swift');
    const kbSrc = readRepoFile('clients/mobile_shells/ios/TabletWebViewKeyboardThemeExt.swift');
    const appSrc = readRepoFile('packages/ui/src/app/App.svelte');
    const compactCompSrc = readRepoFile('packages/ui/src/shells/compact/CompactChatComposer.svelte');

    expect(vcSrc).toContain('handleBF1183RotationTransition(to: size, with: coordinator)');
    expect(vcSrc).toContain('internal var isRotatingInterface: Bool = false');
    expect(kbSrc).toContain('view.endEditing(true)');
    expect(kbSrc).toContain('guard !isRotatingInterface else { return }');
    expect(kbSrc).toContain('window.__bfHostRotationSettled');

    expect(appSrc).toContain("window.addEventListener('bf-orientation-settled', onOrientationSettled)");
    expect(appSrc).toContain("not([data-device-profile='desktop']):not([data-device-profile='ipad'])");
    expect(compactCompSrc.split('\n').length).toBeLessThanOrEqual(381);
  });
});
