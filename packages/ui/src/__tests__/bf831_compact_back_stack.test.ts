import fs from 'node:fs';
import path from 'node:path';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { chatStore } from '../bindings/chat.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { LocalMediaGallery } from '../components/common';
import CompactShell from '../shells/compact/CompactShell.svelte';
import { BACK_PRIORITY, registerCompactBackHandler, type CompactBackDetail } from '../shells/compact/compact_back_stack';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function dispatchSystemBack(source = 'android_back'): CompactBackDetail {
  const detail: CompactBackDetail = { source, handled: false, layer: '' };
  const ev = new CustomEvent('bf:phone-back', { cancelable: true, detail });
  window.dispatchEvent(ev);
  if (ev.defaultPrevented) detail.handled = true;
  return detail;
}

function seedShellWorkspace(): void {
  workspaceStore.projects = [
    {
      id: 1,
      projUid: 'proj-831',
      name: 'BackStack Project',
      description: '',
      workspacePath: '/tmp/bf-831',
      managerBotId: 11,
      stages: [],
      homeModulesOrder: [],
      archived: false,
    },
    {
      id: 2,
      projUid: 'proj-832',
      name: 'Second Project',
      description: '',
      workspacePath: '/tmp/bf-832',
      managerBotId: 11,
      stages: [],
      homeModulesOrder: [],
      archived: false,
    },
  ];
  workspaceStore.bots = [
    {
      id: 11,
      botUid: 'bot-11',
      projId: 1,
      groupId: 0,
      name: 'AlphaBot',
      role: 'worker',
      isManager: false,
      orgRole: 'worker',
      vendor: 'agy',
      model: 'gemini-2.5-pro',
      reasoningTier: 'high',
      permMode: 'standard',
      dmConvId: 831,
      execDeviceId: 'dev-mac',
      bindEpoch: 1,
      sortOrder: 0,
      hidden: false,
      pinned: false,
      handoffSummary: '',
      extraDirs: [],
    },
  ];
  chatStore.conversations = [
    {
      id: 831,
      projId: 1,
      title: 'AlphaBot',
      isGroup: false,
      memberBotIds: [11],
      dissolved: false,
      unreadCount: 0,
    },
  ];
  chatStore.messagesByConv = { 831: [] };
  clusterStore.nodes = [
    {
      deviceId: 'dev-mac',
      name: 'Mac Mini',
      osLabel: 'macOS',
      online: true,
      isPrimary: true,
      isLocal: false,
      rttMs: 12,
      deviceFormFactor: 'desktop',
      roleTier: 20,
      harnessCaps: {},
      remoteControlAllowed: true,
    },
  ];
  clusterStore.status = { ...clusterStore.status, primaryDeviceId: 'dev-mac', primaryDeviceName: 'Mac Mini' };
  routerStore.projId = 1;
}

