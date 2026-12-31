import fs from 'node:fs';
import path from 'node:path';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { catalogStore } from '../bindings/catalog.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { buildLiveVendorCatalog, ComposerModelPopover, ComposerPermPopover } from '../components/chat';
import CompactChatComposer from '../shells/compact/CompactChatComposer.svelte';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import { type CompactBackDetail } from '../shells/compact/compact_back_stack';
import { resetTestHarness } from './test_harness';

const UI_SRC = path.resolve(process.cwd(), 'src');

function dispatchSystemBack(source = 'android_back'): CompactBackDetail {
  const detail: CompactBackDetail = { source, handled: false, layer: '' };
  const ev = new CustomEvent('bf:phone-back', { cancelable: true, detail });
  window.dispatchEvent(ev);
  if (ev.defaultPrevented) detail.handled = true;
  return detail;
}

function seedChatFixture(): void {
  clusterStore.nodes = [
    {
      deviceId: 'dev-ppc',
      name: 'POWERPC',
      roleTier: 1,
      deviceFormFactor: 'desktop',
      online: true,
      isLocal: false,
      canRunBot: true,
      vendorReady: true,
      capabilities: [],
      platform: 'win32',
    } as never,
  ];
  workspaceStore.projects = [{ id: 1, name: 'BotFlow', workspacePath: '/tmp/bf' } as never];
  workspaceStore.bots = [
    {
      id: 101,
      projId: 1,
      name: 'Frontend Bot',
      vendor: 'agy',
      model: 'gemini-3-pro',
      reasoningTier: 'high',
      permMode: 'default',
      execDeviceId: 'dev-ppc',
      dmConvId: 901,
    } as never,
    {
      id: 102,
      projId: 1,
      name: 'QA Bot',
      vendor: 'codex',
      model: 'gpt-5',
      execDeviceId: 'dev-ppc',
      dmConvId: 902,
    } as never,
  ];
  chatStore.conversations = [
    {
      id: 901,
      projId: 1,
      title: 'Frontend Bot',
      kind: 'dm_human',
      isGroup: false,
      memberBotIds: [101],
    } as never,
    {
      id: 903,
      projId: 1,
      title: 'Wave-B Group',
      kind: 'group',
      isGroup: true,
      memberBotIds: [101, 102],
    } as never,
  ];
  chatStore.messagesByConv = { 901: [], 903: [] };
  catalogStore.byDeviceId = {
    'dev-ppc': {
      deviceId: 'dev-ppc',
      modelsByVendor: { agy: [{ id: 'gemini-3-pro', display_name: 'Gemini 3 Pro' }] },
      defaultModelByVendor: { agy: 'gemini-3-pro' },
      thoughtLevelsByVendor: {},
      currentThoughtByVendor: {},
      modelsLiveByVendor: { agy: true },
      supportsSteerByVendor: { agy: true },
      catalogSource: 'primary_fallback',
      targetOffline: true,
      fetchedAt: Date.now(),
    },
  };
  vi.spyOn(chatStore, 'loadHistory').mockResolvedValue([]);
  vi.spyOn(clusterStore, 'refreshCluster').mockResolvedValue();
}

