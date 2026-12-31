import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { t } from '../lib/i18n/index.svelte';
import { formatThinkingTierPill } from '../lib/model_tiers';
import { catalogStore } from '../bindings/catalog.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ChatHeaderBar from '../components/chat/ChatHeaderBar.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import ComposerModelPopover from '../components/chat/ComposerModelPopover.svelte';
import {
  formatReasoningTierLabel,
  type ComposerVendorCapability,
} from '../components/chat/composer_selection';
import ProfileMenu from '../shells/wide/sidebar/ProfileMenu.svelte';

const OPENCODE_VENDOR: ComposerVendorCapability = {
  id: 'opencode',
  label: 'OpenCode',
  shortLabel: 'OpenCode',
  reserved: false,
  exeAvailable: true,
  modelsLive: true,
  models: ['openai/gpt-5.4'],
  modelLabels: { 'openai/gpt-5.4': 'GPT-5.4' },
  defaultModel: 'openai/gpt-5.4',
  reasoningTiers: ['default', 'low', 'medium', 'high', 'xhigh'],
  defaultTier: 'default',
  permModes: [{ id: 'default', name: 'Default', description: '', skip_perms: false }],
  defaultPermMode: 'default',
  supportsFast: false,
  capAudio: false,
};

describe('BF-609 L3 Fix-B: ProfileMenu quit, default reasoning tier label/rollback & Windows Ctrl+F tooltip', () => {
  afterEach(() => {
    vi.restoreAllMocks();
    prefsStore.setLang('zh-CN');
    delete window.bfHost;
    catalogStore.hiddenModelKeys = [];
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    draftsStore.clear(901);
  });

  it('Bug #3: ProfileMenu red quit button invokes hostBridge.windowChromeAction("quit") instead of "close"', async () => {
    const windowChromeAction = vi.fn(async () => undefined);
    const onClose = vi.fn();
    window.bfHost = { windowChromeStyle: 'win', windowChromeAction };

    render(ProfileMenu, {
      open: true,
      companionEnabled: false,
      onClose,
      onToggleCompanion: vi.fn(),
      onOpenSettings: vi.fn(),
    });

    await fireEvent.click(screen.getByTestId('profile-quit-btn'));
    expect(onClose).toHaveBeenCalledTimes(1);
    expect(windowChromeAction).toHaveBeenCalledWith('quit');
    expect(windowChromeAction).not.toHaveBeenCalledWith('close');
  });

  it('Bug #2a: "default" reasoning tier renders localized label in zh and en across helpers and ComposerModelPopover', () => {
    prefsStore.setLang('zh-CN');
    expect(formatThinkingTierPill('default', true)).toBe('默认');
    expect(formatThinkingTierPill('default', false)).toBe('默认思考');
    expect(formatReasoningTierLabel('default', t)).toBe('默认');

    const zhView = render(ComposerModelPopover, {
      open: true,
      catalog: [OPENCODE_VENDOR],
      currentVendor: OPENCODE_VENDOR,
      selectedVendor: 'opencode',
      selectedModel: 'openai/gpt-5.4',
      selectedTier: 'default',
      tiers: OPENCODE_VENDOR.reasoningTiers,
      onPickModel: vi.fn(),
      onSelectTier: vi.fn(),
    });
    expect(zhView.getByTestId('composer-tier-btn-default').textContent?.trim()).toBe('默认');
    zhView.unmount();

    prefsStore.setLang('en-US');
    expect(formatThinkingTierPill('default', true)).toBe('Default');
    expect(formatThinkingTierPill('default', false)).toBe('Default Thinking');
    expect(formatReasoningTierLabel('default', t)).toBe('Default');

    const enView = render(ComposerModelPopover, {
      open: true,
      catalog: [OPENCODE_VENDOR],
      currentVendor: OPENCODE_VENDOR,
      selectedVendor: 'opencode',
      selectedModel: 'openai/gpt-5.4',
      selectedTier: 'default',
      tiers: OPENCODE_VENDOR.reasoningTiers,
      onPickModel: vi.fn(),
      onSelectTier: vi.fn(),
    });
    expect(enView.getByTestId('composer-tier-btn-default').textContent?.trim()).toBe('Default');
    enView.unmount();
  });

  it('Bug #2b: ComposerBar rolls back displayed reasoning tier when onVendorChange returns false or rejects on RPC failure', async () => {
    const onVendorChange = vi
      .fn()
      .mockResolvedValueOnce(false)
      .mockRejectedValueOnce(new Error('invalid reasoning_tier'));

    render(ComposerBar, {
      convId: 901,
      initialVendor: 'opencode',
      initialModel: 'openai/gpt-5.4',
      initialTier: 'medium',
      vendors: [OPENCODE_VENDOR],
      onVendorChange,
    });

    // Initial tier tag shows 中 (medium)
    expect(screen.getByTestId('composer-model-tier-tag').textContent).toContain('中');

    // Open model popover and click 'default' -> onVendorChange resolves false -> must roll back to 'medium'
    await fireEvent.click(screen.getByTestId('composer-model-trigger'));
    await fireEvent.click(screen.getByTestId('composer-tier-btn-default'));

    await waitFor(() => {
      expect(onVendorChange).toHaveBeenCalledTimes(1);
      expect(screen.getByTestId('composer-model-tier-tag').textContent).toContain('中');
      expect(screen.getByTestId('composer-tier-btn-medium').getAttribute('aria-checked')).toBe('true');
      expect(screen.getByTestId('composer-tier-btn-default').getAttribute('aria-checked')).toBe('false');
    });

    // Click 'xhigh' -> onVendorChange rejects -> must roll back to 'medium' and show error alert
    await fireEvent.click(screen.getByTestId('composer-tier-btn-xhigh'));
    await waitFor(() => {
      expect(onVendorChange).toHaveBeenCalledTimes(2);
      expect(screen.getByTestId('composer-model-tier-tag').textContent).toContain('中');
      expect(screen.getByTestId('composer-tier-btn-medium').getAttribute('aria-checked')).toBe('true');
      expect(screen.getByRole('alert').textContent).toContain('invalid reasoning_tier');
    });
  });

  it('P2 Polish: chat-search-btn tooltip uses Ctrl+F on Windows and ⌘F on macOS', () => {
    const baseProps = {
      projId: 1,
      convId: 10,
      project: null,
      conv: null,
      primaryBot: null,
      recentConvs: [],
      perspective: 'dialog' as const,
      workbenchOpen: false,
      handoffSummary: true,
      botPaused: false,
      onChangePerspective: vi.fn(),
      onSelectConv: vi.fn(),
      onCreateDirect: vi.fn(),
      onCreateGroup: vi.fn(),
      onToggleWorkbench: vi.fn(),
      onToggleSearch: vi.fn(),
      onOpenWorkbenchTab: vi.fn(),
      onToggleHandoff: vi.fn(),
      onLoadFullHistory: vi.fn(),
      onTogglePauseBot: vi.fn(),
      onCopyTranscript: vi.fn(),
      onClearDraft: vi.fn(),
    };

    window.bfHost = { windowChromeStyle: 'win' };
    const winView = render(ChatHeaderBar, baseProps);
    expect(winView.getByTestId('chat-search-btn').getAttribute('title')).toBe('搜索会话消息 (Ctrl+F)');
    winView.unmount();

    prefsStore.setLang('en-US');
    const winEnView = render(ChatHeaderBar, baseProps);
    expect(winEnView.getByTestId('chat-search-btn').getAttribute('title')).toBe(
      'Search Chat Messages (Ctrl+F)',
    );
    winEnView.unmount();

    prefsStore.setLang('zh-CN');
    window.bfHost = { windowChromeStyle: 'mac' };
    const macView = render(ChatHeaderBar, baseProps);
    expect(macView.getByTestId('chat-search-btn').getAttribute('title')).toBe('搜索会话消息 (⌘F)');
    macView.unmount();
  });
});
