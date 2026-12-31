import fs from 'node:fs';
import path from 'node:path';
import { tick } from 'svelte';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { clusterStore, normalizeClusterNode } from '../bindings/cluster.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import { WorkbenchPane } from '../components/workbench';
import CompactWorkbenchOverlay from '../shells/compact/CompactWorkbenchOverlay.svelte';
import type { CompactBackDetail } from '../shells/compact/compact_back_stack';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function seedBotWorkspace() {
  workspaceStore.projects = [
    normalizeProject({ id: 1, name: 'BotFlow', work_dir: '/tmp/bf864', manager_bot_id: 21 }),
  ];
  const bot = normalizeBot({
    id: 21,
    proj_id: 1,
    name: 'PortraitBot',
    vendor: 'agy',
    is_manager: true,
    exec_device_id: 'dev-mac-1',
  });
  workspaceStore.bots = [bot];
  clusterStore.status.primaryDeviceId = 'dev-mac-1';
  clusterStore.nodes = [
    {
      ...normalizeClusterNode(
        {
          device_id: 'dev-mac-1',
          device_name: 'MacHost',
          os: 'macOS',
          online: true,
          is_local: false,
          is_primary: true,
          rtt_ms: 6,
          allow_desktop_takeover: true,
        },
        'dev-phone-1',
        'dev-mac-1',
      ),
      canRunBot: true,
      deviceFormFactor: 'desktop',
      botCap: 'harness_ready',
      isLocal: false,
      online: true,
    },
  ];
  return bot;
}

function dispatchPhoneBack(): CompactBackDetail {
  const detail: CompactBackDetail = { source: 'android_back', handled: false, layer: '' };
  window.dispatchEvent(new CustomEvent('bf:phone-back', { cancelable: true, detail }));
  return detail;
}

