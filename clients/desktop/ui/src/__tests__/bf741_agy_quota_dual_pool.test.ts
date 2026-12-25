import { render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it } from 'vitest';
import { ROLE_TIER } from '../gen/wire.gen';
import { resolveVendorConnectionState } from '../lib/vendor-connection';
import { acctUsageStore } from '../stores/acct_usage.svelte';
import { catalogStore, normalizeHarnessDiagItem } from '../stores/catalog.svelte';
import { clusterStore } from '../stores/cluster.svelte';
import { prefsStore } from '../stores/prefs.svelte';
import { routerStore } from '../stores/router.svelte';
import { workspaceStore } from '../stores/workspace.svelte';
import ComposerModelPopover from '../view/chat/ComposerModelPopover.svelte';
import QuotaPopover from '../view/sidebar/QuotaPopover.svelte';
import {
  clearQuotaSwrCache,
  getQuotaPoolRank,
  groupQuotaBuckets,
  syncVendorQuotas,
} from '../view/sidebar/quota-fetch-helper';
import { formatResetTime } from '../view/sidebar/quota-parser';
import { mockRpcTransport, resetTestHarness } from './test_harness';

async function readUiFile(relPath: string): Promise<string> {
  const fsModName = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
    readFileSync: (filePath: string, encoding: 'utf-8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf-8');
}

function setupAgyEnv(selectedBot: { vendor: 'agy' | 'codex' | 'claude'; model: string }) {
  clearQuotaSwrCache();
  acctUsageStore.providers = [
    { id: 42, vendor: 'agy', label: 'Antigravity CLI', active: true, hasSecret: false, authKind: 'cli' },
  ];
  acctUsageStore.quotaByProvider = {};
  catalogStore.harnessDiag = {
    agy: normalizeHarnessDiagItem({
      vendor: 'agy',
      cli: 'agy',
      path: '/usr/local/bin/agy',
      status: 'ok',
      logged_in: true,
      installed: true,
      version: '1.6.0',
    }),
  };
  workspaceStore.bots = [
    {
      id: 741,
      projId: 1,
      groupId: null,
      name: '跨通道对话 Bot',
      role: '研发',
      vendor: selectedBot.vendor,
      model: selectedBot.model,
      reasoningTier: 'high',
      permMode: 'default',
      isManager: false,
      sortOrder: 0,
      hidden: false,
      pinned: false,
      handoffSummary: '',
      execDeviceId: 'local',
      bindEpoch: 1,
      extraDirs: [],
    },
  ];
  routerStore.selectedBotId = 741;
}

