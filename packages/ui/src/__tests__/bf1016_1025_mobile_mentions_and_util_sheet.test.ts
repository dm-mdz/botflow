import fs from 'node:fs';
import path from 'node:path';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { chatStore } from '../bindings/chat.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import AccountLoginModal from '../components/modals/AccountLoginModal.svelte';
import ControlOnlyPairModal from '../components/modals/ControlOnlyPairModal.svelte';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import CompactMasterStage from '../shells/compact/CompactMasterStage.svelte';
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

function seedFixture(): void {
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
  workspaceStore.projects = [{ id: 1, name: 'BotFlow', workspacePath: '/workspace/demo' } as never];
  workspaceStore.bots = [
    {
      id: 101,
      projId: 1,
      name: 'AlphaBot',
      role: 'frontend',
      vendor: 'agy',
      model: 'gemini-3-pro',
      execDeviceId: 'dev-ppc',
      dmConvId: 901,
    } as never,
    {
      id: 102,
      projId: 1,
      name: 'BetaQA',
      role: 'qa',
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
      title: 'AlphaBot',
      kind: 'dm_human',
      isGroup: false,
      memberBotIds: [101],
    } as never,
  ];
  chatStore.messagesByConv = { 901: [] };
  chatStore.slashCommands = [
    { name: 'compact', layer: 'system', description: '压缩当前会话上下文' },
    { name: 'clear', layer: 'system', description: '清空会话上下文' },
  ];
  vi.spyOn(chatStore, 'loadHistory').mockResolvedValue([]);
  vi.spyOn(chatStore, 'loadSlashCommands').mockResolvedValue(chatStore.slashCommands);
  vi.spyOn(clusterStore, 'refreshCluster').mockResolvedValue();
}

