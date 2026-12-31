// @vitest-environment jsdom
import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import { clientDiagRing } from '../lib/client_diag_ring';
import { rpcClient } from '../rpc/client';
import { pushRouter, TOPICS } from '../rpc/push_router';
import {
  buildLiveVendorCatalogForDevice,
  catalogStore,
  type CatalogSource,
} from '../bindings/catalog.svelte';
import { clusterStore, type ClusterNode } from '../bindings/cluster.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ComposerModelPopover from '../components/chat/ComposerModelPopover.svelte';
import ComposerModelTrigger from '../components/chat/ComposerModelTrigger.svelte';
import BotModelSubTab from '../components/settings/settings/BotModelSubTab.svelte';
import { resolveBotModel } from '../components/settings/settings/bot_exec_helpers';

function makeNode(overrides: Partial<ClusterNode> = {}): ClusterNode {
  return {
    deviceId: 'desktop-win-01-1',
    name: 'desktop-win-01',
    osLabel: 'Windows',
    deviceFormFactor: 'desktop',
    roleTier: ROLE_TIER.WORKSTATION,
    online: true,
    rttMs: 2,
    isLocal: true,
    isPrimary: true,
    remoteControlAllowed: true,
    botCap: 'harness_ready',
    harnessCaps: { agy: { enabled: true } },
    ...overrides,
  };
}

