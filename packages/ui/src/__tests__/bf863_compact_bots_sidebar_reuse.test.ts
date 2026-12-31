// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import App from '../app/App.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { resetRuntimeCoreCredentials, type ViewportMetricsPayload } from '../rpc/host_bridge';
import BotSidebar from '../shells/wide/sidebar/BotSidebar.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function seedWorkspace(): void {
  resetTestHarness();
  workspaceStore.projects = [
    {
      id: 1,
      projUid: 'proj-bf863',
      name: 'BotFlow_C',
      description: 'BF-863 portrait BotSidebar reuse',
      workspacePath: '/tmp/bf',
      archived: false,
      managerBotId: 101,
      stages: [],
      homeModulesOrder: [],
    },
  ];
  workspaceStore.bots = [
    {
      id: 101,
      botUid: 'bot-101',
      projId: 1,
      groupId: null,
      name: '总监·mac',
      role: '一级管理',
      vendor: 'agy',
      model: 'gemini-4-neon-high',
      reasoningTier: 'high',
      permMode: 'default',
      isManager: true,
      orgRole: 'worker',
      dmConvId: 501,
      execDeviceId: 'dev-mac',
      bindEpoch: 1,
      sortOrder: 0,
      hidden: false,
      pinned: true,
      handoffSummary: '',
      extraDirs: [],
    },
    {
      id: 102,
      botUid: 'bot-102',
      projId: 1,
      groupId: null,
      name: '前端研发',
      role: '研发',
      vendor: 'agy',
      model: 'gemini-4-neon-high',
      reasoningTier: 'high',
      permMode: 'default',
      isManager: false,
      orgRole: 'worker',
      parentBotId: 101,
      dmConvId: 502,
      execDeviceId: 'dev-mac',
      bindEpoch: 1,
      sortOrder: 1,
      hidden: false,
      pinned: false,
      handoffSummary: '',
      extraDirs: [],
    },
  ];
  chatStore.conversations = [
    { id: 501, projId: 1, title: '总监·mac', kind: 'dm_human', isGroup: false, memberBotIds: [101], unreadCount: 0, lastSeq: 0, dissolved: false },
    { id: 502, projId: 1, title: '前端研发', kind: 'dm_human', isGroup: false, memberBotIds: [102], unreadCount: 0, lastSeq: 0, dissolved: false },
  ];
  routerStore.projId = 1;
  routerStore.convId = 0;
  routerStore.activePane = 'home';
}

