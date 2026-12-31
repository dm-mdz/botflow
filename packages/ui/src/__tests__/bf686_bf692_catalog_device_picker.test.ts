import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import { type RpcTransportRequest } from '../rpc/client';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { catalogStore } from '../bindings/catalog.svelte';
import { clusterStore, normalizeClusterNode, type ClusterNode } from '../bindings/cluster.svelte';
import { clearComputeNodesSnapshot, readComputeNodesSnapshotRaw } from '../bindings/prefs.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ComposerModelPopover from '../components/chat/ComposerModelPopover.svelte';
import BotModelSubTab from '../components/settings/settings/BotModelSubTab.svelte';
import BotDevicesTab from '../components/workbench/workbench/BotDevicesTab.svelte';
import type { ComposerVendorCapability } from '../components/chat/composer_selection';
import { mockRpcTransport } from './test_harness';

function decodeParams(req: RpcTransportRequest): Record<string, unknown> {
  const txt = req.bodyJson ?? new TextDecoder().decode(req.bodyBytes);
  return ((JSON.parse(txt) as { params?: Record<string, unknown> }).params ?? {});
}

function okResp(result: unknown) {
  return { ok: true, result };
}

const SAMPLE_CATALOG: ComposerVendorCapability[] = [
  {
    id: 'codex',
    label: 'Codex',
    shortLabel: 'Codex',
    reserved: false,
    exeAvailable: true,
    modelsLive: true,
    models: ['gpt-5.3-codex'],
    modelLabels: { 'gpt-5.3-codex': 'GPT-5.3 Codex' },
    defaultModel: 'gpt-5.3-codex',
    reasoningTiers: ['medium', 'high'],
    defaultTier: 'medium',
    permModes: [{ id: 'default', name: 'Default', description: 'Default permission mode', skip_perms: false }],
    defaultPermMode: 'default',
    supportsFast: true,
    supportsSteer: true,
    capAudio: false,
  },
];