describe('Wave-B WB-A: BF-995 / BF-1007 / BF-1000 / BF-1001 / BF-1004 / BF-1009', () => {
  beforeEach(() => {
    resetTestHarness();
    seedChatFixture();
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('BF-995: ComposerPermPopover respects hideTrigger (portrait deletes orphan green shield; desktop retains trigger)', async () => {
    const desktopView = render(ComposerPermPopover, {
      open: true,
      vendorLabel: 'Gemini',
      modes: [{ id: 'default', name: 'Default', description: 'Standard approval', skip_perms: false }],
      selectedMode: 'default',
      onToggle: vi.fn(),
      onSelect: vi.fn(),
    });
    expect(screen.getByTestId('composer-perm-trigger')).toBeTruthy();
    expect(screen.getByTestId('composer-perm-popover')).toBeTruthy();
    desktopView.unmount();

    const portraitView = render(CompactChatComposer, {
      convId: 901,
      projId: 1,
      bot: workspaceStore.bots[0],
      draftText: '',
      isStreaming: false,
      sending: false,
      sendError: null,
      modelChipLabel: 'Gemini 3 Pro',
      permLabel: '标准审批',
      onDraftChange: vi.fn(),
      onSend: vi.fn(),
      onStop: vi.fn(),
    });
    await tick();

    await fireEvent.click(screen.getByTestId('phone-composer-perm-pill'));
    await tick();
    expect(screen.getByTestId('phone-composer-perm-popover')).toBeTruthy();
    expect(screen.getByTestId('composer-perm-popover')).toBeTruthy();
    expect(screen.queryByTestId('composer-perm-trigger')).toBeNull();
    portraitView.unmount();
  });

  it('BF-1007: ALL CompactChatComposer popovers (model/perm/context/add) dismiss on outside click, global Escape, system back & BotSpace open', async () => {
    const onOpenBotSpace = vi.fn();
    const view = render(CompactChatView, {
      convId: 901,
      projId: 1,
      botId: 101,
      onBack: vi.fn(),
      onOpenBotSpace,
      onOpenPreviewUrl: vi.fn(),
    });
    await tick();

    const isPanelOpen = (panelId: string): boolean => {
      const el = screen.queryByTestId(panelId);
      if (!el) return false;
      return panelId === 'composer-telemetry-popover' ? el.classList.contains('is-open') : true;
    };

    const popovers = [
      { trigger: 'phone-composer-model-pill', panel: 'phone-composer-model-popover' },
      { trigger: 'phone-composer-perm-pill', panel: 'phone-composer-perm-popover' },
      { trigger: 'composer-telemetry-pill', panel: 'composer-telemetry-popover' },
      { trigger: 'phone-composer-attach-btn', panel: 'phone-add-context-menu' },
    ] as const;

    // 1) Outside pointerdown/click dismisses every composer popover
    for (const p of popovers) {
      await fireEvent.click(screen.getByTestId(p.trigger));
      await tick();
      expect(isPanelOpen(p.panel)).toBe(true);
      await fireEvent.pointerDown(screen.getByTestId('phone-chat-messages'));
      await tick();
      expect(isPanelOpen(p.panel)).toBe(false);
    }

    // 2) Global window Escape dismisses even when textarea is NOT focused
    for (const p of popovers) {
      await fireEvent.click(screen.getByTestId(p.trigger));
      await tick();
      expect(isPanelOpen(p.panel)).toBe(true);
      await fireEvent.keyDown(window, { key: 'Escape' });
      await tick();
      expect(isPanelOpen(p.panel)).toBe(false);
    }

    // 3) System back closes composer popover
    await fireEvent.click(screen.getByTestId('phone-composer-model-pill'));
    await tick();
    expect(screen.getByTestId('phone-composer-model-popover')).toBeTruthy();
    expect(dispatchSystemBack()).toMatchObject({ handled: true, layer: 'composer_or_header_popover' });
    await tick();
    expect(screen.queryByTestId('phone-composer-model-popover')).toBeNull();

    // 4) Opening Bot Space auto-closes any open composer popover
    await fireEvent.click(screen.getByTestId('phone-composer-perm-pill'));
    await tick();
    expect(screen.getByTestId('phone-composer-perm-popover')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('phone-chat-botspace-trigger'));
    await tick();
    expect(onOpenBotSpace).toHaveBeenCalledWith(101, 1);
    expect(screen.queryByTestId('phone-composer-perm-popover')).toBeNull();

    view.unmount();
  });

  it('BF-1000: Header (convs/exec/group) and Composer (model/perm/context/add) popovers are strictly mutually exclusive + portrait max-height bounded', async () => {
    const view = render(CompactChatView, {
      convId: 901,
      projId: 1,
      botId: 101,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
    });
    await tick();

    // Open composer model -> open header convs -> model MUST close
    await fireEvent.click(screen.getByTestId('phone-composer-model-pill'));
    await tick();
    expect(screen.getByTestId('phone-composer-model-popover')).toBeTruthy();

    await fireEvent.click(screen.getByTestId('chat-conv-switcher-btn'));
    await tick();
    expect(screen.getByTestId('chat-conv-switcher-menu')).toBeTruthy();
    expect(screen.queryByTestId('phone-composer-model-popover')).toBeNull();

    // Open composer perm -> header convs MUST close
    await fireEvent.click(screen.getByTestId('phone-composer-perm-pill'));
    await tick();
    expect(screen.getByTestId('phone-composer-perm-popover')).toBeTruthy();
    expect(screen.queryByTestId('chat-conv-switcher-menu')).toBeNull();

    // BF-1086: Duplicate header exec-device pill removed (unified inside bottom model popover)
    expect(screen.queryByTestId('phone-chat-host-pill')).toBeNull();

    // Open header convs -> composer perm MUST close
    await fireEvent.click(screen.getByTestId('chat-conv-switcher-btn'));
    await tick();
    expect(screen.getByTestId('chat-conv-switcher-menu')).toBeTruthy();
    expect(screen.queryByTestId('phone-composer-perm-popover')).toBeNull();

    // Open composer add menu -> header convs MUST close
    await fireEvent.click(screen.getByTestId('phone-composer-attach-btn'));
    await tick();
    expect(screen.getByTestId('phone-add-context-menu')).toBeTruthy();
    expect(screen.queryByTestId('chat-conv-switcher-menu')).toBeNull();
    view.unmount();

    // Group members header popover <-> composer mutual exclusion
    const groupView = render(CompactChatView, {
      convId: 903,
      projId: 1,
      botId: 101,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
    });
    await tick();

    await fireEvent.click(screen.getByTestId('composer-telemetry-pill'));
    await tick();
    expect(screen.getByTestId('composer-telemetry-popover').classList.contains('is-open')).toBe(true);

    await fireEvent.click(screen.getByTestId('phone-chat-group-members-btn'));
    await tick();
    expect(screen.getByTestId('phone-chat-group-members-sheet')).toBeTruthy();
    expect(screen.getByTestId('composer-telemetry-popover').classList.contains('is-open')).toBe(false);

    await fireEvent.click(screen.getByTestId('phone-composer-model-pill'));
    await tick();
    expect(screen.getByTestId('phone-composer-model-popover')).toBeTruthy();
    expect(screen.queryByTestId('phone-chat-group-members-sheet')).toBeNull();
    groupView.unmount();

    // CSS bounds contract: portrait model & perm popovers capped so they never slice header on 360x800
    const chatCss = fs.readFileSync(path.join(UI_SRC, 'shells/compact/compact_chat.css'), 'utf8');
    expect(chatCss).toMatch(/\.ph-composer-wrap \.ph-composer-pop-host \.bf-cp-pop\.bf-cmp-pop,\s*\.ph-composer-wrap \.ph-composer-pop-host \.bf-perm-pop\s*\{[^}]*max-height:\s*min\(360px,\s*calc\(100dvh - var\(--bf-safe-top, 0px\) - 210px\)\);[^}]*overflow-y:\s*auto;/s);
    expect(chatCss).toMatch(/\.ph-composer-wrap \.ph-composer-pop-host \.bf-cmp-groups\s*\{[^}]*max-height:\s*min\(200px,\s*calc\(100dvh - var\(--bf-safe-top, 0px\) - 370px\)\);[^}]*overflow-y:\s*auto;/s);
  });

  it('BF-1098 & BF-1001: .ph-chat-header has no stray border-bottom & .ph-chat-stream keeps 12px top padding + scroll-padding-top', () => {
    const chatCss = fs.readFileSync(path.join(UI_SRC, 'shells/compact/compact_chat.css'), 'utf8');
    const headerBlock = chatCss.match(/\.ph-chat-header\s*\{[^}]*\}/)?.[0] ?? '';
    expect(headerBlock).toBeTruthy();
    expect(headerBlock).not.toMatch(/border-bottom\s*:/);
    expect(chatCss).toMatch(/\.ph-chat-stream\s*\{[^}]*padding:\s*12px 14px 56px;[^}]*scroll-padding-top:\s*12px;[^}]*scroll-padding-bottom:\s*56px;/s);
  });

  it('BF-1004: ComposerModelPopover offline header renders ONLY ONE refresh button (composer-refresh-models-btn)', async () => {
    const forceSpy = vi.spyOn(catalogStore, 'forceRefreshModels').mockResolvedValue({
      ok: true,
      newCount: 0,
      throttled: false,
      retryAfterMs: 0,
      probing: false,
    });
    const catalog = buildLiveVendorCatalog('dev-ppc');
    const view = render(ComposerModelPopover, {
      open: true,
      botId: 101,
      execDeviceId: 'dev-ppc',
      catalog,
      currentVendor: catalog.find((v) => v.id === 'agy') ?? null,
      selectedVendor: 'agy',
      selectedModel: 'gemini-3-pro',
      selectedTier: 'high',
      onPickModel: vi.fn(),
    });
    await tick();

    expect(screen.getByTestId('composer-model-stale-hint')).toBeTruthy();
    expect(screen.queryByTestId('composer-model-refresh-btn')).toBeNull();
    const refreshButtons = screen.getAllByTestId('composer-refresh-models-btn');
    expect(refreshButtons).toHaveLength(1);
    await fireEvent.click(refreshButtons[0]!);
    expect(forceSpy).toHaveBeenCalledWith({ deviceId: 'dev-ppc' });
    view.unmount();
  });

  it('BF-1009: ChatConvSwitcher .bf-drop-list bottom padding, flex-shrink:0 row protection & CJK-safe line-height', () => {
    const swCss = fs.readFileSync(path.join(UI_SRC, 'components/chat/chat_conv_switcher.css'), 'utf8');
    expect(swCss).toMatch(/\.bf-drop-list\s*\{[^}]*padding:\s*2px 0 8px;[^}]*overflow-y:\s*auto;/s);
    expect(swCss).toMatch(/\.bf-drop-row\s*\{[^}]*flex-shrink:\s*0;/s);
    expect(swCss).toMatch(/\.bf-drop-title\s*\{[^}]*line-height:\s*1\.38;/s);
    expect(swCss).toMatch(/\.bf-drop-prev\s*\{[^}]*line-height:\s*1\.38;/s);
    expect(swCss).toMatch(/\.bf-drop-menu\.is-compact\s*\{[^}]*max-height:\s*min\(62dvh,\s*460px\);[^}]*overflow-y:\s*auto;/s);
  });
});