describe('BF-741: Desktop Antigravity dual-pool quota primary/subordinate hierarchy, inline relative reset & badge parity', () => {
  beforeEach(() => {
    resetTestHarness();
    prefsStore.setLang('zh-CN');
  });

  afterEach(() => {
    prefsStore.setLang('zh-CN');
    clearQuotaSwrCache();
  });

  it('locks Gemini rank-0 primary & Claude/GPT rank-1 subordinate even when upstream sends Claude/GPT first or a GPT/Claude bot is selected', async () => {
    // Active bot is a Codex GPT bot (previously hijacked AGY primary pool!)
    setupAgyEnv({ vendor: 'codex', model: 'GPT-6.3-Astra' });

    const nowMs = Date.now();
    const gem7dReset = nowMs + (3 * 24 + 4) * 3600_000 + 60_000;
    const gem5hReset = nowMs + (2 * 60 + 15) * 60_000;

    mockRpcTransport(async (req) => {
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        return {
          ok: true,
          result: {
            vendor: 'agy',
            valid: true,
            stale: false,
            data_source: 'exact',
            plan: 'Antigravity',
            // Reversed arrival order: Claude/GPT first (100%/100% w/o resets), Gemini second (88%/52% w/ resets)
            buckets: [
              { group: 'Claude and GPT models', window: '7d', remaining_ratio: 1.0 },
              { group: 'Claude and GPT models', window: '5h', remaining_ratio: 1.0 },
              { group: 'Gemini Models', window: '7d', remaining_ratio: 0.88, reset_ms: gem7dReset },
              { group: 'Gemini Models', window: '5h', remaining_ratio: 0.52, reset_ms: gem5hReset },
            ],
          },
        };
      }
      if (req.method === 'acct.usage.query') return { ok: true, result: { turns: [] } };
      return { ok: true, result: {} };
    });

    const qp = render(QuotaPopover, { open: true, onClose: () => {} });
    await waitFor(() => {
      expect(screen.getByTestId('quota-pool-current').textContent).toContain('Gemini');
    });

    const currentPool = screen.getByTestId('quota-pool-current');
    const secondaryPool = screen.getByTestId('quota-pool-secondary');

    // DOM order: Gemini primary renders BEFORE Claude/GPT secondary
    expect(currentPool.compareDocumentPosition(secondaryPool) & Node.DOCUMENT_POSITION_FOLLOWING).toBeTruthy();

    // Primary pool: Gemini 88% (3天4h) & 52% (2:15), 4-segment 6px bars
    expect(currentPool.classList.contains('bf-qb-pool')).toBe(true);
    expect(currentPool.querySelector('.bf-qb-pool-name')?.textContent?.trim()).toBe('Gemini');
    expect(currentPool.querySelector('.bf-qb-pool-name')?.getAttribute('title')).toBe('Gemini Models');
    expect(currentPool.textContent).toContain('88%');
    expect(currentPool.textContent).toContain('3天4h');
    expect(currentPool.textContent).toContain('52%');
    expect(currentPool.textContent).toContain('2:15');
    const primaryBars = currentPool.querySelectorAll('[data-testid="segmented-bar"]');
    expect(primaryBars).toHaveLength(2);
    const primaryCells = primaryBars[0]?.querySelectorAll('.bf-seg-cell');
    expect(primaryCells).toHaveLength(4);
    expect(primaryCells?.[0]?.getAttribute('style')).toContain('height: 6px');

    // BF-758 equal-format dual pool: Claude/GPT below Gemini uses identical .bf-qb-pool 4-segment 6px format with inline % · 满额
    expect(secondaryPool.classList.contains('bf-qb-pool')).toBe(true);
    expect(secondaryPool.querySelector('.bf-qb-pool-name')?.textContent?.trim()).toBe('Claude/GPT');
    expect(secondaryPool.querySelector('.bf-qb-pool-name')?.getAttribute('title')).toBe('Claude and GPT models');
    expect(secondaryPool.textContent).toContain('100% · 满额');
    expect(secondaryPool.querySelectorAll('.bf-qb-item')).toHaveLength(2);
    expect(secondaryPool.querySelectorAll('.bf-qb-meta')).toHaveLength(2);
    const subBars = secondaryPool.querySelectorAll('[data-testid="segmented-bar"]');
    expect(subBars).toHaveLength(2);
    const subCells = subBars[0]?.querySelectorAll('.bf-seg-cell');
    expect(subCells).toHaveLength(4);
    expect(subCells?.[0]?.getAttribute('style')).toContain('height: 6px');

    // Plan pill dedup: 'Antigravity' plan is NOT duplicated next to 'Antigravity' vendor name
    const channelSec = screen.getByTestId('quota-channel-agy');
    expect(channelSec.querySelector('.bf-qp-name')?.textContent?.trim()).toBe('Antigravity');
    expect(channelSec.querySelector('.bf-qp-plan')).toBeNull();

    // CSS guard: zero 54px clip, dead .bf-qb-sub* removed, clean dashed separator between equal pools
    const css = await readUiFile('src/view/sidebar/quota-popover.css');
    expect(css).not.toContain('width: 54px');
    expect(css).not.toContain('.bf-qb-sub');
    expect(css).toContain('.bf-qb-pool + .bf-qb-pool');

    qp.unmount();
  });

  it('renders Claude/GPT inline relative reset times, handles missing reset with pct < 100%, preserves distinct plan pills, and ignores Claude bot hijack', async () => {
    setupAgyEnv({ vendor: 'claude', model: 'claude-sonnet-4-6' });

    const nowMs = Date.now();
    const claude7dReset = nowMs + (5 * 24 + 2) * 3600_000 + 60_000;
    const staleReset = nowMs - 10 * 60_000;

    mockRpcTransport(async (req) => {
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        return {
          ok: true,
          result: {
            vendor: 'agy',
            valid: true,
            stale: false,
            data_source: 'exact',
            plan: 'Pro',
            buckets: [
              // Missing reset with pct < 100% -> renders '按周期刷新' inline (not tooltip-only)
              { group: 'Gemini Models', window: '7d', remaining_ratio: 0.72 },
              // Stale reset with pct < 100% -> '即将重置' (never a past weekday!)
              { group: 'Gemini Models', window: '5h', remaining_ratio: 0.4, reset_ms: staleReset },
              { group: 'Claude and GPT models', window: '7d', remaining_ratio: 0.35, reset_ms: claude7dReset },
              { group: 'Claude and GPT models', window: '5h', remaining_ratio: 0.08 },
            ],
          },
        };
      }
      if (req.method === 'acct.usage.query') return { ok: true, result: { turns: [] } };
      return { ok: true, result: {} };
    });

    const qp = render(QuotaPopover, { open: true, onClose: () => {} });
    await waitFor(() => {
      expect(screen.getByTestId('quota-pool-current').textContent).toContain('72%');
    });

    const currentPool = screen.getByTestId('quota-pool-current');
    const secondaryPool = screen.getByTestId('quota-pool-secondary');

    // Gemini stays primary despite active Claude bot; partial no-reset bucket shows '按周期刷新' inline
    expect(currentPool.textContent).toContain('Gemini');
    expect(currentPool.textContent).toContain('72% · 按周期刷新');
    expect(currentPool.textContent).toContain('40% · 即将重置');
    expect(currentPool.textContent).not.toMatch(/周[日一二三四五六]/);

    // Claude/GPT secondary shows inline relative 7d reset ('5天2h') and inline partial no-reset ('按周期刷新') without hover
    expect(secondaryPool.textContent).toContain('Claude/GPT');
    expect(secondaryPool.textContent).toContain('35% · 5天2h');
    expect(secondaryPool.textContent).toContain('8% · 按周期刷新');

    // Distinct plan pill ('Pro') is preserved once sync completes
    await waitFor(() => {
      expect(screen.getByTestId('quota-channel-agy').querySelector('.bf-qp-plan')?.textContent?.trim()).toBe('Pro');
    });

    qp.unmount();
  });

  it('unit-tests getQuotaPoolRank, groupQuotaBuckets lock, and formatResetTime zh-CN/en-US relative & stale rules', () => {
    expect(getQuotaPoolRank('Gemini Models')).toBe(0);
    expect(getQuotaPoolRank('Claude and GPT models')).toBe(1);
    expect(getQuotaPoolRank('Other Pool')).toBe(2);

    const groups = groupQuotaBuckets(
      [
        { key: 'c1', groupLabel: 'Claude and GPT models', windowLabel: '7d', pct: 10, barLow: true, barDanger: false, resetText: '', compactResetText: '' },
        { key: 'g1', groupLabel: 'Gemini Models', windowLabel: '7d', pct: 88, barLow: false, barDanger: false, resetText: '', compactResetText: '' },
      ],
      'gpt-6.3-astra',
      'agy',
    );
    expect(groups.map((g) => [g.groupLabel, g.isCurrent])).toEqual([
      ['Gemini Models', true],
      ['Claude and GPT models', false],
    ]);

    const nowMs = Date.now();
    const d3h4 = nowMs + (3 * 24 + 4) * 3600_000 + 60_000;
    const h4m50 = nowMs + (4 * 60 + 50) * 60_000;
    const staleMs = nowMs - 120_000;

    // zh-CN
    prefsStore.setLang('zh-CN');
    expect(formatResetTime(staleMs, { windowLabel: '7d', pct: 52, compact: true })).toBe('即将重置');
    expect(formatResetTime(staleMs, { windowLabel: '5h', pct: 52, compact: false })).toBe('即将重置');
    expect(formatResetTime(staleMs, { windowLabel: '7d', pct: 100, compact: true })).toBe('满额');
    expect(formatResetTime(null, { windowLabel: '7d', pct: 88, compact: true })).toBe('按周期刷新');
    expect(formatResetTime(h4m50, { windowLabel: '5h', pct: 52, compact: true })).toBe('4:50');
    expect(formatResetTime(d3h4, { windowLabel: '7d', pct: 88, compact: true })).toBe('3天4h');
    expect(formatResetTime(d3h4, { windowLabel: '7d', pct: 88, compact: false })).toBe('3天4小时后重置');

    // en-US
    prefsStore.setLang('en-US');
    expect(formatResetTime(staleMs, { windowLabel: '7d', pct: 52, compact: true })).toBe('Resetting soon');
    expect(formatResetTime(d3h4, { windowLabel: '7d', pct: 88, compact: true })).toBe('3d 4h');
    expect(formatResetTime(d3h4, { windowLabel: '7d', pct: 88, compact: false })).toBe('Resets in 3d 4h');
  });

  it('aligns vendor-connection model-picker summary badge for agy to Gemini primary pool min, falling back only when no Gemini buckets exist', () => {
    const diag = {
      agy: normalizeHarnessDiagItem({
        vendor: 'agy',
        cli: 'agy',
        path: '/usr/local/bin/agy',
        status: 'ok',
        logged_in: true,
        installed: true,
        version: '1.6.0',
      }),
    };
    const providers = [
      { id: 42, vendor: 'agy' as const, label: 'Antigravity', active: true, hasSecret: false, authKind: 'cli' },
    ];

    // Claude/GPT 5h = 0% must NOT drag Antigravity summary badge down when Gemini is 88%/52%
    const withGemini = resolveVendorConnectionState('agy', {
      harnessDiag: diag,
      providers,
      quotaByProvider: {
        42: {
          providerId: 42,
          vendor: 'agy',
          updatedAtMs: Date.now(),
          buckets: [
            { bucket: 'Claude and GPT models · 7d', used: 50, limit: 100 },
            { bucket: 'Claude and GPT models · 5h', used: 100, limit: 100 },
            { bucket: 'Gemini Models · 7d', used: 12, limit: 100 },
            { bucket: 'Gemini Models · 5h', used: 48, limit: 100 },
          ],
        },
      },
    });
    expect(withGemini.quotaPercent).toBe(52);
    expect(withGemini.shortBadge).toBe('52%');

    // quotaByVendor path with buckets also uses Gemini primary min
    const viaBrief = resolveVendorConnectionState('agy', {
      harnessDiag: diag,
      providers,
      quotaByVendor: new Map([
        [
          'agy',
          {
            remainingRatio: 0,
            dataSource: 'exact',
            buckets: [
              { group: 'Gemini Models', remainingRatio: 0.88 },
              { group: 'Gemini Models', remainingRatio: 0.52 },
              { group: 'Claude and GPT models', remainingRatio: 0 },
            ],
          },
        ],
      ]),
    });
    expect(viaBrief.quotaPercent).toBe(52);

    // Fallback to overall min when no Gemini buckets exist
    const fallbackOnly = resolveVendorConnectionState('agy', {
      harnessDiag: diag,
      providers,
      quotaByProvider: {
        42: {
          providerId: 42,
          vendor: 'agy',
          updatedAtMs: Date.now(),
          buckets: [
            { bucket: 'Claude and GPT models · 7d', used: 60, limit: 100 },
            { bucket: 'Claude and GPT models · 5h', used: 85, limit: 100 },
          ],
        },
      },
    });
    expect(fallbackOnly.quotaPercent).toBe(15);
    expect(fallbackOnly.shortBadge).toBe('15%');
  });

  it('QA R1224-224013 P1.1: CLI-only AGY (0 saved providers) renders Gemini-primary model-picker badge via host-scoped quota snapshot & isolates remote hosts', async () => {
    clearQuotaSwrCache();
    acctUsageStore.providers = [];
    acctUsageStore.quotaByProvider = {};
    acctUsageStore.quotaByDevice = {};
    catalogStore.harnessDiag = {
      agy: normalizeHarnessDiagItem({
        vendor: 'agy',
        cli: 'agy',
        path: '/usr/local/bin/agy',
        status: 'ok',
        logged_in: true,
        installed: true,
        version: '1.6.0',
      }),
    };
    clusterStore.status = {
      ...clusterStore.status,
      localDeviceId: 'mac-local',
    };
    clusterStore.nodes = [
      {
        deviceId: 'mac-local',
        name: 'Mac Mini',
        platform: 'mac',
        osLabel: 'macOS',
        rttMs: 0,
        remoteControlAllowed: true,
        harnessCaps: {},
        roleTier: ROLE_TIER.LAPTOP,
        deviceFormFactor: 'desktop',
        online: true,
        isLocal: true,
        isPrimary: true,
      },
      {
        deviceId: 'desktop-win-01',
        name: 'Work PC',
        platform: 'win',
        osLabel: 'Windows',
        rttMs: 12,
        remoteControlAllowed: true,
        harnessCaps: {},
        roleTier: ROLE_TIER.LAPTOP,
        deviceFormFactor: 'desktop',
        online: true,
        isLocal: false,
        isPrimary: false,
      },
    ];

    mockRpcTransport(async (req) => {
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        const body = JSON.parse(new TextDecoder().decode(req.bodyBytes || new Uint8Array())) as {
          params?: { target_device_id?: string };
          target_device_id?: string;
        };
        const target = body.params?.target_device_id ?? body.target_device_id ?? '';
        if (target === 'desktop-win-01') {
          return {
            ok: true,
            result: {
              vendor: 'agy',
              valid: true,
              stale: false,
              data_source: 'exact',
              device_id: 'desktop-win-01',
              buckets: [
                { group: 'Gemini Models', window: '7d', remaining_ratio: 0.37 },
                { group: 'Claude and GPT models', window: '5h', remaining_ratio: 0.05 },
              ],
            },
          };
        }
        return {
          ok: true,
          result: {
            vendor: 'agy',
            valid: true,
            stale: false,
            data_source: 'exact',
            buckets: [
              { group: 'Claude and GPT models', window: '5h', remaining_ratio: 0 },
              { group: 'Gemini Models', window: '7d', remaining_ratio: 0.88 },
              { group: 'Gemini Models', window: '5h', remaining_ratio: 0.52 },
            ],
          },
        };
      }
      return { ok: true, result: { turns: [] } };
    });

    // Local sync populates host-scoped quotaByDevice['__local__'] even with 0 saved providers
    await syncVendorQuotas(['agy'], new Map(), { targetDeviceId: '', isLocalDevice: true });
    expect(acctUsageStore.providers).toHaveLength(0);
    expect(Object.keys(acctUsageStore.quotaByProvider)).toHaveLength(0);

    const agyCatalog = [
      {
        id: 'agy' as const,
        label: 'Antigravity',
        shortLabel: 'AGY',
        reserved: false,
        exeAvailable: true,
        modelsLive: true,
        models: ['gemini-4-neon-high'],
        modelLabels: {},
        defaultModel: 'gemini-4-neon-high',
        reasoningTiers: ['high'],
        defaultTier: 'high',
        permModes: [],
        defaultPermMode: 'default',
        supportsFast: false,
        capAudio: false,
      },
    ];

    const localPicker = render(ComposerModelPopover, {
      open: true,
      execDeviceId: 'mac-local',
      catalog: agyCatalog,
      currentVendor: agyCatalog[0],
      selectedVendor: 'agy',
      selectedModel: 'gemini-4-neon-high',
      selectedTier: 'high',
      onPickModel: () => undefined,
    });
    expect(localPicker.container.textContent).toContain('剩余 52%');
    expect(localPicker.container.textContent).not.toContain('剩余 0%');
    localPicker.unmount();

    // Remote host sync stays isolated: desktop-win-01 picker renders desktop-win-01 Gemini 37%, never leaking local 52%
    await syncVendorQuotas(['agy'], new Map(), { targetDeviceId: 'desktop-win-01', isLocalDevice: false });
    const remotePicker = render(ComposerModelPopover, {
      open: true,
      execDeviceId: 'desktop-win-01',
      catalog: agyCatalog,
      currentVendor: agyCatalog[0],
      selectedVendor: 'agy',
      selectedModel: 'gemini-4-neon-high',
      selectedTier: 'high',
      onPickModel: () => undefined,
    });
    expect(remotePicker.container.textContent).toContain('剩余 37%');
    expect(remotePicker.container.textContent).not.toContain('剩余 52%');

    // QA R1224-230421 P1: mounted remote node removal & restoration NEVER falls back to localNode 52%
    const [macLocalNode, desktopWinNode] = clusterStore.nodes;
    clusterStore.nodes = [macLocalNode!];
    await tick();
    expect(remotePicker.container.textContent).toContain('剩余 37%');
    expect(remotePicker.container.textContent).not.toContain('剩余 52%');

    clusterStore.nodes = [macLocalNode!, desktopWinNode!];
    await tick();
    expect(remotePicker.container.textContent).toContain('剩余 37%');
    expect(remotePicker.container.textContent).not.toContain('剩余 52%');
    remotePicker.unmount();

    // Absent remote exec_device_id with cached remote 37% (clusterStore.nodes has only local) -> renders 37%, NEVER 52%
    clusterStore.nodes = [macLocalNode!];
    const absentCachedPicker = render(ComposerModelPopover, {
      open: true,
      execDeviceId: 'desktop-win-01',
      catalog: agyCatalog,
      currentVendor: agyCatalog[0],
      selectedVendor: 'agy',
      selectedModel: 'gemini-4-neon-high',
      selectedTier: 'high',
      onPickModel: () => undefined,
    });
    expect(absentCachedPicker.container.textContent).toContain('剩余 37%');
    expect(absentCachedPicker.container.textContent).not.toContain('剩余 52%');
    absentCachedPicker.unmount();

    // Absent remote exec_device_id with NO remote cache + local 52% -> renders NO badge (NEVER 52%)
    const absentUncachedPicker = render(ComposerModelPopover, {
      open: true,
      execDeviceId: 'LINUXPC',
      catalog: agyCatalog,
      currentVendor: agyCatalog[0],
      selectedVendor: 'agy',
      selectedModel: 'gemini-4-neon-high',
      selectedTier: 'high',
      onPickModel: () => undefined,
    });
    expect(absentUncachedPicker.container.textContent).not.toContain('剩余 52%');
    expect(absentUncachedPicker.container.textContent).not.toContain('剩余');
    absentUncachedPicker.unmount();

    // Empty exec_device_id still resolves '__local__' cleanly -> renders 52%
    const emptyExecPicker = render(ComposerModelPopover, {
      open: true,
      execDeviceId: '',
      catalog: agyCatalog,
      currentVendor: agyCatalog[0],
      selectedVendor: 'agy',
      selectedModel: 'gemini-4-neon-high',
      selectedTier: 'high',
      onPickModel: () => undefined,
    });
    expect(emptyExecPicker.container.textContent).toContain('剩余 52%');
    emptyExecPicker.unmount();
  });
});