describe('BF-864 (Boss S1228-011651): Portrait WorkbenchPane 1:1 Reuse & CompactBotSpaceOverlay Retirement', () => {
  beforeEach(() => {
    resetTestHarness();
    mockRpcTransport(async () => ({ ok: true, result: { items: [] } }));
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
    mockRpcTransport(null);
  });

  it('adapts WorkbenchPane in portraitMode=true (is-portrait, no inline width, no resize/fullscreen, phone-bot-space-close, avatar click closes)', async () => {
    const bot = seedBotWorkspace();
    vi.spyOn(clusterStore, 'refreshCluster').mockResolvedValue(undefined as never);
    vi.spyOn(clusterStore, 'loadBotManagedDevices').mockResolvedValue(undefined as never);
    const onClose = vi.fn();
    const onOpenRemoteDesk = vi.fn();

    const view = render(WorkbenchPane, {
      props: {
        portraitMode: true,
        activeBot: bot,
        projId: 1,
        onClose,
        onOpenRemoteDesk,
      },
    });
    await tick();

    const aside = screen.getByTestId('workbench-pane');
    expect(aside.classList.contains('is-portrait')).toBe(true);
    expect(aside.style.width).toBe('');
    expect(screen.queryByTestId('workbench-resize-handle')).toBeNull();
    expect(screen.queryByTestId('workbench-fullscreen-btn')).toBeNull();

    const closeBtn = screen.getByTestId('phone-bot-space-close');
    await fireEvent.click(closeBtn);
    expect(onClose).toHaveBeenCalledTimes(1);

    await fireEvent.click(screen.getByTestId('workbench-bot-chat-btn'));
    expect(onClose).toHaveBeenCalledTimes(2);

    // Switching pills works identically to Wide WorkbenchPane
    await fireEvent.click(screen.getByTestId('wb-pill-computer'));
    await tick();
    expect(screen.getByTestId('wb-pill-computer').getAttribute('aria-selected')).toBe('true');

    await fireEvent.click(screen.getByTestId('wb-pill-library'));
    await tick();
    expect(screen.getByTestId('bot-library-tab')).toBeTruthy();

    // Switching to devices tab and clicking remote connect delegates to onOpenRemoteDesk(resolveDefaultRemoteDeviceId(...))
    await fireEvent.click(screen.getByTestId('wb-pill-computer'));
    await tick();
    await fireEvent.click(screen.getByTestId('workbench-tab-devices'));
    await tick();
    await fireEvent.click(screen.getByTestId('device-connect-btn-dev-mac-1'));
    await tick();
    expect(onOpenRemoteDesk).toHaveBeenCalledWith('dev-mac-1');

    view.unmount();
  });

  it('preserves default desktop WorkbenchPane layout when portraitMode is false/omitted', async () => {
    const bot = seedBotWorkspace();
    const view = render(WorkbenchPane, {
      props: { activeBot: bot, projId: 1, onClose: vi.fn() },
    });
    await tick();

    const aside = screen.getByTestId('workbench-pane');
    expect(aside.classList.contains('is-portrait')).toBe(false);
    expect(aside.style.width).toMatch(/^\d+px$/);
    expect(screen.getByTestId('workbench-resize-handle')).toBeTruthy();
    expect(screen.getByTestId('workbench-fullscreen-btn')).toBeTruthy();
    expect(screen.queryByTestId('phone-bot-space-close')).toBeNull();
    view.unmount();
  });

  it('mounts Wide WorkbenchPane inside full-screen CompactWorkbenchOverlay dialog and unwinds cleanly on swipe-back & Escape', async () => {
    seedBotWorkspace();
    const onClose = vi.fn();

    const view = render(CompactWorkbenchOverlay, {
      props: { open: false, botId: 21, projId: 1, onClose },
    });
    expect(screen.queryByTestId('phone-bot-space-overlay')).toBeNull();
    expect(dispatchPhoneBack().handled).toBe(false);

    await view.rerender({ open: true, botId: 21, projId: 1, onClose });
    await tick();

    const overlay = screen.getByTestId('phone-bot-space-overlay');
    expect(overlay.getAttribute('role')).toBe('dialog');
    expect(overlay.getAttribute('aria-modal')).toBe('true');
    expect(screen.getByTestId('workbench-pane').classList.contains('is-portrait')).toBe(true);

    // Swipe-back via compact_back_stack
    const backRes = dispatchPhoneBack();
    expect(backRes.handled).toBe(true);
    expect(backRes.layer).toBe('compact_workbench_overlay');
    expect(onClose).toHaveBeenCalledTimes(1);

    // Escape key closes cleanly
    await fireEvent.keyDown(overlay, { key: 'Escape' });
    expect(onClose).toHaveBeenCalledTimes(2);

    // Closing unregisters back handler
    await view.rerender({ open: false, botId: 21, projId: 1, onClose });
    await tick();
    expect(dispatchPhoneBack().handled).toBe(false);
    view.unmount();
  });

  it('retires dead CompactBotSpaceOverlay.svelte & compact_botspace.css (0 dual-track) and enforces CSS/size/layer contracts', () => {
    const uiSrc = path.resolve(__dirname, '..');
    expect(fs.existsSync(path.join(uiSrc, 'shells/compact/CompactBotSpaceOverlay.svelte'))).toBe(false);
    expect(fs.existsSync(path.join(uiSrc, 'shells/compact/compact_botspace.css'))).toBe(false);

    const overlaySrc = fs.readFileSync(path.join(uiSrc, 'shells/compact/CompactWorkbenchOverlay.svelte'), 'utf8');
    const wbSrc = fs.readFileSync(path.join(uiSrc, 'components/workbench/workbench/WorkbenchPane.svelte'), 'utf8');
    const wbCss = fs.readFileSync(path.join(uiSrc, 'components/workbench/workbench/workbench_pane.css'), 'utf8');

    expect(overlaySrc).toContain("from '../../components/workbench'");
    expect(overlaySrc).toContain('registerCompactBackHandler');
    expect(overlaySrc.split('\n').length).toBeLessThanOrEqual(400);
    expect(wbSrc.split('\n').length).toBeLessThanOrEqual(400);
    expect(wbSrc).toContain('onOpenRemoteDesk');
    expect(wbSrc).toContain('resolveDefaultRemoteDeviceId');

    expect(wbCss).toContain('.bf-workbench.is-portrait');
    expect(wbCss).toContain('width: 100%;');
    expect(wbCss).toContain('height: 100%;');
    expect(wbCss).toContain('border-left: none;');
    expect(wbCss).toContain('box-shadow: none;');
    expect(wbCss).toContain('var(--bf-safe-top, 0px)');
    expect(wbCss).toContain('var(--bf-safe-bottom, 0px)');
  });

  it('BF-914: restores GPU top-down drop-in & bottom-up retract animations, reduced-motion guard, and immediate close/back-stack compatibility', async () => {
    vi.useFakeTimers();
    try {
      seedBotWorkspace();
      const onClose = vi.fn();
      const view = render(CompactWorkbenchOverlay, {
        props: { open: false, botId: 21, projId: 1, onClose },
      });
      expect(view.container.querySelector('.ph-wb-overlay')).toBeNull();

      await view.rerender({ open: true, botId: 21, projId: 1, onClose });
      await tick();
      await Promise.resolve();
      await tick();

      const overlay = screen.getByTestId('phone-bot-space-overlay');
      expect(overlay.classList.contains('ph-wb-overlay')).toBe(true);
      expect(overlay.classList.contains('is-closing')).toBe(false);

      // Closing immediately removes testid & back-stack handler while keeping closing retract animation mounted briefly
      await view.rerender({ open: false, botId: 0, projId: 1, onClose });
      await tick();
      expect(screen.queryByTestId('phone-bot-space-overlay')).toBeNull();
      expect(dispatchPhoneBack().handled).toBe(false);
      const retractingEl = view.container.querySelector('.ph-wb-overlay.is-closing');
      expect(retractingEl).toBeTruthy();
      expect(retractingEl?.getAttribute('aria-hidden')).toBe('true');

      // Fallback timer cleans up retracting DOM cleanly (0 idle animation residue)
      vi.advanceTimersByTime(270);
      await tick();
      expect(view.container.querySelector('.ph-wb-overlay')).toBeNull();
      view.unmount();

      const uiSrc = path.resolve(__dirname, '..');
      const overlaySrc = fs.readFileSync(path.join(uiSrc, 'shells/compact/CompactWorkbenchOverlay.svelte'), 'utf8');
      expect(overlaySrc).toContain('@keyframes ph-wb-drop-in');
      expect(overlaySrc).toContain('@keyframes ph-wb-retract-up');
      expect(overlaySrc).toContain('transform: translateY(-100%)');
      expect(overlaySrc).toContain('cubic-bezier(0.22, 1, 0.36, 1)');
      expect(overlaySrc).toContain('cubic-bezier(0.4, 0, 0.2, 1)');
      expect(overlaySrc).toContain('@media (prefers-reduced-motion: reduce)');
      expect(overlaySrc).not.toMatch(/\bbackdrop-filter\s*:/);
      expect(overlaySrc).not.toContain('infinite');
    } finally {
      vi.useRealTimers();
    }
  });
});
