// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { ROLE_TIER } from '@botflow/core/protocol';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { catalogStore, normalizeHarnessDiagItem } from '../bindings/catalog.svelte';
import { clusterStore, type ClusterNode } from '../bindings/cluster.svelte';
import * as qh from '../lib/quota_fetch_helper';
import CompactLeftDrawer from '../shells/compact/CompactLeftDrawer.svelte';
import QuotaPopover from '../shells/wide/sidebar/QuotaPopover.svelte';
import { assertTargetFilesZeroCssIssues } from './css_isolation_audit';
import { mockRpcTransport, resetTestHarness } from './test_harness';

const UI_SRC_ROOT = path.resolve(process.cwd(), 'src');
const readUiSrc = (rel: string): string => fs.readFileSync(path.join(UI_SRC_ROOT, rel), 'utf8');

function makeNode(
  deviceId: string,
  name: string,
  opts: Partial<ClusterNode> = {},
): ClusterNode {
  return {
    deviceId,
    name,
    platform: 'macos',
    osLabel: 'macOS',
    rttMs: 6,
    remoteControlAllowed: true,
    online: true,
    isPrimary: false,
    isLocal: false,
    roleTier: ROLE_TIER.WORKSTATION,
    deviceFormFactor: 'desktop',
    botCap: 'harness_ready',
    harnessCaps: {
      agy: { enabled: true },
      claude: { enabled: true },
      codex: { enabled: true },
    },
    ...opts,
  };
}