describe('BF-863 (Boss S1228-011651): Portrait BotSidebar 1:1 Reuse & CompactBotsTab Retirement', () => {
  beforeEach(() => {
    cleanup();
    seedWorkspace();
    resetRuntimeCoreCredentials();
    delete window.bfHost;
    mockRpcTransport(async () => ({ ok: true, result: { items: [], has_more: false } }));
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    resetRuntimeCoreCredentials();
    delete window.bfHost;
    vi.restoreAllMocks();
  });

  it('BotSidebar portraitMode renders full-width .is-portrait without inline width or resizer, shows top-left drawer menu button, while wide mode keeps desktop chrome', async () => {
    const onOpenDrawer = vi.fn();
    const onSelectBotConv = vi.fn();

    const portrait = render(BotSidebar, {
      portraitMode: true,
      activeProjId: 1,
      onOpenDrawer,
      onSelectBotConv,
    });
    const aside = portrait.container.querySelector('aside.bf-sidebar') as HTMLElement;
    expect(aside.classList.contains('is-portrait')).toBe(true);
    expect(aside.style.width).toBe('');
    expect(screen.queryByTestId('sidebar-resizer')).toBeNull();
    const drawerBtn = screen.getByTestId('phone-drawer-open-btn');
    expect(drawerBtn.classList.contains('bf-side-drawer-btn')).toBe(true);
    await fireEvent.click(drawerBtn);
    expect(onOpenDrawer).toHaveBeenCalledTimes(1);

    await fireEvent.click(screen.getByTestId('sidebar-bot-102'));
    expect(onSelectBotConv).toHaveBeenCalledWith(1, expect.objectContaining({ id: 102 }));
    portrait.unmount();

    const wide = render(BotSidebar, { activeProjId: 1 });
    const wideAside = wide.container.querySelector('aside.bf-sidebar') as HTMLElement;
    expect(wideAside.classList.contains('is-portrait')).toBe(false);
    expect(wideAside.style.width).toMatch(/\d+px/);
    expect(screen.getByTestId('sidebar-resizer')).toBeTruthy();
    expect(screen.queryByTestId('phone-drawer-open-btn')).toBeNull();
    wide.unmount();
  });

  it('App.svelte phone_portrait renders BotSidebar via botsSlot on Bots tab, hides CompactTopBar (0 redundant project switcher), opens drawer & enters chat on bot click', async () => {
    const emitter: { cb: ((m: ViewportMetricsPayload) => void) | null } = { cb: null };
    window.bfHost = {
      isControlOnly: true,
      hostPlatform: 'ios',
      formFactor: 'phone',
      getCoreEndpoints: () => ({
        apiBaseUrl: 'http://127.0.0.1:41999',
        wsUrl: 'ws://127.0.0.1:41999/ws',
        authToken: 'test-token',
      }),
      onViewportMetrics: (cb: (metrics: ViewportMetricsPayload) => void) => {
        emitter.cb = cb;
        return () => {};
      },
    } as unknown as typeof window.bfHost;

    const view = render(App);
    emitter.cb?.({
      width: 390,
      height: 844,
      formFactor: 'phone',
      sizeClass: 'compact',
      orientation: 'portrait',
      posture: 'flat',
      folded: false,
      safeAreaTop: 47,
      safeAreaBottom: 34,
      safeAreaLeft: 0,
      safeAreaRight: 0,
      keyboardHeight: 0,
    });

    await waitFor(() => expect(screen.getByTestId('phone-shell')).toBeTruthy());
    // Master tab shows clean CompactTopBar with static title and 0 project switcher
    expect(screen.getByTestId('phone-topbar')).toBeTruthy();
    expect(screen.getByTestId('phone-topbar-title').textContent?.trim()).toBe('首页');
    expect(screen.queryByTestId('phone-project-switcher-btn')).toBeNull();

    // Switch to Bots tab -> renders wide BotSidebar in portraitMode and hides CompactTopBar
    await fireEvent.click(screen.getByTestId('phone-nav-bots'));
    await tick();
    expect(screen.queryByTestId('phone-topbar')).toBeNull();
    expect(screen.queryByTestId('phone-project-switcher-btn')).toBeNull();
    const botsAside = screen.getByTestId('phone-bots-tab');
    expect(botsAside.classList.contains('bf-sidebar')).toBe(true);
    expect(botsAside.classList.contains('is-portrait')).toBe(true);

    // Top-left menu button opens CompactLeftDrawer
    await fireEvent.click(screen.getByTestId('phone-drawer-open-btn'));
    await tick();
    expect(screen.getByTestId('phone-left-drawer')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('phone-drawer-scrim'));
    await tick();
    expect(screen.queryByTestId('phone-left-drawer')).toBeNull();

    // Tapping a Bot opens fullscreen CompactChatView directly
    await fireEvent.click(screen.getByTestId('sidebar-bot-102'));
    await waitFor(() => expect(screen.getByTestId('phone-chat-view')).toBeTruthy());
    expect(routerStore.convId).toBe(502);
    expect(routerStore.selectedBotId).toBe(102);
    view.unmount();
  });

  it('retires dead CompactBotsTab.svelte & compact_bots.css (0 dual-track) and enforces <=400L & layer hygiene', () => {
    const uiSrc = path.resolve(process.cwd(), 'src');
    expect(fs.existsSync(path.join(uiSrc, 'shells/compact/CompactBotsTab.svelte'))).toBe(false);
    expect(fs.existsSync(path.join(uiSrc, 'shells/compact/compact_bots.css'))).toBe(false);

    const compactShellSrc = fs.readFileSync(path.join(uiSrc, 'shells/compact/CompactShell.svelte'), 'utf8');
    expect(compactShellSrc).not.toContain('CompactBotsTab');
    expect(compactShellSrc).not.toContain('CompactBotSpaceOverlay');
    expect(compactShellSrc).not.toContain('SETTINGS_SUBPAGE_MAP');
    expect(compactShellSrc).toContain('CompactWorkbenchOverlay');
    expect(compactShellSrc).toContain('botsSlot');
    expect(compactShellSrc.split('\n').length).toBeLessThanOrEqual(400);

    const botSidebarSrc = fs.readFileSync(path.join(uiSrc, 'shells/wide/sidebar/BotSidebar.svelte'), 'utf8');
    expect(botSidebarSrc.split('\n').length).toBeLessThanOrEqual(400);

    const sidebarHeaderSrc = fs.readFileSync(path.join(uiSrc, 'shells/wide/sidebar/SidebarHeader.svelte'), 'utf8');
    expect(sidebarHeaderSrc.split('\n').length).toBeLessThanOrEqual(400);

    // #4439 R1 QC P0 fix: .bf-sidebar.is-portrait MUST reset z-index: auto so it never occludes CompactBottomDock (.ph-dock-host var(--z-sticky)=20)
    const botSidebarCss = fs.readFileSync(path.join(uiSrc, 'shells/wide/sidebar/bot_sidebar.css'), 'utf8');
    const portraitRule = botSidebarCss.match(/\.bf-sidebar\.is-portrait[^{]*\{([^}]*)\}/s);
    expect(portraitRule).toBeTruthy();
    expect(portraitRule![1]).toMatch(/\bz-index:\s*auto\s*;/);
    expect(portraitRule![1]).not.toContain('--z-drawer');
  });
});
