// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, render, screen } from '@testing-library/svelte';
import { createRawSnippet, tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import BotAvatar from '../components/common/BotAvatar.svelte';
import ModalShell from '../components/common/ModalShell.svelte';
import { formatMsTime } from '../components/workbench/tasks/task_wire';
import WideShell from '../shells/wide/WideShell.svelte';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

const UI_SRC_ROOT = path.resolve(process.cwd(), 'src');
const readUi = (rel: string): string => fs.readFileSync(path.join(UI_SRC_ROOT, rel), 'utf8');

function makeShellMock() {
  return {
    activeProjId: 1,
    activeConvId: 0,
    sidebarOpen: true,
    notifOpen: false,
    selectProject: vi.fn(),
    selectAllProjects: vi.fn(),
    selectBotConv: vi.fn(),
    selectConv: vi.fn(),
    openCreateProj: vi.fn(),
    openEditProj: vi.fn(),
    openEditProjById: vi.fn(),
    openCreateBot: vi.fn(),
    openEditBot: vi.fn(),
    openCreateGroup: vi.fn(),
    setNotifOpen: vi.fn(),
    openAccountModal: vi.fn(),
    openSettings: vi.fn(),
  } as never;
}

describe('P1 BF-1060 Rank #3/#4/#5a: Zero-Downgrade Smoothness (WideShell LRU, Intl Singletons, BotAvatar Offscreen/Scroll Pause, ModalShell rAF Focus)', () => {
  beforeEach(() => {
    vi.useFakeTimers();
    cleanup();
    resetTestHarness();
    mockHostBridge(null);
    mockRpcTransport(async () => ({ ok: true, result: {} }));
    workspaceStore.projects = [
      { id: 1, projUid: 'p1', name: 'Demo', description: '', workspacePath: '/workspace/demo', archived: false, managerBotId: 10, stages: [], homeModulesOrder: [] },
    ];
    routerStore.activePane = 'home';
    routerStore.projId = 1;
    routerStore.workbenchOpen = false;
  });

  afterEach(() => {
    cleanup();
    mockHostBridge(null);
    mockRpcTransport(null);
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('Rank #3: WideShell keeps home & chat warm while LRU-capping hidden secondary panes (<=1) and unmounting idle secondary panes after 45s', async () => {
    const wideSrc = readUi('shells/wide/WideShell.svelte');
    expect(wideSrc).toContain('SECONDARY_PANE_IDLE_UNMOUNT_MS = 45_000');
    expect(wideSrc).toContain('MAX_WARM_SECONDARY_PANES = 1');

    const view = render(WideShell, {
      shell: makeShellMock(),
      onToggleSidebar: vi.fn(),
      onToggleWorkbench: vi.fn(),
      onOpenWorkbenchTab: vi.fn(),
      onCreateDirect: vi.fn(),
      onOpenSettings: vi.fn(),
    });
    await tick();

    // Visit chat (primary) -> both home & chat mounted
    routerStore.navigate('chat');
    await tick();
    expect(view.container.querySelectorAll('.bf-main .bf-pane-slot').length).toBe(2);

    // Visit tasks -> tools -> usage: hidden secondary panes capped at MAX_WARM_SECONDARY_PANES=1
    // (home + chat + tools[hidden warm] + usage[active] = 4 slots max, tasks evicted immediately!)
    routerStore.navigate('tasks');
    await tick();
    routerStore.navigate('tools');
    await tick();
    routerStore.navigate('usage');
    await tick();
    expect(view.container.querySelectorAll('.bf-main .bf-pane-slot').length).toBe(4);

    // Return to home -> usage stays warm (1 hidden secondary), tools evicted; after 45s idle usage also unmounts!
    routerStore.navigate('home');
    await tick();
    expect(view.container.querySelectorAll('.bf-main .bf-pane-slot').length).toBe(3);

    await vi.advanceTimersByTimeAsync(45_000 + 100);
    await tick();
    // Only primary warm panes (home + chat) remain mounted!
    expect(view.container.querySelectorAll('.bf-main .bf-pane-slot').length).toBe(2);
    view.unmount();

    // app.css pauses avatar/prop animations inside .bf-pane-hidden (zero universal * selector per RC4)
    const appCss = readUi('styles/app.css');
    expect(appCss).toMatch(/\.bf-pane-hidden\s+\.bf-avatar-stage,\s*\.bf-pane-hidden\s+\.bf-prop\s*\{[^}]*animation-play-state:\s*paused\s*!important;/s);
    expect(appCss).not.toContain('.bf-pane-hidden *');
  });

  it('Rank #3: task_wire.ts & Usage components use singleton Intl formatters (0 per-row toLocaleString calls)', () => {
    expect(formatMsTime(0)).toBe('—');
    expect(formatMsTime(Date.UTC(2026, 0, 15, 8, 30))).toMatch(/\d{2}\/\d{2}/);

    const taskWireSrc = readUi('components/workbench/tasks/task_wire.ts');
    expect(taskWireSrc).toContain('new Intl.DateTimeFormat(');
    expect(taskWireSrc).not.toContain('.toLocaleString(');

    for (const rel of [
      'components/settings/usage/UsageBreakdownSection.svelte',
      'components/settings/usage/UsageHeroSummary.svelte',
      'components/settings/usage/BudgetEnvPanel.svelte',
    ]) {
      const src = readUi(rel);
      expect(src).not.toContain('.toLocaleString(');
    }
    expect(readUi('components/settings/usage/UsageBreakdownSection.svelte')).toContain('new Intl.NumberFormat()');
  });

  it('Rank #4 (Boss Hard Redline #1): preserves ALL visible BotAvatar animations (compact/mini/hero) and pauses ONLY when offscreen, hidden pane, or active scroll', async () => {
    const avatarCss = readUi('components/common/bot_avatar.css');
    // Visible animations MUST remain ungated across all sizes (NO .is-hero gate!)
    expect(avatarCss).toMatch(/\.bf-anim-busy\s+\.bf-prop-laptop\s*\{\s*animation:\s*bf-prop-float/s);
    expect(avatarCss).toMatch(/\.bf-anim-busy\s+\.bf-prop-laptop-line\s*\{\s*animation:\s*bf-code-pulse/s);
    expect(avatarCss).toMatch(/\.bf-anim-thinking\s+\.bf-prop-dot\s*\{\s*animation:\s*bf-dot-wave/s);
    expect(avatarCss).not.toMatch(/\.is-hero\s+\.bf-prop-laptop/);

    // Pause strictly on offscreen, hidden pane, and active scroll
    expect(avatarCss).toContain('.bf-avatar-offscreen');
    expect(avatarCss).toContain('.bf-pane-hidden .bf-avatar-stage');
    expect(avatarCss).toContain('.bf-virtual-list.is-scrolling .bf-avatar-stage');
    expect(avatarCss).toContain('.bf-virtual-list.is-scrolling .bf-prop');

    // Offscreen IntersectionObserver pauses even when animated=false & propState=busy
    let ioCallback: IntersectionObserverCallback | null = null;
    class MockIO implements IntersectionObserver {
      readonly root = null;
      readonly rootMargin = '0px';
      readonly thresholds = [0];
      constructor(cb: IntersectionObserverCallback) { ioCallback = cb; }
      observe(): void {}
      unobserve(): void {}
      disconnect(): void {}
      takeRecords(): IntersectionObserverEntry[] { return []; }
    }
    vi.stubGlobal('IntersectionObserver', MockIO);

    const avView = render(BotAvatar, { botId: 10, name: 'Worker', status: 'busy', size: 28, animated: true, showProps: true });
    await tick();
    const root = avView.getByTestId('bot-avatar');
    expect(root.classList.contains('bf-avatar-offscreen')).toBe(false);
    expect(ioCallback).toBeTruthy();
    ioCallback!([{ target: root, isIntersecting: false } as unknown as IntersectionObserverEntry], {} as IntersectionObserver);
    await tick();
    expect(root.classList.contains('bf-avatar-offscreen')).toBe(true);
    ioCallback!([{ target: root, isIntersecting: true } as unknown as IntersectionObserverEntry], {} as IntersectionObserver);
    await tick();
    expect(root.classList.contains('bf-avatar-offscreen')).toBe(false);
    avView.unmount();
  });

  it('Rank #5a (Boss Hard Redline #2): ModalShell preserves desktop backdrop-filter: blur(6px) and defers preventScroll focus via rAF with cleanup cancel', async () => {
    const modalSrc = readUi('components/common/ModalShell.svelte');
    expect(modalSrc).toContain('backdrop-filter: blur(6px);');
    expect(modalSrc).toContain('-webkit-backdrop-filter: blur(6px);');
    expect(modalSrc).toContain('focus({ preventScroll: true })');
    expect(modalSrc).not.toContain('queueMicrotask(() => { dialogEl?.focus(); })');

    const rafQueue: Array<{ id: number; cb: FrameRequestCallback }> = [];
    let nextRafId = 1;
    const cancelSpy = vi.fn((id: number) => {
      const idx = rafQueue.findIndex((r) => r.id === id);
      if (idx >= 0) rafQueue.splice(idx, 1);
    });
    vi.stubGlobal('requestAnimationFrame', (cb: FrameRequestCallback) => {
      const id = nextRafId++;
      rafQueue.push({ id, cb });
      return id;
    });
    vi.stubGlobal('cancelAnimationFrame', cancelSpy);

    const triggerBtn = document.createElement('button');
    document.body.appendChild(triggerBtn);
    const triggerFocusSpy = vi.spyOn(triggerBtn, 'focus');
    triggerBtn.focus();

    const bodySnippet = createRawSnippet(() => ({ render: () => '<div>Modal Body</div>' }));
    const view = render(ModalShell, { open: true, title: 'Settings', onClose: vi.fn(), children: bodySnippet });
    await tick();

    const dialog = screen.getByRole('dialog');
    const dialogFocusSpy = vi.spyOn(dialog, 'focus');
    // Not focused synchronously before rAF fires
    expect(dialogFocusSpy).not.toHaveBeenCalled();
    expect(rafQueue.length).toBeGreaterThanOrEqual(1);

    // Flush rAF -> dialog receives focus({ preventScroll: true })
    rafQueue.shift()!.cb(16);
    expect(dialogFocusSpy).toHaveBeenCalledWith({ preventScroll: true });

    // Unmount -> restores previous focus with preventScroll: true via rAF
    view.unmount();
    expect(rafQueue.length).toBeGreaterThanOrEqual(1);
    rafQueue.shift()!.cb(32);
    expect(triggerFocusSpy).toHaveBeenCalledWith({ preventScroll: true });
    triggerBtn.remove();
  });
});
