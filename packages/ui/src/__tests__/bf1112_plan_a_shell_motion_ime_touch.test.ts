// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, render } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import AccountAvatarEditorModal from '../components/modals/AccountAvatarEditorModal.svelte';
import BotModal from '../components/modals/BotModal.svelte';
import CompactDeviceDetailSheet from '../shells/compact/CompactDeviceDetailSheet.svelte';
import CompactShell from '../shells/compact/CompactShell.svelte';
import CompactSubpageSheet from '../shells/compact/CompactSubpageSheet.svelte';
import CompactWorkbenchOverlay from '../shells/compact/CompactWorkbenchOverlay.svelte';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

const UI_SRC = path.resolve(__dirname, '..');
const readUi = (rel: string): string => fs.readFileSync(path.join(UI_SRC, rel), 'utf8');

describe('Plan A Carriage 3 (#44726): Shell/Motion/Modal/IME/Touch P1 class-wide hardening', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    mockHostBridge({ hostPlatform: 'android', isControlOnly: true });
    mockRpcTransport(async () => ({ ok: true, result: {} }));
  });

  afterEach(() => {
    cleanup();
    document.documentElement.classList.remove('bf-occluded-pause');
    mockHostBridge(null);
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('1) Class-wide animation-fill-mode: backwards on open animations (.ph-sheet-card, .ph-drawer, .ph-wb-overlay) preserving .is-closing both & reduced-motion', () => {
    const shellCss = readUi('shells/compact/compact_shell.css');
    expect(shellCss).toMatch(/\.ph-sheet-card\s*\{[^}]*animation:\s*ph-sheet-up 260ms cubic-bezier\(0\.22, 1, 0\.36, 1\) backwards;/s);
    expect(shellCss).not.toMatch(/\.ph-sheet-card\s*\{[^}]*animation:\s*ph-sheet-up[^;}]*(both|forwards)/s);

    const drawerCss = readUi('shells/compact/compact_drawer.css');
    expect(drawerCss).toMatch(/\.ph-drawer\s*\{[^}]*animation:\s*ph-drawer-in 260ms cubic-bezier\(0\.22, 1, 0\.36, 1\) backwards;/s);
    expect(drawerCss).toMatch(/\.ph-drawer\.is-closing\s*\{[^}]*animation:\s*ph-drawer-out 220ms cubic-bezier\(0\.4, 0, 0\.2, 1\) both;/s);

    const wbSrc = readUi('shells/compact/CompactWorkbenchOverlay.svelte');
    expect(wbSrc).toMatch(/\.ph-wb-overlay\s*\{[^}]*animation:\s*ph-wb-drop-in 300ms cubic-bezier\(0\.22, 1, 0\.36, 1\) backwards;/s);
    expect(wbSrc).toMatch(/\.ph-wb-overlay\.is-closing\s*\{[^}]*animation:\s*ph-wb-retract-up 260ms cubic-bezier\(0\.4, 0, 0\.2, 1\) both;/s);
    // QA R1 P1-2: .ph-wb-overlay.is-dragging MUST keep transition:none WITHOUT animation:none (prevents drop-in replay on cancelled <72px drag!)
    const wbDraggingRule = wbSrc.match(/\.ph-wb-overlay\.is-dragging\s*\{[^}]*\}/)?.[0] ?? '';
    expect(wbDraggingRule).toContain('transition: none;');
    expect(wbDraggingRule).not.toContain('animation: none');
  });

  it('2) Unfreezes live avatar preview inside BotModal & AccountAvatarEditorModal while keeping occluded background avatars paused', async () => {
    const avatarCss = readUi('components/common/bot_avatar.css');
    expect(avatarCss).toMatch(/html\.bf-occluded-pause\s+\.bf-avatar,\s*html\.bf-occluded-pause\s+\.bf-avatar \*,\s*html\.bf-occluded-pause\s+\.bf-avatar \*::before,\s*html\.bf-occluded-pause\s+\.bf-avatar \*::after\s*\{\s*animation-play-state:\s*paused\s*!important;\s*\}/s);
    expect(avatarCss).toMatch(
      /html\.bf-occluded-pause:not\(\.bf-window-hidden\)\s+\[data-avatar-live-preview='true'\]\s+\.bf-avatar,\s*html\.bf-occluded-pause:not\(\.bf-window-hidden\)\s+\[data-avatar-live-preview='true'\]\s+\.bf-avatar \*,\s*html\.bf-occluded-pause:not\(\.bf-window-hidden\)\s+\[data-avatar-live-preview='true'\]\s+\.bf-avatar \*::before,\s*html\.bf-occluded-pause:not\(\.bf-window-hidden\)\s+\[data-avatar-live-preview='true'\]\s+\.bf-avatar \*::after\s*\{\s*animation-play-state:\s*running\s*!important;\s*\}/s,
    );

    workspaceStore.projects = [
      { id: 1, projUid: 'p1', name: 'P1', description: '', workspacePath: '/w', archived: false, managerBotId: 10, stages: [], homeModulesOrder: [] },
    ];
    const botModal = render(BotModal, { props: { open: true, mode: 'create', projId: 1, onClose: vi.fn() } });
    await tick();
    expect(document.documentElement.classList.contains('bf-occluded-pause')).toBe(true);
    const botPreviewHost = botModal.container.querySelector("[data-avatar-live-preview='true']");
    expect(botPreviewHost).toBeTruthy();
    expect(botPreviewHost?.querySelector('[data-testid="bot-avatar"]')).toBeTruthy();
    botModal.unmount();

    const acctModal = render(AccountAvatarEditorModal, { props: { open: true, onClose: vi.fn() } });
    await tick();
    expect(document.documentElement.classList.contains('bf-occluded-pause')).toBe(true);
    const acctPreviewHost = acctModal.container.querySelector("[data-avatar-live-preview='true']");
    expect(acctPreviewHost).toBeTruthy();
    acctModal.unmount();
  });

  it('3) files_pane_tree.css reveals .bf-fe-row-act on coarse/no-hover pointers while keeping desktop base opacity: 0 & fine-pointer hover', () => {
    const filesTreeCss = readUi('components/workbench/files/files_pane_tree.css');
    expect(filesTreeCss).toMatch(/\.bf-fe-row-act\s*\{[^}]*opacity:\s*0;/s);
    expect(filesTreeCss).toMatch(/@media\s*\(hover:\s*hover\)\s*and\s*\(pointer:\s*fine\)\s*\{[^}]*\.bf-fe-tr:hover\s+\.bf-fe-row-act\s*\{[^}]*opacity:\s*1;/s);
    expect(filesTreeCss).toMatch(/@media\s*\(hover:\s*none\),\s*\(pointer:\s*coarse\)\s*\{\s*\.bf-fe-row-act\s*\{\s*opacity:\s*1;\s*\}\s*\}/s);
  });

  it('4) CompactShell Escape guard ignores CJK IME composition (isComposing / keyCode 229) & already-prevented Escape, and calls preventDefault when handled', async () => {
    routerStore.activePane = 'home';
    const view = render(CompactShell, { props: { initialTab: 'devices', initialDrawerOpen: true } });
    await tick();

    const phoneBackEvents: CustomEvent[] = [];
    const origDispatch = window.dispatchEvent.bind(window);
    vi.spyOn(window, 'dispatchEvent').mockImplementation((ev: Event) => {
      if (ev.type === 'bf:phone-back') phoneBackEvents.push(ev as CustomEvent);
      return origDispatch(ev);
    });

    try {
      expect(view.queryByTestId('phone-left-drawer')).toBeTruthy();

      // CJK IME isComposing === true -> MUST NOT dispatch bf:phone-back or close drawer
      origDispatch(new KeyboardEvent('keydown', { key: 'Escape', isComposing: true, cancelable: true }));
      await tick();
      expect(phoneBackEvents).toHaveLength(0);
      expect(view.queryByTestId('phone-left-drawer')).toBeTruthy();

      // Legacy CJK IME keyCode === 229 -> MUST NOT dispatch bf:phone-back or close drawer
      const ime229 = new KeyboardEvent('keydown', { key: 'Escape', cancelable: true });
      Object.defineProperty(ime229, 'keyCode', { value: 229 });
      origDispatch(ime229);
      await tick();
      expect(phoneBackEvents).toHaveLength(0);
      expect(view.queryByTestId('phone-left-drawer')).toBeTruthy();

      // Already handled by inner modal/popover (defaultPrevented === true) -> MUST NOT double-close underlying drawer
      const preHandled = new KeyboardEvent('keydown', { key: 'Escape', cancelable: true });
      preHandled.preventDefault();
      origDispatch(preHandled);
      await tick();
      expect(phoneBackEvents).toHaveLength(0);
      expect(view.queryByTestId('phone-left-drawer')).toBeTruthy();

      // Genuine Escape -> dispatches bf:phone-back, closes drawer, and marks KeyboardEvent defaultPrevented!
      const realEsc = new KeyboardEvent('keydown', { key: 'Escape', cancelable: true });
      origDispatch(realEsc);
      await tick();
      expect(phoneBackEvents).toHaveLength(1);
      expect(phoneBackEvents[0]?.detail?.handled).toBe(true);
      expect(realEsc.defaultPrevented).toBe(true);
    } finally {
      view.unmount();
    }
  });

  it('5) QA R1 P1-3: CompactSubpageSheet, CompactDeviceDetailSheet & CompactWorkbenchOverlay ignore CJK IME Escape & call preventDefault+stopPropagation on real Escape (0 double-close)', async () => {
    const dispatchImeAndRealEscape = async (target: Element, onCloseSpy: ReturnType<typeof vi.fn>) => {
      const parentEscSpy = vi.fn();
      window.addEventListener('keydown', parentEscSpy);
      try {
        target.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', isComposing: true, bubbles: true, cancelable: true }));
        const ime229 = new KeyboardEvent('keydown', { key: 'Escape', bubbles: true, cancelable: true });
        Object.defineProperty(ime229, 'keyCode', { value: 229 });
        target.dispatchEvent(ime229);
        const alreadyPrevented = new KeyboardEvent('keydown', { key: 'Escape', bubbles: true, cancelable: true });
        alreadyPrevented.preventDefault();
        target.dispatchEvent(alreadyPrevented);
        await tick();
        expect(onCloseSpy).not.toHaveBeenCalled();

        parentEscSpy.mockClear();
        const realEsc = new KeyboardEvent('keydown', { key: 'Escape', bubbles: true, cancelable: true });
        target.dispatchEvent(realEsc);
        await tick();
        expect(onCloseSpy).toHaveBeenCalledTimes(1);
        expect(realEsc.defaultPrevented).toBe(true);
        expect(parentEscSpy).not.toHaveBeenCalled();
      } finally {
        window.removeEventListener('keydown', parentEscSpy);
      }
    };

    const onCloseSub = vi.fn();
    const subView = render(CompactSubpageSheet, { props: { page: 'prefs', projId: 1, onClose: onCloseSub } });
    await tick();
    await dispatchImeAndRealEscape(subView.getByTestId('phone-subpage-prefs'), onCloseSub);
    subView.unmount();

    const onCloseDev = vi.fn();
    const node = {
      deviceId: 'dev-1', name: 'Mac', osLabel: 'macOS', online: true, isPrimary: true, isLocal: false,
      rttMs: 5, deviceFormFactor: 'desktop' as const, roleTier: ROLE_TIER.WORKSTATION, harnessCaps: {}, remoteControlAllowed: true,
    };
    const devView = render(CompactDeviceDetailSheet, {
      props: { node, botCount: 1, onClose: onCloseDev, onOpenRemoteDesk: vi.fn(), onRequestSetPrimary: vi.fn() },
    });
    await tick();
    await dispatchImeAndRealEscape(devView.getByTestId('phone-device-detail-sheet'), onCloseDev);
    devView.unmount();

    const onCloseWb = vi.fn();
    const wbView = render(CompactWorkbenchOverlay, { props: { open: true, botId: 1, projId: 1, onClose: onCloseWb } });
    await tick();
    await dispatchImeAndRealEscape(wbView.getByTestId('phone-bot-space-overlay'), onCloseWb);
    wbView.unmount();
  });
});
