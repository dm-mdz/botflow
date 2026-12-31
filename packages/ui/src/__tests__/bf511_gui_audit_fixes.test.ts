import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { checkLatestRelease } from '../lib/app_updater';
import { formatThinkingTierPill } from '../lib/model_tiers';
import { routerStore } from '../bindings/router.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { workspaceStore, type ProjectItem } from '../bindings/workspace.svelte';
import ComposerModelPopover from '../components/chat/ComposerModelPopover.svelte';
import { formatReasoningTierLabel, type ComposerVendorCapability } from '../components/chat/composer_selection';
import HomeProjectCard from '../shells/wide/home/HomeProjectCard.svelte';
import SettingsModal from '../components/settings/settings/SettingsModal.svelte';
import { mockRpcTransport } from './test_harness';

describe('BF-511: GUI Audit Bugfixes (Check Update IPC, Home Stage Fallback, Thinking Effort Label)', () => {
  afterEach(() => {
    vi.restoreAllMocks();
    delete window.bfHost;
    mockRpcTransport(null);
    routerStore.settingsOpen = false;
    routerStore.settingsTab = 'prefs';
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    tasksStore.tasks = [];
  });

  it('P1: SettingsModal & checkLatestRelease use main-process hostBridge.checkAppUpdate in Electron shell without calling renderer fetch', async () => {
    const checkAppUpdate = vi
      .fn()
      .mockResolvedValueOnce({
        ok: true,
        provider: 'github',
        tagName: 'v3.3.0',
        htmlUrl: 'https://github.com/dm-mdz/botflow/releases/tag/v3.3.0',
        notes: 'Desktop IPC check works',
      })
      .mockResolvedValueOnce({
        ok: false,
        provider: 'github',
        status: 404,
        error: 'HTTP 404',
      })
      .mockResolvedValueOnce({
        ok: false,
        provider: 'github',
        error: 'ECONNRESET',
      });
    const openPathSafe = vi.fn(async () => ({ ok: true }));
    window.bfHost = { checkAppUpdate, openPathSafe };

    const fetchSpy = vi.spyOn(globalThis, 'fetch').mockImplementation(async (input) => {
      const url = typeof input === 'string' ? input : input instanceof URL ? input.toString() : input.url;
      if (url.includes('api.github.com')) {
        throw new Error('CSP violation: renderer must not fetch api.github.com when hostBridge.checkAppUpdate exists');
      }
      return new Response(JSON.stringify({ ok: true, result: { enabled: false } }), { status: 200 });
    });

    const direct = await checkLatestRelease('3.0.0');
    expect(direct).toMatchObject({
      status: 'update-available',
      latestVersion: '3.3.0',
      releaseUrl: 'https://github.com/dm-mdz/botflow/releases/tag/v3.3.0',
    });

    // Reset mock sequence for SettingsModal UI flow
    checkAppUpdate.mockReset();
    checkAppUpdate
      .mockResolvedValueOnce({
        ok: true,
        provider: 'github',
        tagName: 'v3.0.0',
        htmlUrl: 'https://github.com/dm-mdz/botflow/releases/tag/v3.0.0',
      })
      .mockResolvedValueOnce({
        ok: false,
        provider: 'github',
        status: 404,
        error: 'HTTP 404',
      })
      .mockResolvedValueOnce({
        ok: false,
        provider: 'github',
        error: 'offline',
      });

    const modal = render(SettingsModal, { open: true });

    await fireEvent.click(screen.getByTestId('settings-check-update-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('settings-update-status').textContent).toContain('已是最新版本');
    });

    await fireEvent.click(screen.getByTestId('settings-check-update-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('settings-update-status').textContent).toContain('暂无已发布版本');
    });

    await fireEvent.click(screen.getByTestId('settings-check-update-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('settings-update-status').textContent).toContain('网络不可达');
    });

    expect(checkAppUpdate).toHaveBeenCalledTimes(3);
    const githubCalls = fetchSpy.mock.calls.filter((c) => String(c[0]).includes('api.github.com'));
    expect(githubCalls).toHaveLength(0);
    modal.unmount();
  });

  it('P2: HomeProjectCard (Detailed Home) falls back to chat_proj.stage when structured stages are empty', () => {
    const projWithStage: ProjectItem = {
      id: 42,
      projUid: 'proj-stage-fallback',
      name: 'Release Audit',
      description: '',
      workspacePath: '/tmp/audit',
      managerBotId: null,
      archived: false,
      stage: '验收中',
      stages: [],
      homeModulesOrder: [],
    };
    const projNoStage: ProjectItem = {
      ...projWithStage,
      id: 43,
      projUid: 'proj-no-stage',
      name: 'Untracked Project',
      stage: '   ',
    };
    const projStructured: ProjectItem = {
      ...projWithStage,
      id: 44,
      projUid: 'proj-structured',
      name: 'Structured Project',
      stage: '验收中',
      stages: [{ id: 's1', title: '核心开发', name: '核心开发', status: 'doing', done: 1, total: 3 }],
    };
    workspaceStore.projects = [projWithStage, projNoStage, projStructured];

    const v1 = render(HomeProjectCard, {
      proj: projWithStage,
      onOpenProject: vi.fn(),
      onOpenBotConv: vi.fn(),
    });
    expect(v1.container.querySelector('.bf-stage-summary')?.textContent).toContain('阶段：验收中');
    expect(v1.container.querySelector('.bf-stage-summary')?.textContent).not.toContain('未跟踪');
    v1.unmount();

    const v2 = render(HomeProjectCard, {
      proj: projNoStage,
      onOpenProject: vi.fn(),
      onOpenBotConv: vi.fn(),
    });
    expect(v2.container.querySelector('.bf-stage-summary')?.textContent).toContain('阶段：未跟踪');
    v2.unmount();

    const v3 = render(HomeProjectCard, {
      proj: projStructured,
      onOpenProject: vi.fn(),
      onOpenBotConv: vi.fn(),
    });
    expect(v3.container.querySelector('.bf-stage-summary')?.textContent).toContain('核心开发 (1/3)');
    v3.unmount();
  });

  it('P2: ComposerModelPopover & thinking tier helpers render unified "极高" for both max (Claude) and xhigh (Gemini 4 Neon / Codex)', () => {
    expect(formatThinkingTierPill('max', true)).toBe('极高');
    expect(formatThinkingTierPill('xhigh', true)).toBe('极高');
    expect(formatThinkingTierPill('max', false)).toBe('极高思考');
    expect(formatThinkingTierPill('xhigh', false)).toBe('极高思考');
    expect(formatReasoningTierLabel('max', (k) => k)).toBe('极高');
    expect(formatReasoningTierLabel('xhigh', (k) => k)).toBe('极高');

    const catalog: ComposerVendorCapability[] = [
      {
        id: 'claude',
        label: 'Claude',
        shortLabel: 'Claude',
        reserved: false,
        exeAvailable: true,
        modelsLive: true,
        models: ['claude-sonnet-4-6'],
        modelLabels: { 'claude-sonnet-4-6': 'Claude Sonnet 4.6' },
        defaultModel: 'claude-sonnet-4-6',
        reasoningTiers: ['low', 'medium', 'high', 'max'],
        defaultTier: 'medium',
        permModes: [],
        defaultPermMode: 'default',
        supportsFast: false,
        supportsSteer: false,
        capAudio: false,
      },
      {
        id: 'agy',
        label: 'Antigravity',
        shortLabel: 'AGY',
        reserved: false,
        exeAvailable: true,
        modelsLive: true,
        models: ['gemini-4-neon'],
        modelLabels: { 'gemini-4-neon': 'Gemini 4 Neon' },
        defaultModel: 'gemini-4-neon',
        reasoningTiers: ['low', 'medium', 'high', 'xhigh'],
        defaultTier: 'high',
        permModes: [],
        defaultPermMode: 'default',
        supportsFast: false,
        supportsSteer: false,
        capAudio: false,
      },
    ];

    const vClaude = render(ComposerModelPopover, {
      open: true,
      catalog,
      currentVendor: catalog[0]!,
      selectedVendor: 'claude',
      selectedModel: 'claude-sonnet-4-6',
      selectedTier: 'high',
      tiers: ['low', 'medium', 'high', 'max'],
      onPickModel: vi.fn(),
    });
    const claudeMaxLabel = screen.getByTestId('composer-tier-btn-max').textContent?.trim();
    vClaude.unmount();

    const vNeon = render(ComposerModelPopover, {
      open: true,
      catalog,
      currentVendor: catalog[1]!,
      selectedVendor: 'agy',
      selectedModel: 'gemini-4-neon',
      selectedTier: 'high',
      tiers: ['low', 'medium', 'high', 'xhigh'],
      onPickModel: vi.fn(),
    });
    const neonXhighLabel = screen.getByTestId('composer-tier-btn-xhigh').textContent?.trim();
    vNeon.unmount();

    expect(claudeMaxLabel).toBe('极高');
    expect(neonXhighLabel).toBe('极高');
    expect(claudeMaxLabel).toBe(neonXhighLabel);
  });
});