describe('BF-831: 10-tier Compact back-stack deterministic unwind contract', () => {
  beforeEach(() => {
    resetTestHarness();
    mockRpcTransport(async () => ({ ok: true, result: { items: [], messages: [], has_more: false } }));
    seedShellWorkspace();
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('dispatches handlers in strict descending priority order and returns handled=false at root', () => {
    const order: string[] = [];
    const active = { lightbox: true, modal: true, popover: true, sheet: true, shell: true };
    const u1 = registerCompactBackHandler(BACK_PRIORITY.SHELL_ROOT, 'shell_root', () => {
      if (!active.shell) return false;
      active.shell = false;
      order.push('shell');
      return 'non_root_tab';
    });
    const u2 = registerCompactBackHandler(BACK_PRIORITY.CHAT_POPOVER, 'composer_or_header_popover', () => {
      if (!active.popover) return false;
      active.popover = false;
      order.push('popover');
      return true;
    });
    const u3 = registerCompactBackHandler(BACK_PRIORITY.IMAGE_LIGHTBOX, 'image_lightbox', () => {
      if (!active.lightbox) return false;
      active.lightbox = false;
      order.push('lightbox');
      return true;
    });
    const u4 = registerCompactBackHandler(BACK_PRIORITY.NESTED_MODAL, 'nested_modal', () => {
      if (!active.modal) return false;
      active.modal = false;
      order.push('modal');
      return true;
    });
    const u5 = registerCompactBackHandler(BACK_PRIORITY.TAB_SHEET, 'tab_sheet', () => {
      if (!active.sheet) return false;
      active.sheet = false;
      order.push('sheet');
      return true;
    });

    expect(dispatchSystemBack()).toEqual({ source: 'android_back', handled: true, layer: 'image_lightbox' });
    expect(dispatchSystemBack()).toEqual({ source: 'android_back', handled: true, layer: 'nested_modal' });
    expect(dispatchSystemBack()).toEqual({ source: 'android_back', handled: true, layer: 'composer_or_header_popover' });
    expect(dispatchSystemBack()).toEqual({ source: 'android_back', handled: true, layer: 'tab_sheet' });
    expect(dispatchSystemBack()).toEqual({ source: 'android_back', handled: true, layer: 'non_root_tab' });
    expect(dispatchSystemBack()).toEqual({ source: 'android_back', handled: false, layer: '' });
    expect(order).toEqual(['lightbox', 'modal', 'popover', 'sheet', 'shell']);

    u1(); u2(); u3(); u4(); u5();
  });

  it('unwinds nested CompactShell stack: BotModal -> BotSpace -> HeaderPopover -> Chat -> Non-Root Tab -> Root(false)', async () => {
    render(CompactShell, {
      props: { initialTab: 'bots', initialChatConvId: 831 },
    });
    await tick();

    // Open CompactWorkbenchOverlay (priority 75) first, then header perspective popover (priority 80) so attachPopoverDismiss (T4-ISS-16) stays open for LIFO unwind test
    await fireEvent.click(screen.getByTestId('phone-chat-botspace-trigger'));
    await tick();
    expect(screen.getByTestId('phone-bot-space-overlay')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('chat-conv-switcher-btn'));
    await tick();
    expect(screen.getByTestId('phone-chat-perspective-menu')).toBeTruthy();
    routerStore.botModalMode = 'edit';
    routerStore.botModalTargetId = 11;
    await tick();

    // #1 closes header popover (priority 80) before CompactWorkbenchOverlay (priority 75)
    expect(dispatchSystemBack()).toMatchObject({ handled: true, layer: 'composer_or_header_popover' });
    await tick();
    expect(screen.queryByTestId('phone-chat-perspective-menu')).toBeNull();
    expect(screen.getByTestId('phone-bot-space-overlay')).toBeTruthy();

    // #2 closes CompactWorkbenchOverlay (priority 75) while canonical BotModal stays open
    expect(dispatchSystemBack()).toMatchObject({ handled: true, layer: 'compact_workbench_overlay' });
    await tick();
    expect(screen.queryByTestId('phone-bot-space-overlay')).toBeNull();
    expect(routerStore.botModalMode).toBe('edit');

    // #3 closes canonical BotModal via routerStore.closeTopOverlay() (canonical_overlay)
    expect(dispatchSystemBack()).toMatchObject({ handled: true, layer: 'canonical_overlay' });
    await tick();
    expect(routerStore.botModalMode).toBeNull();
    expect(screen.getByTestId('phone-chat-view')).toBeTruthy();

    // #4 exits fullscreen chat -> returns to non-root 'bots' tab
    expect(dispatchSystemBack()).toMatchObject({ handled: true, layer: 'fullscreen_chat' });
    await tick();
    expect(screen.queryByTestId('phone-chat-view')).toBeNull();

    // #5 switches non-root tab ('bots') -> 'master'
    expect(dispatchSystemBack()).toMatchObject({ handled: true, layer: 'non_root_tab' });
    await tick();

    // #6 at root returns handled=false so Android calls moveTaskToBack(true) & iOS no-ops
    expect(dispatchSystemBack()).toEqual({ source: 'android_back', handled: false, layer: '' });
  });

  it('unwinds CompactLeftDrawer (shell_sheet), DevicesTab detail sheet, and unified LocalMediaGallery (priority 100) cleanly with 0 project switcher', async () => {
    const lbClose = vi.fn();
    render(CompactShell, { props: { initialTab: 'devices' } });
    const lbView = render(LocalMediaGallery, {
      props: {
        layout: 'compact',
        image: {
          path: 'sample.png',
          name: 'sample.png',
          kind: 'image',
          url: 'data:image/png;base64,iVBORw0KGgo=',
          originalUrl: 'data:image/png;base64,iVBORw0KGgo=',
        },
        onClose: lbClose,
      },
    });
    await tick();

    // Priority 100 lightbox intercepts before devices tab
    expect(dispatchSystemBack('ios_edge_swipe')).toEqual({
      source: 'ios_edge_swipe',
      handled: true,
      layer: 'image_lightbox',
    });
    expect(lbClose).toHaveBeenCalledTimes(1);
    lbView.unmount();

    // Open DevicesTab detail sheet (priority 75) -> unwinds without leaving devices tab
    await fireEvent.click(screen.getByTestId('phone-device-card-dev-mac').querySelector('button')!);
    await tick();
    expect(dispatchSystemBack()).toMatchObject({ handled: true, layer: 'tab_sheet' });
    await tick();
    expect(screen.getByTestId('phone-devices-tab')).toBeTruthy();

    // BF-872: portrait project switcher is retired; opening LeftDrawer (shell_sheet) unwinds before switching tab
    expect(screen.queryByTestId('phone-project-switcher-btn')).toBeNull();
    await fireEvent.click(screen.getByTestId('phone-drawer-open-btn'));
    await tick();
    expect(screen.getByTestId('phone-left-drawer')).toBeTruthy();
    expect(dispatchSystemBack()).toMatchObject({ handled: true, layer: 'shell_sheet' });
    await tick();
    expect(screen.queryByTestId('phone-left-drawer')).toBeNull();
    expect(screen.getByTestId('phone-devices-tab')).toBeTruthy();
  });

  it('S5A-MOB-02: Android/iOS/OHOS native back JS expressions evaluate handled:false -> false and handled:true -> true', () => {
    const repoRoot = path.resolve(__dirname, '../../../..');
    // Basis: iOS & HarmonyOS system-back JS were extracted to TabletWebViewKeyboardThemeExt.swift & OhosWebHostHelpers.ets (T4-ISS-10/12/BF-ARCH-05)
    const specs: Array<{ label: string; relPath: string; source: string }> = [
      { label: 'Android', relPath: 'clients/mobile_shells/android/app/src/main/kotlin/io/botflow/mobile/shell/MainActivity.kt', source: 'android_back' },
      { label: 'iOS', relPath: 'clients/mobile_shells/ios/TabletWebViewKeyboardThemeExt.swift', source: 'ios_edge_swipe' },
      { label: 'HarmonyOS', relPath: 'clients/mobile_shells/harmonyos/entry/src/main/ets/bridges/OhosWebHostHelpers.ets', source: 'ohos_back' },
    ];
    for (const spec of specs) {
      const src = fs.readFileSync(path.join(repoRoot, spec.relPath), 'utf8');
      expect(src, `${spec.label} must not coerce object return with !!`).not.toContain('!!window.__bfHandleSystemBack');
      const m = src.match(/\(function\(\)\{try\{if\(typeof window\.__bfHandleSystemBack==='function'\)[\s\S]*?return e\.defaultPrevented;\}catch\(_\)\{return false;\}\}\)\(\);/);
      expect(m, `${spec.label} back JS expression not found`).toBeTruthy();
      const rawExpr = m![0].replace(/"\s*\+\s*\r?\n\s*"/g, '');
      const evalBack = (retVal: unknown): unknown => {
        const fakeWin = {
          __bfHandleSystemBack: vi.fn(() => retVal),
          dispatchEvent: vi.fn(),
        };
        return new Function('window', `return ${rawExpr}`)(fakeWin);
      };
      expect(evalBack({ source: spec.source, handled: false, layer: null }), `${spec.label} root null layer`).toBe(false);
      expect(evalBack({ source: spec.source, handled: false, layer: '' }), `${spec.label} root empty layer`).toBe(false);
      expect(evalBack({ source: spec.source, handled: true, layer: 'shell_sheet' }), `${spec.label} handled object`).toBe(true);
      expect(evalBack(true), `${spec.label} legacy boolean true`).toBe(true);
      expect(evalBack(false), `${spec.label} legacy boolean false`).toBe(false);
    }
  });
});
