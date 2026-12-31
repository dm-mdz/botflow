import { cleanup, fireEvent, render } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { flushSync, tick } from 'svelte';
import App from '../app/App.svelte';
import BotAvatar from '../components/common/BotAvatar.svelte';
import TurnProcessPanel from '../components/chat/TurnProcessPanel.svelte';
import * as plushMotion from '../components/common/plush_motion';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { mockRpcTransport } from './test_harness';

async function readTextFile(relPathFromTestFile: string): Promise<string> {
  const fsId: string = 'node:fs';
  const fsMod = (await import(/* @vite-ignore */ fsId)) as {
    readFileSync: (p: URL, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync(new URL(relPathFromTestFile, import.meta.url), 'utf-8');
}

describe('ANOM-13 / BF-621: Electron renderer+GPU 196% CPU & Home idle CPU guards', () => {
  beforeEach(() => {
    workspaceStore.bots = [];
    vi.useRealTimers();
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
    vi.useRealTimers();
  });

  it('mounts 0 live canvases and 0 SVG eye rigs for busy/thinking BotAvatars across compact and hero sizes', () => {
    for (const status of ['busy', 'thinking'] as const) {
      for (const size of [20, 28, 36, 56]) {
        const res = render(BotAvatar, {
          name: `Bot-${status}-${size}`,
          status,
          size,
          animated: true,
          showStatus: true,
        });
        expect(res.container.querySelectorAll('canvas')).toHaveLength(0);
        expect(res.container.querySelectorAll('.bf-plush-eyes')).toHaveLength(0);
        const root = res.container.querySelector('[data-testid="bot-avatar"]');
        expect(root?.getAttribute('data-anim')).toBe(status);
        const propTestId = status === 'busy' ? 'bot-prop-laptop' : 'bot-prop-think';
        expect(res.container.querySelector(`[data-testid="${propTestId}"]`)).toBeTruthy();
        res.unmount();
      }
    }
  });

  it('memoizes BotAvatar plush paint signature and avoids re-querying static cache on unrelated store ticks', () => {
    const cacheSpy = vi
      .spyOn(plushMotion, 'getCachedPlushStaticDataUrl')
      .mockReturnValue('data:image/png;base64,AAAA');

    workspaceStore.bots = [
      {
        id: 701,
        botUid: 'b-701',
        projId: 1,
        name: 'WorkerA',
        role: 'dev',
        vendor: 'agy',
        model: 'gemini-3-pro',
        status: 'busy',
        isManager: false,
        avatarJson: JSON.stringify({ shape: 'round', palette: 'mint', eyes: 'dot' }),
      } as never,
    ];

    const res = render(BotAvatar, { botId: 701, size: 34, animated: true });
    expect(cacheSpy).toHaveBeenCalledTimes(1);

    // Mutate workspaceStore.bots with fresh array + fresh bot object but identical avatarJson
    workspaceStore.bots = [
      {
        id: 701,
        botUid: 'b-701',
        projId: 1,
        name: 'WorkerA-Renamed',
        role: 'dev',
        vendor: 'agy',
        model: 'gemini-3-pro',
        status: 'busy',
        isManager: false,
        avatarJson: JSON.stringify({ shape: 'round', palette: 'mint', eyes: 'dot' }),
      } as never,
    ];
    flushSync();

    expect(cacheSpy).toHaveBeenCalledTimes(1);
    res.unmount();
  });

  it('eliminates continuous infinite 60fps repaint animations across avatar, home, chat, and composer CSS', async () => {
    const botAvatarCss = await readTextFile('../components/common/bot_avatar.css');
    expect(botAvatarCss.length).toBeGreaterThan(200);
    // Owner Rule 2026-12-19 (#21793): 0 animations on idle/steady/eye-rig states;
    // lightweight GPU-composited motion allowed ONLY on active busy/thinking states.
    expect(botAvatarCss).not.toMatch(/animation\s*:[^;]*bf-eye-think-gaze[^;]*infinite/);
    expect(botAvatarCss).not.toMatch(/animation\s*:[^;]*bf-eye-scan[^;]*infinite/);
    expect(botAvatarCss).not.toMatch(/animation\s*:[^;]*bf-plush-work-tap[^;]*infinite/);
    expect(botAvatarCss).not.toMatch(/animation\s*:[^;]*bf-plush-breathe[^;]*infinite/);
    expect(botAvatarCss).not.toMatch(/animation\s*:[^;]*bf-plush-sleep[^;]*infinite/);
    expect(botAvatarCss).not.toMatch(/animation\s*:[^;]*bf-zzz-drift[^;]*infinite/);
    expect(botAvatarCss).not.toMatch(/\.bf-anim-(?:idle|still|paused|offline|waiting|error)[^{]*\{[^}]*animation\s*:/);

    const homeTaskCss = await readTextFile('../shells/wide/home/home_task_board.css');
    expect(homeTaskCss.length).toBeGreaterThan(200);
    expect(homeTaskCss).not.toMatch(/infinite/);
    expect(homeTaskCss).not.toMatch(/bf-htb-blink/);

    const homePaneCss = await readTextFile('../shells/wide/home/home_pane.css');
    expect(homePaneCss.length).toBeGreaterThan(200);
    expect(homePaneCss).not.toMatch(/infinite/);
    expect(homePaneCss).not.toMatch(/bf-hc-indet/);

    const homeStripCss = await readTextFile('../shells/wide/home/home_bot_strip.css');
    expect(homeStripCss.length).toBeGreaterThan(200);
    expect(homeStripCss).not.toMatch(/infinite/);
    expect(homeStripCss).not.toMatch(/bf-hb-indet/);

    const chatPaneCss = await readTextFile('../components/chat/chat_pane.css');
    expect(chatPaneCss.length).toBeGreaterThan(200);
    expect(chatPaneCss).not.toMatch(/infinite/);
    expect(chatPaneCss).not.toMatch(/bf-scroll-pulse/);

    const composerBarCss = await readTextFile('../components/chat/composer_bar.css');
    const composerPopoversCss = await readTextFile('../components/chat/composer_bar_popovers.css');
    expect(composerBarCss.length).toBeGreaterThan(200);
    expect(composerPopoversCss.length).toBeGreaterThan(200);
    // BF-860: 0 idle/non-voice infinite animations; allow active-only .is-voice-*::before bf-angle-spin
    expect(composerPopoversCss).not.toMatch(/infinite/);
    const restBoxBefore = composerBarCss.match(/\.bf-cp-box::before\s*\{([^}]*)\}/);
    expect(restBoxBefore?.[1]).toContain('content: none;');
    expect(restBoxBefore?.[1]).toContain('animation: none;');
    expect(composerBarCss).toContain('@keyframes bf-angle-spin');
    expect(composerBarCss).toContain('html.bf-window-hidden .bf-cp-box::before');
    expect(composerBarCss).toContain('@media (prefers-reduced-motion: reduce)');
    const infiniteRules = Array.from(composerBarCss.matchAll(/([^{}@]+)\{([^{}]*infinite[^{}]*)\}/g));
    expect(infiniteRules).toHaveLength(3);
    for (const [, sel, body] of infiniteRules) {
      expect(sel.trim()).toMatch(/^\.bf-cp-box\.is-voice-(listening|speaking|transcribing)::before$/);
      expect(body).toMatch(/animation:\s*bf-angle-spin\s+(4\.6s|2\.2s|1\.6s)\s+linear\s+infinite\s*;/);
    }
  });

  it('removes idle will-change GPU layer promotion on activity rail and hardens bf-window-hidden throttling', async () => {
    const railCss = await readTextFile('../shells/wide/sidebar/activity_rail.css');
    expect(railCss.length).toBeGreaterThan(200);
    const baseSlideMatch = railCss.match(/\.bf-brand-slide\s*\{([^}]*)\}/);
    expect(baseSlideMatch).toBeTruthy();
    expect(baseSlideMatch?.[1]).not.toMatch(/will-change/);

    const appCss = await readTextFile('../styles/app.css');
    expect(appCss.length).toBeGreaterThan(200);
    const hiddenBlock = appCss.match(/\.bf-window-hidden\s*\*[^{]*\{([^}]*)\}/);
    expect(hiddenBlock).toBeTruthy();
    expect(hiddenBlock?.[1]).toContain('animation-play-state: paused !important;');
    expect(hiddenBlock?.[1]).toContain('transition: none !important;');
    expect(hiddenBlock?.[1]).toContain('will-change: auto !important;');
  });

  it('pauses TurnProcessPanel 1s elapsed setInterval on window blur and resumes on focus', () => {
    vi.useFakeTimers();
    const setIntSpy = vi.spyOn(globalThis, 'setInterval');
    const clearIntSpy = vi.spyOn(globalThis, 'clearInterval');

    const res = render(TurnProcessPanel, {
      status: 'streaming',
      hasContent: false,
      startedAt: Date.now() - 3000,
      reasoning: 'analyzing',
      toolSteps: [],
    });

    const initialSets = setIntSpy.mock.calls.length;
    expect(initialSets).toBeGreaterThanOrEqual(1);

    window.dispatchEvent(new Event('blur'));
    flushSync();
    expect(clearIntSpy.mock.calls.length).toBeGreaterThanOrEqual(1);

    const setsWhileBlurred = setIntSpy.mock.calls.length;
    vi.advanceTimersByTime(5000);
    expect(setIntSpy.mock.calls.length).toBe(setsWhileBlurred);

    window.dispatchEvent(new Event('focus'));
    flushSync();
    expect(setIntSpy.mock.calls.length).toBeGreaterThan(setsWhileBlurred);

    res.unmount();
  });

  it('keeps HomePane and BotSidebar+ChatPane mounted via .bf-pane-hidden across Home <-> Chat switches without teardown/remount or hidden shortcut leaks', async () => {
    mockRpcTransport(async () => ({ ok: true, result: { items: [], projects: [], bots: [], convs: [] } }));
    routerStore.activePane = 'home';
    routerStore.workbenchOpen = false;

    const appCss = await readTextFile('../styles/app.css');
    expect(appCss).toContain('.bf-pane-hidden');
    expect(appCss).toContain('display: none !important;');

    const view = render(App);
    await tick();

    const homeRootBefore = view.container.querySelector('.bf-home');
    expect(homeRootBefore).toBeTruthy();
    expect(homeRootBefore?.closest('.bf-pane-slot')?.classList.contains('bf-pane-hidden')).toBe(false);
    // Chat is lazily unmounted until first visit
    expect(view.container.querySelector('.bf-chat')).toBeNull();

    // First switch Home -> Chat mounts BotSidebar + ChatPane and hides HomePane without destroying it
    routerStore.navigate('chat');
    await tick();
    const homeRootWhileChat = view.container.querySelector('.bf-home');
    const chatRootFirst = view.container.querySelector('.bf-chat');
    const sidebarFirst = view.container.querySelector('.bf-sidebar');
    expect(homeRootWhileChat).toBe(homeRootBefore);
    expect(homeRootWhileChat?.closest('.bf-pane-slot')?.classList.contains('bf-pane-hidden')).toBe(true);
    expect(chatRootFirst).toBeTruthy();
    expect(chatRootFirst?.closest('.bf-pane-slot')?.classList.contains('bf-pane-hidden')).toBe(false);
    expect(sidebarFirst).toBeTruthy();
    expect(sidebarFirst?.closest('.bf-pane-slot-side')?.classList.contains('bf-pane-hidden')).toBe(false);

    // Switch Chat -> Home hides BotSidebar + ChatPane without destroying them; Ctrl+F on Home does NOT open Chat search
    routerStore.navigate('home');
    await tick();
    expect(view.container.querySelector('.bf-home')).toBe(homeRootBefore);
    expect(homeRootBefore?.closest('.bf-pane-slot')?.classList.contains('bf-pane-hidden')).toBe(false);
    expect(view.container.querySelector('.bf-chat')).toBe(chatRootFirst);
    expect(chatRootFirst?.closest('.bf-pane-slot')?.classList.contains('bf-pane-hidden')).toBe(true);
    expect(sidebarFirst?.closest('.bf-pane-slot-side')?.classList.contains('bf-pane-hidden')).toBe(true);

    await fireEvent.keyDown(window, { key: 'f', ctrlKey: true });
    await tick();
    expect(view.container.querySelector('.bf-search-bar')).toBeNull();

    // Switch back Home -> Chat reuses exact same DOM subtree (0 remount)
    routerStore.navigate('chat');
    await tick();
    expect(view.container.querySelector('.bf-chat')).toBe(chatRootFirst);
    expect(view.container.querySelector('.bf-sidebar')).toBe(sidebarFirst);
    expect(chatRootFirst?.closest('.bf-pane-slot')?.classList.contains('bf-pane-hidden')).toBe(false);

    view.unmount();
  });
});