describe('Wave-C WC-A: BF-1016 Mobile @/ Popovers + BF-1025(1) UtilSheet + BF-1025(4) Autocapitalize', () => {
  beforeEach(() => {
    resetTestHarness();
    seedFixture();
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('BF-1016: typing @ and / OR clicking + menu items opens shared ComposerMentionMenu & ComposerSlashMenu with mutual exclusion and outside/Escape/back dismiss', async () => {
    const view = render(CompactChatView, {
      convId: 901,
      projId: 1,
      botId: 101,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
    });
    await tick();

    const textarea = screen.getByTestId('phone-composer-input') as HTMLTextAreaElement;

    // 1) Typing '@' opens shared ComposerMentionMenu & picking inserts '@BetaQA '
    await fireEvent.input(textarea, { target: { value: '@Be' } });
    await tick();
    expect(screen.getByTestId('composer-mention-menu')).toBeTruthy();
    expect(screen.getByTestId('mention-item-102')).toBeTruthy();
    await fireEvent.mouseDown(screen.getByTestId('mention-item-102'));
    await tick();
    expect(textarea.value).toBe('@BetaQA ');
    expect(screen.queryByTestId('composer-mention-menu')).toBeNull();

    // 2) Typing '/' opens shared ComposerSlashMenu & picking replaces with '/compact '
    await fireEvent.input(textarea, { target: { value: '/com' } });
    await tick();
    expect(screen.getByRole('listbox', { name: '斜杠命令补全' })).toBeTruthy();
    await fireEvent.click(screen.getByText('/compact'));
    await tick();
    expect(textarea.value).toBe('/compact ');
    expect(screen.queryByRole('listbox', { name: '斜杠命令补全' })).toBeNull();

    // 3) Clicking '+' -> '@ 提及 Bot' closes '+' menu and opens ComposerMentionMenu
    await fireEvent.input(textarea, { target: { value: '' } });
    await tick();
    await fireEvent.click(screen.getByTestId('phone-composer-attach-btn'));
    await tick();
    expect(screen.getByTestId('phone-add-context-menu')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('phone-add-ctx-mention'));
    await tick();
    expect(screen.queryByTestId('phone-add-context-menu')).toBeNull();
    expect(screen.getByTestId('composer-mention-menu')).toBeTruthy();

    // 4) Strict mutual exclusion: opening header convs closes mention menu
    await fireEvent.click(screen.getByTestId('chat-conv-switcher-btn'));
    await tick();
    expect(screen.getByTestId('chat-conv-switcher-menu')).toBeTruthy();
    expect(screen.queryByTestId('composer-mention-menu')).toBeNull();

    // 5) Clicking '+' -> '/ 快捷命令' closes header convs and opens ComposerSlashMenu
    await fireEvent.input(textarea, { target: { value: '' } });
    await tick();
    await fireEvent.click(screen.getByTestId('phone-composer-attach-btn'));
    await tick();
    await fireEvent.click(screen.getByTestId('phone-add-ctx-slash'));
    await tick();
    expect(screen.queryByTestId('chat-conv-switcher-menu')).toBeNull();
    expect(screen.getByRole('listbox', { name: '斜杠命令补全' })).toBeTruthy();

    // 6) Outside pointerdown dismisses slash menu
    await fireEvent.pointerDown(screen.getByTestId('phone-chat-messages'));
    await tick();
    expect(screen.queryByRole('listbox', { name: '斜杠命令补全' })).toBeNull();

    // 7) Escape & system back dismiss mention menu
    await fireEvent.input(textarea, { target: { value: '@' } });
    await tick();
    expect(screen.getByTestId('composer-mention-menu')).toBeTruthy();
    await fireEvent.keyDown(window, { key: 'Escape' });
    await tick();
    expect(screen.queryByTestId('composer-mention-menu')).toBeNull();

    await fireEvent.input(textarea, { target: { value: '@A' } });
    await tick();
    expect(screen.getByTestId('composer-mention-menu')).toBeTruthy();
    expect(dispatchSystemBack()).toMatchObject({ handled: true, layer: 'composer_or_header_popover' });
    await tick();
    expect(screen.queryByTestId('composer-mention-menu')).toBeNull();

    // 8) Opening composer model popover closes mention menu cleanly
    await fireEvent.input(textarea, { target: { value: '@' } });
    await tick();
    expect(screen.getByTestId('composer-mention-menu')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('phone-composer-model-pill'));
    await tick();
    expect(screen.getByTestId('phone-composer-model-popover')).toBeTruthy();
    expect(screen.queryByTestId('composer-mention-menu')).toBeNull();

    view.unmount();

    // 9) CSS viewport-safe placement contract
    const chatCss = fs.readFileSync(path.join(UI_SRC, 'shells/compact/compact_chat.css'), 'utf8');
    expect(chatCss).toMatch(/\.ph-composer-wrap \.ph-autocomplete-host \.bf-mention-menu,\s*\.ph-composer-wrap \.ph-autocomplete-host \.slash-menu\s*\{[^}]*max-height:\s*min\(260px,\s*calc\(100dvh - var\(--bf-safe-top, 0px\) - 210px\)\);[^}]*overflow-y:\s*auto;/s);
  });

  it('BF-1025(1): ph-util-sheet uses flex-column max-height layout with scrollable checklist body and sticky safe-bottom action bar', async () => {
    tasksStore.utilizationByProj = {
      1: {
        effective_busy: 1,
        effective_total: 2,
        effective_pct: 50,
        total_busy: 1,
        total_bots: 2,
        total_pct: 50,
        excluded_roles: [],
        excluded_bot_ids: [],
        version: 1,
      } as never,
    };

    const view = render(CompactMasterStage, {
      activeProjId: 1,
      onSelectProject: vi.fn(),
      onOpenChat: vi.fn(),
      onOpenBotSpace: vi.fn(),
    });
    await tick();

    await fireEvent.click(screen.getByTestId('phone-proj-utilization-1'));
    await tick();
    expect(screen.getByTestId('phone-util-whitelist-sheet')).toBeTruthy();
    expect(screen.getByTestId('phone-util-whitelist-body')).toBeTruthy();
    expect(screen.getByTestId('phone-util-cancel')).toBeTruthy();
    expect(screen.getByTestId('phone-util-save')).toBeTruthy();
    view.unmount();

    const masterSrc = fs.readFileSync(path.join(UI_SRC, 'shells/compact/CompactMasterStage.svelte'), 'utf8');
    const shellCss = fs.readFileSync(path.join(UI_SRC, 'shells/compact/compact_shell.css'), 'utf8');
    expect(shellCss).toMatch(/\.ph-sheet-card\.ph-util-sheet\s*\{[^}]*display:\s*flex;\s*flex-direction:\s*column;[^}]*max-height:\s*min\(82vh,\s*82dvh\);[^}]*overflow:\s*hidden;/s);
    expect(masterSrc).toMatch(/\.ph-util-body\s*\{[^}]*flex:\s*1 1 auto;\s*min-height:\s*0;\s*overflow-y:\s*auto;/s);
    expect(masterSrc).toMatch(/\.ph-util-foot\s*\{[^}]*position:\s*sticky;\s*bottom:\s*0;[^}]*flex-shrink:\s*0;[^}]*padding:\s*10px 0 calc\(12px \+ var\(--bf-safe-bottom, 0px\)\);/s);
  });

  it('BF-1025(4): ControlOnlyPairModal and AccountLoginModal login/account inputs set autocapitalize="none" autocorrect="off" spellcheck=false', async () => {
    const pairView = render(ControlOnlyPairModal, {
      open: true,
      onPaired: vi.fn(),
    });
    await tick();

    for (const id of ['control-only-host-input', 'control-only-account-input', 'control-only-passphrase-input']) {
      const el = screen.getByTestId(id);
      expect(el.getAttribute('autocapitalize')).toBe('none');
      expect(el.getAttribute('autocorrect')).toBe('off');
      expect(el.getAttribute('spellcheck')).toBe('false');
    }
    pairView.unmount();

    const acctView = render(AccountLoginModal, {
      open: true,
      onClose: vi.fn(),
    });
    await tick();

    const nameInput = screen.getByTestId('account-modal-name-input');
    expect(nameInput.getAttribute('autocapitalize')).toBe('none');
    expect(nameInput.getAttribute('autocorrect')).toBe('off');
    expect(nameInput.getAttribute('spellcheck')).toBe('false');
    const passInput = screen.getByTestId('account-modal-passphrase-input');
    expect(passInput.getAttribute('autocapitalize')).toBe('none');
    expect(passInput.getAttribute('autocorrect')).toBe('off');
    expect(passInput.getAttribute('spellcheck')).toBe('false');
    acctView.unmount();
  });
});