describe('Train-4B BF-686 (always-visible model refresh) & BF-692 (permanent working device picker + snapshot)', () => {
  beforeEach(() => {
    cleanup();
    vi.useRealTimers();
    catalogStore.reset();
    catalogStore.liveModelsByVendor = {
      codex: [{ id: 'gpt-5.3-codex', display_name: 'GPT-5.3 Codex' }],
    };
    catalogStore.byDeviceId = {};
    catalogStore.hiddenModelKeys = [];
    clusterStore.nodes = [];
    clusterStore.clearComputeNodesSnapshot();
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'proj_1',
        name: 'Demo',
        description: '',
        workspacePath: '/tmp/demo',
        archived: false,
        managerBotId: 101,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [
      {
        id: 101,
        projId: 1,
        groupId: null,
        name: 'DevBot',
        role: 'worker',
        vendor: 'codex',
        model: 'gpt-5.3-codex',
        reasoningTier: 'medium',
        permMode: 'default',
        isManager: false,
        sortOrder: 0,
        hidden: false,
        pinned: false,
        handoffSummary: '',
        execDeviceId: 'dev-mac',
        bindEpoch: 1,
        extraDirs: [],
      },
    ];
  });

  afterEach(() => {
    cleanup();
    vi.useRealTimers();
    catalogStore.reset();
    clusterStore.clearComputeNodesSnapshot();
    mockRpcTransport(null);
  });

  it('BF-686: forceRefreshModels calls 7937 force=true, handles throttled hint, and cancels 15s timer on push', async () => {
    catalogStore.init();
    const calls: Array<{ method: string; params: Record<string, unknown> }> = [];
    let mode: 'sync' | 'throttled' | 'probing' = 'sync';
    let pushModels = [
      { vendor: 'codex', id: 'gpt-5.3-codex', display_name: 'GPT-5.3 Codex' },
      { vendor: 'codex', id: 'gpt-5.4-codex', display_name: 'GPT-5.4 Codex' },
    ];

    mockRpcTransport(async (req) => {
      const params = decodeParams(req);
      calls.push({ method: req.method, params });
      if (req.method === 'catalog.list') {
        if (mode === 'throttled') {
          return okResp({
            throttled: true,
            retry_after_ms: 11200,
            vendors: [{ id: 'codex', models_live: true, throttled: true, retry_after_ms: 11200 }],
            models: [{ vendor: 'codex', id: 'gpt-5.3-codex', display_name: 'GPT-5.3 Codex' }],
          });
        }
        if (mode === 'probing' && params.force === true) {
          return okResp({
            refresh_triggered: true,
            probing: true,
            vendors: [{ id: 'codex', models_live: true, probing: true }],
            models: [{ vendor: 'codex', id: 'gpt-5.3-codex', display_name: 'GPT-5.3 Codex' }],
          });
        }
        return okResp({
          vendors: [{ id: 'codex', models_live: true }],
          models: pushModels,
        });
      }
      return okResp({ vendors: [], harnesses: [] });
    });

    // 1. Sync refresh discovers 1 new model
    const r1 = await catalogStore.forceRefreshModels({ deviceId: 'dev-mac', vendor: 'codex' });
    expect(r1.ok).toBe(true);
    expect(r1.newCount).toBe(1);
    expect(r1.throttled).toBe(false);
    expect(catalogStore.refreshNotice).toContain('发现 1 个新模型');
    expect(calls[0]?.params.force).toBe(true);
    expect(calls[0]?.params.device_id).toBe('dev-mac');
    expect(calls[0]?.params.vendor).toBe('codex');

    // 2. Throttled cooldown notice (non-error)
    mode = 'throttled';
    const r2 = await catalogStore.forceRefreshModels({ deviceId: 'dev-mac' });
    expect(r2.throttled).toBe(true);
    expect(r2.retryAfterMs).toBe(11200);
    expect(catalogStore.refreshNotice).toContain('12');
    expect(catalogStore.refreshError).toBeNull();

    // 3. Probing keeps spinner active until catalog_models_updated push arrives
    mode = 'probing';
    catalogStore.byDeviceId = {};
    catalogStore.liveModelsByVendor = {
      codex: [{ id: 'gpt-5.3-codex', display_name: 'GPT-5.3 Codex' }],
    };
    pushModels = [
      { vendor: 'codex', id: 'gpt-5.3-codex', display_name: 'GPT-5.3 Codex' },
      { vendor: 'codex', id: 'gpt-5.5-codex', display_name: 'GPT-5.5 Codex' },
    ];
    const r3 = await catalogStore.forceRefreshModels({ deviceId: 'dev-mac' });
    expect(r3.probing).toBe(true);
    expect(catalogStore.refreshingKey).toBeTruthy();

    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_ACCT,
      payload: { event: 'catalog_models_updated', device_id: 'dev-mac', vendor: 'codex' },
    });
    await waitFor(() => expect(catalogStore.refreshingKey).toBeNull());
    expect(catalogStore.refreshNotice).toContain('发现 1 个新模型');
  });

  it('BF-686: ComposerModelPopover & BotModelSubTab render always-visible refresh buttons', async () => {
    const forceCalls: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'catalog.list') {
        forceCalls.push(decodeParams(req));
        return okResp({
          vendors: [{ id: 'codex', models_live: true }],
          models: [{ vendor: 'codex', id: 'gpt-5.3-codex', display_name: 'GPT-5.3 Codex' }],
        });
      }
      return okResp({ nodes: [], vendors: [], harnesses: [] });
    });

    const pop = render(ComposerModelPopover, {
      open: true,
      botId: 101,
      execDeviceId: 'dev-mac',
      catalog: SAMPLE_CATALOG,
      currentVendor: SAMPLE_CATALOG[0]!,
      selectedVendor: 'codex',
      selectedModel: 'gpt-5.3-codex',
      selectedTier: 'medium',
      onPickModel: () => {},
    });
    const refreshBtn = screen.getByTestId('composer-refresh-models-btn');
    expect(refreshBtn).toBeTruthy();
    await fireEvent.click(refreshBtn);
    await waitFor(() => expect(forceCalls.some((p) => p.force === true)).toBe(true));
    await waitFor(() => expect(catalogStore.refreshingKey).toBeNull());
    pop.unmount();

    const sub = render(BotModelSubTab, { projId: 1 });
    const settingsRefreshBtn = screen.getByTestId('settings-refresh-models-btn');
    expect(settingsRefreshBtn).toBeTruthy();
    await fireEvent.click(settingsRefreshBtn);
    await waitFor(() => expect(forceCalls.filter((p) => p.force === true).length).toBeGreaterThanOrEqual(2));
    sub.unmount();
  });

  it('BF-692: parses can_run_bot & vendor_ready, persists snapshot via prefs.svelte.ts, and keeps offline compute devices visible', async () => {
    const macNode = normalizeClusterNode(
      {
        device_id: 'dev-mac',
        name: 'Mac Mini',
        role_tier: ROLE_TIER.WORKSTATION,
        device_form_factor: 'desktop',
        online: true,
        can_run_bot: true,
        vendor_ready: true,
      },
      'dev-mac',
      'dev-mac',
    );
    const winOffline = normalizeClusterNode(
      {
        device_id: 'dev-win',
        name: 'desktop-win-01',
        role_tier: ROLE_TIER.WORKSTATION,
        device_form_factor: 'desktop',
        online: false,
        can_run_bot: true,
        vendor_ready: false,
      },
      'dev-mac',
      'dev-mac',
    );
    const linuxNoVendor = normalizeClusterNode(
      {
        device_id: 'dev-linux',
        name: 'LinuxBox',
        role_tier: ROLE_TIER.WORKSTATION,
        device_form_factor: 'desktop',
        online: true,
        can_run_bot: true,
        vendor_ready: false,
      },
      'dev-mac',
      'dev-mac',
    );
    const ipadCtrl = normalizeClusterNode(
      {
        device_id: 'dev-ipad',
        name: 'iPad Air',
        role_tier: ROLE_TIER.PORTABLE_CTRL,
        device_form_factor: 'tablet',
        online: true,
        can_run_bot: false,
      },
      'dev-mac',
      'dev-mac',
    );

    expect(macNode.canRunBot).toBe(true);
    expect(winOffline.canRunBot).toBe(true);
    expect(linuxNoVendor.vendorReady).toBe(false);
    expect(ipadCtrl.canRunBot).toBe(false);

    mockRpcTransport(async (req) => {
      if (req.method === 'dev.cluster.status') {
        return okResp({ role: 'PRIMARY', primary_device_id: 'dev-mac', local_device_id: 'dev-mac' });
      }
      if (req.method === 'dev.node.list') {
        return okResp({
          nodes: [
            { device_id: 'dev-mac', name: 'Mac Mini', role_tier: 20, device_form_factor: 'desktop', online: true, can_run_bot: true, vendor_ready: true },
            { device_id: 'dev-win', name: 'desktop-win-01', role_tier: 20, device_form_factor: 'desktop', online: false, can_run_bot: true, vendor_ready: false },
            { device_id: 'dev-linux', name: 'LinuxBox', role_tier: 20, device_form_factor: 'desktop', online: true, can_run_bot: true, vendor_ready: false },
            { device_id: 'dev-ipad', name: 'iPad Air', role_tier: 5, device_form_factor: 'tablet', online: true, can_run_bot: false },
          ],
        });
      }
      return okResp({ devices: [], items: [] });
    });

    await clusterStore.refreshCluster(101);
    const compute = clusterStore.getComputeNodes();
    expect(compute.map((n) => n.deviceId)).toEqual(['dev-mac', 'dev-win', 'dev-linux']);
    expect(readComputeNodesSnapshotRaw()).toContain('dev-win');

    // Simulate cold boot hydration from bf.prefs.computeNodesSnapshot -> online: false until live 6401
    clusterStore.nodes = [];
    const hydrated = clusterStore.hydrateComputeNodesSnapshot();
    expect(hydrated.map((n) => n.deviceId)).toEqual(['dev-mac', 'dev-win', 'dev-linux']);
    expect(hydrated.every((n) => n.online === false && n.canRunBot === true)).toBe(true);

    // Restore live nodes and verify ComposerModelPopover renders permanent working device bar
    clusterStore.nodes = [macNode, winOffline, linuxNoVendor, ipadCtrl] as ClusterNode[];
    const pop = render(ComposerModelPopover, {
      open: true,
      botId: 101,
      execDeviceId: 'dev-mac',
      catalog: SAMPLE_CATALOG,
      currentVendor: SAMPLE_CATALOG[0]!,
      selectedVendor: 'codex',
      selectedModel: 'gpt-5.3-codex',
      selectedTier: 'medium',
      onPickModel: () => {},
    });
    expect(screen.getByTestId('composer-exec-device-section')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('composer-exec-device-toggle'));
    const offlineItem = screen.getByTestId('composer-exec-device-item-dev-win') as HTMLButtonElement;
    expect(offlineItem.disabled).toBe(true);
    expect(offlineItem.textContent).toContain('离线');
    const unreadyItem = screen.getByTestId('composer-exec-device-item-dev-linux');
    expect(unreadyItem.textContent).toContain('未配置该引擎');
    expect(screen.queryByTestId('composer-exec-device-item-dev-ipad')).toBeNull();
    pop.unmount();

    // Verify BotDevicesTab lists compute nodes cleanly
    const tab = render(BotDevicesTab, { botId: 101 });
    expect(screen.getByTestId('bot-devices-tab')).toBeTruthy();
    tab.unmount();

    clearComputeNodesSnapshot();
    expect(readComputeNodesSnapshotRaw()).toBeNull();
  });
});