describe('BF-917 (Boss S1228-062629): 100% Single-Source Quota Controller + QuotaChannelCard Reuse (Wide == Compact)', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    qh.clearQuotaSwrCache();
    acctUsageStore.providers = [];
    acctUsageStore.quotaByProvider = {};
    acctUsageStore.quotaByDevice = {};
    acctUsageStore.setSelectedQuotaDevice('');
    clusterStore.nodes = [];
    catalogStore.harnessDiag = {};
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    qh.clearQuotaSwrCache();
    vi.restoreAllMocks();
  });

  it('retires compact_quota_helper.ts (0 dual-track) and wires BOTH QuotaPopover & CompactLeftDrawer to shared components/common primitives', () => {
    expect(fs.existsSync(path.join(UI_SRC_ROOT, 'shells/compact/compact_quota_helper.ts'))).toBe(false);
    expect(fs.existsSync(path.join(UI_SRC_ROOT, 'shells/wide/sidebar/QuotaChannelCard.svelte'))).toBe(false);
    expect(fs.existsSync(path.join(UI_SRC_ROOT, 'shells/wide/sidebar/QuotaHostSwitcher.svelte'))).toBe(false);

    const wideSrc = readUiSrc('shells/wide/sidebar/QuotaPopover.svelte');
    const compactSrc = readUiSrc('shells/compact/CompactLeftDrawer.svelte');
    for (const src of [wideSrc, compactSrc]) {
      expect(src).toContain('createQuotaPanelController');
      expect(src).toContain('QuotaChannelCard');
      expect(src).toContain('QuotaHostSwitcher');
    }
    expect(compactSrc).not.toContain('compact_quota_helper');
    expect(compactSrc).not.toContain("t('主控')");
    expect(wideSrc.split('\n').length).toBeLessThanOrEqual(400);
    expect(compactSrc.split('\n').length).toBeLessThanOrEqual(400);

    const iso = assertTargetFilesZeroCssIssues(UI_SRC_ROOT, [
      'components/common/quota_panel_shared.css',
      'components/common/QuotaChannelCard.svelte',
      'components/common/QuotaHostSwitcher.svelte',
      'shells/wide/sidebar/quota_popover.css',
      'shells/wide/sidebar/QuotaPopover.svelte',
      'shells/compact/compact_drawer.css',
      'shells/compact/CompactLeftDrawer.svelte',
    ]);
    expect(iso.collisionsInvolvingTargets).toEqual([]);
    expect(iso.globalInCssInTargets).toEqual([]);
    expect(iso.orphansInTargets).toEqual([]);
  });

  it('renders AGY + Claude Code + Codex identically on BOTH Wide QuotaPopover and Portrait CompactLeftDrawer from the exact same data source', async () => {
    acctUsageStore.providers = [
      { id: 1, vendor: 'agy', label: 'AGY', active: true, hasSecret: false, authKind: 'cli' },
      { id: 2, vendor: 'claude', label: 'Claude', active: true, hasSecret: false, authKind: 'cli' },
      { id: 3, vendor: 'codex', label: 'Codex', active: true, hasSecret: false, authKind: 'cli' },
    ];
    catalogStore.harnessDiag = {
      agy: normalizeHarnessDiagItem({ vendor: 'agy', cli: 'agy', status: 'ok', logged_in: true, installed: true }),
      claude: normalizeHarnessDiagItem({ vendor: 'claude', cli: 'claude', status: 'ok', logged_in: true, installed: true }),
      codex: normalizeHarnessDiagItem({ vendor: 'codex', cli: 'codex', status: 'ok', logged_in: true, installed: true }),
    };

    mockRpcTransport(async (req) => {
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes || new Uint8Array())) as {
          params?: { vendor?: string };
        };
        const vendor = parsed.params?.vendor ?? '';
        if (vendor === 'agy') {
          return {
            ok: true,
            result: {
              vendor: 'agy',
              valid: true,
              data_source: 'exact',
              plan: 'Antigravity',
              buckets: [
                { group: 'Gemini Models', window: '5h', remaining_ratio: 0.78 },
                { group: 'Claude and GPT models', window: '5h', remaining_ratio: 0.64 },
              ],
            },
          };
        }
        if (vendor === 'claude') {
          return {
            ok: true,
            result: {
              vendor: 'claude',
              valid: true,
              data_source: 'exact',
              plan: 'Max',
              buckets: [{ group: 'Claude', window: '5h', remaining_ratio: 0.55 }],
            },
          };
        }
        if (vendor === 'codex') {
          return {
            ok: true,
            result: {
              vendor: 'codex',
              valid: true,
              data_source: 'exact',
              plan_type: 'pro_20x',
              buckets: [{ group: 'Codex', window: '7d', remaining_ratio: 0.91 }],
            },
          };
        }
      }
      return { ok: true, result: { turns: [] } };
    });

    const wide = render(QuotaPopover, { open: true, onClose: vi.fn() });
    await waitFor(() => {
      expect(screen.getByTestId('quota-channel-agy')).toBeTruthy();
      expect(screen.getByTestId('quota-channel-claude')).toBeTruthy();
      expect(screen.getByTestId('quota-channel-codex')).toBeTruthy();
    });
    const wideAgy = screen.getByTestId('quota-channel-agy').textContent;
    const wideClaude = screen.getByTestId('quota-channel-claude').textContent;
    const wideCodex = screen.getByTestId('quota-channel-codex').textContent;
    expect(wideAgy).toContain('78%');
    expect(wideClaude).toContain('55%');
    expect(wideCodex).toContain('91%');
    wide.unmount();

    const compact = render(CompactLeftDrawer, {
      open: true,
      initialQuotaExpanded: true,
      onClose: vi.fn(),
      onOpenSubpage: vi.fn(),
      onOpenPair: vi.fn(),
    });
    await waitFor(() => {
      expect(screen.getByTestId('quota-channel-agy')).toBeTruthy();
      expect(screen.getByTestId('quota-channel-claude')).toBeTruthy();
      expect(screen.getByTestId('quota-channel-codex')).toBeTruthy();
    });
    expect(screen.getByTestId('quota-channel-agy').textContent).toBe(wideAgy);
    expect(screen.getByTestId('quota-channel-claude').textContent).toBe(wideClaude);
    expect(screen.getByTestId('quota-channel-codex').textContent).toBe(wideCodex);
    compact.unmount();
  });

  it('multi-host switcher shows localHostPill ONLY on isLocal, NEVER tags remote followers 主控, NEVER leaks local quotaByProvider onto remote follower, and refreshes stale snapshots on open', async () => {
    const localNode = makeNode('dev-local', 'MacMini', { isLocal: true, isPrimary: true });
    const remoteNode = makeNode('dev-remote', 'LinuxBox', {
      isLocal: false,
      isPrimary: false,
      harnessCaps: { claude: { enabled: true } },
    });
    clusterStore.nodes = [localNode, remoteNode];
    acctUsageStore.providers = [
      { id: 10, vendor: 'agy', label: 'Local AGY', active: true, hasSecret: false, authKind: 'cli' },
    ];
    acctUsageStore.quotaByProvider = {
      10: {
        providerId: 10,
        vendor: 'agy',
        updatedAtMs: Date.now(),
        buckets: [{ bucket: 'Gemini · 5h', used: 10, limit: 100 }],
      },
    };

    const calls: Array<{ method: string; vendor: string; target: string; force: unknown }> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        const body = JSON.parse(new TextDecoder().decode(req.bodyBytes || new Uint8Array())) as {
          params?: { vendor?: string; target_device_id?: string; force?: unknown };
        };
        const vendor = body.params?.vendor ?? '';
        const target = body.params?.target_device_id ?? '';
        calls.push({ method: req.method, vendor, target, force: body.params?.force });
        if (target === 'dev-remote' && (vendor === 'claude' || vendor === 'all')) {
          return {
            ok: true,
            result: {
              device_id: 'dev-remote',
              offline: false,
              items: [
                {
                  vendor: 'claude',
                  device_id: 'dev-remote',
                  valid: true,
                  data_source: 'exact',
                  buckets: [{ group: 'Claude', window: '5h', remaining_ratio: 0.44 }],
                },
              ],
            },
          };
        }
        return {
          ok: true,
          result: {
            vendor,
            valid: true,
            stale: req.method === 'acct.quota.get',
            data_source: req.method === 'acct.quota.get' ? 'estimated' : 'exact',
            buckets: [{ group: 'Gemini', window: '5h', remaining_ratio: 0.85 }],
          },
        };
      }
      return { ok: true, result: { turns: [] } };
    });

    const view = render(CompactLeftDrawer, {
      open: true,
      initialQuotaExpanded: true,
      onClose: vi.fn(),
      onOpenSubpage: vi.fn(),
      onOpenPair: vi.fn(),
    });

    // Local host shows '本机' pill and reads 4869 cache ONLY on open (BF-866: 0 auto acct.quota.probe)
    await waitFor(() => {
      expect(screen.getByTestId('quota-host-switcher-btn').textContent).toContain('本机');
      expect(calls.some((c) => c.method === 'acct.quota.get' && c.force === false)).toBe(true);
    });
    expect(calls.some((c) => c.method === 'acct.quota.probe')).toBe(false);

    // Switch to remote follower -> pill disappears (ZERO '主控' / '本机' on follower) & local AGY does NOT leak onto LinuxBox
    await fireEvent.click(screen.getByTestId('quota-host-switcher-btn'));
    await fireEvent.click(screen.getByTestId('quota-host-opt-dev-remote'));

    await waitFor(() => {
      expect(screen.getByTestId('quota-channel-claude').textContent).toContain('44%');
    });
    const switcherText = screen.getByTestId('quota-host-switcher-btn').textContent ?? '';
    expect(switcherText).toContain('LinuxBox');
    expect(switcherText).not.toContain('主控');
    expect(switcherText).not.toContain('本机');
    expect(screen.queryByTestId('quota-channel-agy')).toBeNull();
    view.unmount();
  });
});