describe('Train-3 W1 FE-S4-B: BF-658-FE per-exec-device catalog & BF-677 picker refresh', () => {
  beforeEach(() => {
    catalogStore.byDeviceId = {};
    catalogStore.liveModelsByVendor = {};
    catalogStore.liveDefaultModelByVendor = {};
    catalogStore.modelsLiveByVendor = {};
    catalogStore.harnessDiag = { agy: { ready: true, installed: true, status: 'ok' } as never };
    clusterStore.nodes = [];
    workspaceStore.bots = [];
    workspaceStore.projects = [{ id: 1, name: 'P1', workspacePath: '/repo/work' } as never];
    clientDiagRing.clear();
  });

  afterEach(() => {
    vi.restoreAllMocks();
  });

  it('BF-658-FE: refreshes per-device buckets with exact BE catalog_source union, handles TOPIC_ACCT device invalidation, and exposes buildLiveVendorCatalogForDevice', async () => {
    const validSources: CatalogSource[] = [
      'local',
      'peer_proxy',
      'primary_fallback',
      'static_fallback',
    ];
    expect(validSources).toHaveLength(4);

    const rpcSpy = vi.spyOn(rpcClient, 'call').mockImplementation(async (method, params) => {
      const rec = (params ?? {}) as Record<string, unknown>;
      if (method === 'catalog.list' && rec.device_id === 'macpc-2') {
        return {
          device_id: 'macpc-2',
          target_device_id: 'macpc-2',
          catalog_source: 'peer_proxy',
          target_offline: false,
          vendors: [{ id: 'agy', default_model: 'gemini-mac-live', models_live: true }],
          models: [{ vendor: 'agy', id: 'gemini-mac-live', display_name: 'Gemini Mac Live' }],
        };
      }
      if (method === 'catalog.list' && rec.device_id === 'offpc-3') {
        return {
          device_id: 'offpc-3',
          target_device_id: 'offpc-3',
          catalog_source: 'primary_fallback',
          target_offline: true,
          vendors: [{ id: 'agy', default_model: 'gemini-cached', models_live: true }],
          models: [{ vendor: 'agy', id: 'gemini-cached', display_name: 'Gemini Cached' }],
        };
      }
      if (method === 'catalog.list') {
        return {
          device_id: 'desktop-win-01-1',
          catalog_source: 'local',
          target_offline: false,
          vendors: [{ id: 'agy', default_model: 'gemini-win-live', models_live: true }],
          models: [{ vendor: 'agy', id: 'gemini-win-live', display_name: 'Gemini Win Live' }],
        };
      }
      return { vendors: [], items: [] };
    });

    await catalogStore.refreshCatalog(false);
    await catalogStore.refreshCatalog(false, 'macpc-2');
    await catalogStore.refreshCatalog(false, 'offpc-3');

    expect(catalogStore.getLiveModels('agy', 'macpc-2').map((m) => m.id)).toEqual(['gemini-mac-live']);
    expect(catalogStore.getDeviceCatalogSource('macpc-2')).toBe('peer_proxy');
    expect(catalogStore.isDeviceCatalogOffline('macpc-2')).toBe(false);

    expect(catalogStore.getDeviceCatalogSource('offpc-3')).toBe('primary_fallback');
    expect(catalogStore.isDeviceCatalogOffline('offpc-3')).toBe(true);

    const macCap = buildLiveVendorCatalogForDevice('macpc-2').find((v) => v.id === 'agy');
    const winCap = buildLiveVendorCatalogForDevice('desktop-win-01-1').find((v) => v.id === 'agy');
    expect(macCap?.models).toEqual(['gemini-mac-live']);
    expect(winCap?.models).toEqual(['gemini-win-live']);

    const resolved = resolveBotModel({
      id: 9,
      projId: 1,
      name: 'MacBot',
      vendor: 'agy',
      model: '',
      reasoningTier: 'medium',
      execDeviceId: 'macpc-2',
    } as never);
    expect(resolved.model).toBe('gemini-mac-live');

    const diag = clientDiagRing.snapshot(true).find((e) => e.mod === 'CLI_PUSH' && e.ev === 'CATALOG_DEVICE_SYNC' && e.fields.exec_dev === 'macpc-2');
    expect(diag?.fields.src).toBe('peer_proxy');
    expect(diag?.fields.state).toBe('online');

    // TOPIC_ACCT catalog_models_updated refreshes ONLY the specified device_id
    catalogStore.init();
    rpcSpy.mockClear();
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_ACCT,
      payload: { event: 'catalog_models_updated', device_id: 'macpc-2', model_count: 1 },
    });
    await waitFor(() => {
      expect(rpcSpy).toHaveBeenCalledWith(
        'catalog.list',
        expect.objectContaining({ device_id: 'macpc-2', exec_device_id: 'macpc-2' }),
      );
    });
  });

  it('BF-658-FE & BF-677: ComposerModelPopover renders offline stale hint + scoped refresh and refreshes cluster when <= 1 node cached', async () => {
    clusterStore.nodes = [makeNode({ deviceId: 'desktop-win-01-1', isLocal: true })];
    workspaceStore.bots = [
      { id: 10, projId: 1, name: 'Bot10', vendor: 'agy', model: 'gemini-cached', execDeviceId: 'offpc-3' } as never,
    ];
    catalogStore.byDeviceId = {
      'offpc-3': {
        deviceId: 'offpc-3',
        modelsByVendor: { agy: [{ id: 'gemini-cached', display_name: 'Gemini Cached' }] },
        defaultModelByVendor: { agy: 'gemini-cached' },
        thoughtLevelsByVendor: {},
        currentThoughtByVendor: {},
        modelsLiveByVendor: { agy: true },
        supportsSteerByVendor: { agy: true },
        catalogSource: 'primary_fallback',
        targetOffline: true,
        fetchedAt: Date.now(),
      },
    };

    const clusterSpy = vi.spyOn(clusterStore, 'refreshCluster').mockResolvedValue();
    const forceSpy = vi.spyOn(catalogStore, 'forceRefreshModels').mockResolvedValue({
      ok: true,
      newCount: 0,
      throttled: false,
      retryAfterMs: 0,
      probing: false,
    });

    const catalog = buildLiveVendorCatalogForDevice('offpc-3');
    const view = render(ComposerModelTrigger, {
      open: true,
      botId: 10,
      execDeviceId: 'offpc-3',
      catalog,
      currentVendor: catalog.find((v) => v.id === 'agy') ?? null,
      selectedVendor: 'agy',
      selectedModel: 'gemini-cached',
      selectedTier: 'medium',
      tiers: ['medium'],
      activeModelLabel: 'Gemini Cached',
      activeTierShort: '',
      supportsServiceTier: false,
      selectedServiceTier: '',
      onToggle: () => {},
      onPickModel: () => {},
      onSelectTier: () => {},
      onSelectServiceTier: () => {},
    });

    await waitFor(() => {
      expect(clusterSpy).toHaveBeenCalledWith(10);
    });
    expect(screen.getByTestId('composer-model-stale-hint')).toBeTruthy();
    expect(screen.queryByTestId('composer-model-refresh-btn')).toBeNull();
    await fireEvent.click(screen.getByTestId('composer-refresh-models-btn'));
    expect(forceSpy).toHaveBeenCalledWith({ deviceId: 'offpc-3' });
    view.unmount();

    // BotModelSubTab also triggers refreshCluster when <= 1 node cached (BF-677)
    clusterSpy.mockClear();
    const subView = render(BotModelSubTab, { projId: 1 });
    await waitFor(() => {
      expect(clusterSpy).toHaveBeenCalled();
    });
    subView.unmount();
    expect(ComposerModelPopover).toBeTruthy();
  });

  it('BF-658-FE P1-1: cold-start TOPIC_ACCT catalog_models_updated with non-empty local device_id mirrors catalog_source=local into top-level unscoped fields without remote peer clobber', async () => {
    catalogStore.lastRefreshedAt = 0;
    catalogStore.hiddenModelKeys = [];
    catalogStore.supportsSteerByVendor = {};
    let probeReady = false;

    vi.spyOn(rpcClient, 'call').mockImplementation(async (method, params) => {
      const rec = (params ?? {}) as Record<string, unknown>;
      if (method === 'catalog.list' && rec.device_id === 'macpc-remote') {
        return {
          device_id: 'macpc-remote',
          target_device_id: 'macpc-remote',
          catalog_source: 'peer_proxy',
          target_offline: false,
          vendors: [{ id: 'agy', default_model: 'gemini-remote-only', models_live: true }],
          models: [{ vendor: 'agy', id: 'gemini-remote-only', display_name: 'Gemini Remote Only' }],
        };
      }
      if (method === 'catalog.list') {
        if (!probeReady) {
          return {
            device_id: 'desktop-win-01-local-1',
            catalog_source: 'local',
            target_offline: false,
            vendors: [{ id: 'agy', models_live: false }],
            models: [],
          };
        }
        return {
          device_id: 'desktop-win-01-local-1',
          target_device_id: 'desktop-win-01-local-1',
          catalog_source: 'local',
          target_offline: false,
          hidden_model_keys: ['agy:legacy-hidden'],
          vendors: [
            {
              id: 'agy',
              default_model: 'gemini-4-local-live',
              models_live: true,
              thought_levels: ['low', 'medium', 'high'],
              current_thought_level: 'high',
              supports_steer: true,
            },
          ],
          models: [
            { vendor: 'agy', id: 'gemini-4-local-live', display_name: 'Gemini 4 Local Live' },
          ],
        };
      }
      return { vendors: [], items: [] };
    });

    // 1) Initial cold start before background ACP probe completes -> empty live models
    await catalogStore.refreshCatalog(false);
    expect(catalogStore.getLiveModels('agy')).toEqual([]);
    expect(catalogStore.liveModelsByVendor.agy ?? []).toEqual([]);

    // 2) Local ACP probe finishes and emits TOPIC_ACCT catalog_models_updated with non-empty local device_id
    probeReady = true;
    const prevRefreshedAt = catalogStore.lastRefreshedAt;
    catalogStore.init();
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_ACCT,
      payload: { event: 'catalog_models_updated', device_id: 'desktop-win-01-local-1', model_count: 1 },
    });

    await waitFor(() => {
      expect(catalogStore.getLiveModels('agy').map((m) => m.id)).toEqual(['gemini-4-local-live']);
    });
    expect(catalogStore.liveModelsByVendor.agy?.map((m) => m.id)).toEqual(['gemini-4-local-live']);
    expect(catalogStore.getLiveDefaultModel('agy')).toBe('gemini-4-local-live');
    expect(catalogStore.liveThoughtLevelsByVendor.agy).toEqual(['low', 'medium', 'high']);
    expect(catalogStore.liveCurrentThoughtByVendor.agy).toBe('high');
    expect(catalogStore.modelsLiveByVendor.agy).toBe(true);
    expect(catalogStore.supportsSteerByVendor.agy).toBe(true);
    expect(catalogStore.hiddenModelKeys).toEqual(['agy:legacy-hidden']);
    expect(catalogStore.lastRefreshedAt).toBeGreaterThanOrEqual(prevRefreshedAt);

    // 3) Remote peer_proxy refresh updates only macpc-remote bucket, never clobbering top-level local fields
    await catalogStore.refreshCatalog(false, 'macpc-remote');
    expect(catalogStore.getLiveModels('agy', 'macpc-remote').map((m) => m.id)).toEqual(['gemini-remote-only']);
    expect(catalogStore.getLiveModels('agy').map((m) => m.id)).toEqual(['gemini-4-local-live']);
    expect(catalogStore.liveModelsByVendor.agy?.map((m) => m.id)).toEqual(['gemini-4-local-live']);
  });
});
