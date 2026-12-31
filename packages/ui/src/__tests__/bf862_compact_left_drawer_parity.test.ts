import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import { accountStore } from '../bindings/account.svelte';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { catalogStore, normalizeHarnessDiagItem } from '../bindings/catalog.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { connStore } from '../bindings/conn.svelte';
import { pluginsStore } from '../bindings/plugins.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import {
  BotExecPermsPane,
  SecuritySettingsPane,
  StorageSettingsPane,
  VaultSettingsPane,
} from '../components/settings';
import CompactLeftDrawer from '../shells/compact/CompactLeftDrawer.svelte';
import CompactSubpageSheet from '../shells/compact/CompactSubpageSheet.svelte';
import type { PhoneSubpageId } from '../shells/compact/compact_types';
import { clearQuotaSwrCache } from '../lib/quota_fetch_helper';
import { mockRpcTransport, resetTestHarness } from './test_harness';

describe('BF-862: Portrait Left Drawer 1:1 Parity (Avatar->Account, Toolbar+Settings Split, Wide Subpage Panes)', () => {
  beforeEach(() => {
    resetTestHarness();
    prefsStore.setLang('zh-CN');
    connStore.status = 'connected';
    routerStore.accountLoginOpen = false;
    accountStore.enrolled = true;
    accountStore.accountName = 'Boss Primary';
    accountStore.activeAccountId = 'acct_1';
    accountStore.accountCount = 1;
    accountStore.accounts = [
      { account_id: 'acct_1', label: 'Boss Primary', group_tag_prefix: 'acct_1:', auth_epoch: 1, is_active: true },
    ];
    accountStore.mobileVaultAccounts = [];
    tasksStore.schedules = [];
    voiceAsrConfigStore.enabled = true;
    pluginsStore.plugins = [
      {
        id: 'dao-code-flow',
        name: 'Code Flow',
        version: '0.2.1',
        description: 'DAO Code Flow',
        origin: 'http://127.0.0.1:41990',
        entryUrl: 'http://127.0.0.1:41990/',
        enabled: true,
        trusted: true,
        mode: 'loopback',
        hasCommand: true,
      },
      {
        id: 'disabled-plugin',
        name: 'Disabled Tool',
        version: '1.0.0',
        description: 'Hidden when disabled',
        origin: '',
        entryUrl: '',
        enabled: false,
        trusted: true,
        mode: 'static',
        hasCommand: false,
      },
    ];
    mockRpcTransport(async () => ({ ok: true, result: {} }));
  });

  afterEach(() => {
    mockRpcTransport(null);
    clearQuotaSwrCache();
    routerStore.accountLoginOpen = false;
    pluginsStore.plugins = [];
    vi.restoreAllMocks();
  });

  it('exports all 5 Wide settings panes from components/settings barrel', () => {
    expect(BotExecPermsPane).toBeTruthy();
    expect(SecuritySettingsPane).toBeTruthy();
    expect(VaultSettingsPane).toBeTruthy();
    expect(StorageSettingsPane).toBeTruthy();
  });

  it('wires avatar click strictly to AccountLoginModal (never Settings), removes login pill & duplicate switcher, and shows count only when >1', async () => {
    const onClose = vi.fn();
    const onOpenSubpage = vi.fn();

    const singleView = render(CompactLeftDrawer, {
      open: true,
      onClose,
      onOpenSubpage,
      onOpenPair: vi.fn(),
    });

    expect(screen.queryByTestId('phone-drawer-account-login-btn')).toBeNull();
    expect(screen.queryByTestId('phone-drawer-account-switcher')).toBeNull();
    const avatarBtn = screen.getByTestId('phone-drawer-account-btn');
    expect(avatarBtn.textContent).toContain('Boss Primary');
    expect(avatarBtn.textContent).not.toContain('账号');

    await fireEvent.click(avatarBtn);
    expect(onClose).toHaveBeenCalledTimes(1);
    expect(routerStore.accountLoginOpen).toBe(true);
    expect(onOpenSubpage).not.toHaveBeenCalled();
    singleView.unmount();

    // When >1 saved accounts exist, avatar subline displays concise count without duplicate switcher card
    accountStore.accountCount = 3;
    const multiView = render(CompactLeftDrawer, {
      open: true,
      onClose: vi.fn(),
      onOpenSubpage: vi.fn(),
      onOpenPair: vi.fn(),
    });
    expect(screen.queryByTestId('phone-drawer-account-switcher')).toBeNull();
    expect(screen.getByTestId('phone-drawer-account-btn').textContent).toContain('3');
    multiView.unmount();
  });

  it('splits drawer cleanly into Quota card + 「工具栏」 (incl. enabled plugins) + 「设置」 (6 Wide settings + Pair) with zero legacy diag/voice/models rows', async () => {
    const opened: PhoneSubpageId[] = [];
    const onOpenPair = vi.fn();
    const onClose = vi.fn();

    render(CompactLeftDrawer, {
      open: true,
      onClose,
      onOpenSubpage: (p: PhoneSubpageId) => opened.push(p),
      onOpenPair,
    });

    // Legacy mixed entries & standalone diag card removed
    expect(screen.queryByTestId('phone-drawer-nav-diag')).toBeNull();
    expect(screen.queryByTestId('phone-drawer-nav-voice')).toBeNull();
    expect(screen.queryByTestId('phone-drawer-nav-models')).toBeNull();

    // Order: avatar -> quota card -> 工具栏 -> 设置 -> theme pill
    const avatarBtn = screen.getByTestId('phone-drawer-account-btn');
    const quotaCard = screen.getByTestId('phone-drawer-quota-card');
    const toolbarSec = screen.getByTestId('phone-drawer-section-toolbar');
    const settingsSec = screen.getByTestId('phone-drawer-section-settings');
    expect(avatarBtn.compareDocumentPosition(quotaCard) & Node.DOCUMENT_POSITION_FOLLOWING).toBeTruthy();
    expect(quotaCard.compareDocumentPosition(toolbarSec) & Node.DOCUMENT_POSITION_FOLLOWING).toBeTruthy();
    expect(toolbarSec.compareDocumentPosition(settingsSec) & Node.DOCUMENT_POSITION_FOLLOWING).toBeTruthy();
    expect(screen.getByTestId('phone-drawer-group-toolbar').textContent?.trim()).toBe('工具栏');
    expect(screen.getByTestId('phone-drawer-group-settings').textContent?.trim()).toBe('设置');
    expect(screen.getByTestId('phone-drawer-theme-pill')).toBeTruthy();

    // Enabled plugin appears in 工具栏; disabled plugin hidden
    expect(screen.getByTestId('phone-drawer-nav-plugin-dao-code-flow')).toBeTruthy();
    expect(screen.queryByTestId('phone-drawer-nav-plugin-disabled-plugin')).toBeNull();

    // Prefs item includes Voice ASR status subline
    expect(screen.getByTestId('phone-drawer-nav-prefs').textContent).toContain('语音输入 (ASR)');
    expect(screen.getByTestId('phone-drawer-nav-prefs').textContent).toContain('已开启');

    // Click every toolbar & settings navigation item
    const expectedOrder: Array<[string, PhoneSubpageId]> = [
      ['phone-drawer-nav-schedules', 'schedules'],
      ['phone-drawer-nav-plugins', 'plugins'],
      ['phone-drawer-nav-usage', 'usage'],
      ['phone-drawer-nav-plugin-dao-code-flow', 'plugin:dao-code-flow'],
      ['phone-drawer-nav-prefs', 'prefs'],
      ['phone-drawer-nav-permissions', 'permissions'],
      ['phone-drawer-nav-security', 'security'],
      ['phone-drawer-nav-vault', 'vault'],
      ['phone-drawer-nav-storage', 'storage'],
    ];

    expect(screen.queryByTestId('phone-drawer-nav-accounts')).toBeNull();
    expect(screen.getByTestId('phone-drawer-nav-permissions').textContent).toContain('模型与权限');

    for (const [testId] of expectedOrder) {
      await fireEvent.click(screen.getByTestId(testId));
    }
    expect(opened).toEqual(expectedOrder.map(([, id]) => id));

    // BF-1091: duplicate QR pair nav row uprooted from side drawer
    expect(screen.queryByTestId('phone-drawer-nav-pair')).toBeNull();
    expect(onOpenPair).not.toHaveBeenCalled();
  });

  it('mounts exact Wide panes inside CompactSubpageSheet for all PhoneSubpageId entries including plugin:${id} with CompactTopBar back button', async () => {
    const cases: Array<{ page: PhoneSubpageId; expectedTitle: string; expectedChildTestId: string }> = [
      { page: 'prefs', expectedTitle: '通用', expectedChildTestId: 'settings-prefs-pane' },
      { page: 'accounts', expectedTitle: '模型与权限', expectedChildTestId: 'settings-bot-exec-perms' },
      { page: 'permissions', expectedTitle: '模型与权限', expectedChildTestId: 'settings-bot-exec-perms' },
      { page: 'security', expectedTitle: '安全', expectedChildTestId: 'settings-security-pane' },
      { page: 'vault', expectedTitle: '密码保险箱', expectedChildTestId: 'settings-vault-pane' },
      { page: 'storage', expectedTitle: '数据与备份', expectedChildTestId: 'storage-import-pane' },
      { page: 'plugin:dao-code-flow', expectedTitle: 'Code Flow', expectedChildTestId: 'plugin-frame-pane' },
    ];

    for (const tc of cases) {
      const onClose = vi.fn();
      const view = render(CompactSubpageSheet, {
        page: tc.page,
        projId: 1,
        onClose,
      });

      const sheet = screen.getByTestId(`phone-subpage-${tc.page}`);
      expect(sheet.getAttribute('aria-label')).toBe(tc.expectedTitle);
      expect(sheet.textContent).toContain(tc.expectedTitle);
      expect(screen.getByTestId(tc.expectedChildTestId)).toBeTruthy();

      const backBtn = screen.getByTestId('phone-topbar-back');
      await fireEvent.click(backBtn);
      expect(onClose).toHaveBeenCalledTimes(1);
      view.unmount();
    }

    for (const toolPage of [
      { page: 'schedules' as const, title: '定时任务' },
      { page: 'plugins' as const, title: '工具与插件' },
      { page: 'usage' as const, title: '用量统计' },
    ]) {
      const onClose = vi.fn();
      const view = render(CompactSubpageSheet, { page: toolPage.page, projId: 1, onClose });
      expect(screen.getByTestId(`phone-subpage-${toolPage.page}`).getAttribute('aria-label')).toBe(toolPage.title);
      await fireEvent.click(screen.getByTestId('phone-topbar-back'));
      expect(onClose).toHaveBeenCalledTimes(1);
      view.unmount();
    }
  });

  it('BF-859: renders healthy AGY & Codex quota SegmentedBars in CompactLeftDrawer with is-accent blue tone (0 is-ok) matching Wide QuotaChannelCard', async () => {
    clearQuotaSwrCache();
    acctUsageStore.providers = [
      { id: 42, vendor: 'agy', label: 'Antigravity CLI', active: true, hasSecret: false, authKind: 'cli' },
      { id: 77, vendor: 'codex', label: 'Codex CLI', active: true, hasSecret: false, authKind: 'cli' },
    ];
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
      codex: normalizeHarnessDiagItem({
        vendor: 'codex',
        cli: 'codex',
        path: '/usr/local/bin/codex',
        status: 'ok',
        logged_in: true,
        installed: true,
        version: '0.25.0',
      }),
    };

    mockRpcTransport(async (req) => {
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        const body = JSON.parse(new TextDecoder().decode(req.bodyBytes || new Uint8Array())) as {
          params?: { vendor?: string };
          vendor?: string;
        };
        const vendor = body.params?.vendor ?? body.vendor ?? '';
        if (vendor === 'codex') {
          return {
            ok: true,
            result: {
              vendor: 'codex',
              valid: true,
              stale: false,
              data_source: 'exact',
              plan_type: 'pro_20x',
              remaining_ratio: 0.82,
              buckets: [{ group: 'Codex', window: '7d', remaining_ratio: 0.82 }],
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
            plan: 'Antigravity',
            buckets: [
              { group: 'Gemini Models', window: '7d', remaining_ratio: 0.88 },
              { group: 'Gemini Models', window: '5h', remaining_ratio: 0.72 },
            ],
          },
        };
      }
      return { ok: true, result: {} };
    });

    const view = render(CompactLeftDrawer, {
      open: true,
      initialQuotaExpanded: true,
      onClose: vi.fn(),
      onOpenSubpage: vi.fn(),
      onOpenPair: vi.fn(),
    });

    await waitFor(() => {
      expect(screen.getByTestId('quota-buckets-agy')).toBeTruthy();
      expect(screen.getByTestId('quota-buckets-codex')).toBeTruthy();
    });

    const agyPool = screen.getByTestId('quota-buckets-agy');
    const codexRow = screen.getByTestId('quota-buckets-codex');
    expect(agyPool.textContent).toContain('7d');
    expect(codexRow.textContent).toContain('7d');
    expect(agyPool.querySelectorAll('.bf-seg-fill.is-accent').length).toBeGreaterThan(0);
    expect(agyPool.querySelectorAll('.bf-seg-fill.is-ok')).toHaveLength(0);
    expect(codexRow.querySelectorAll('.bf-seg-fill.is-accent').length).toBeGreaterThan(0);
    expect(codexRow.querySelectorAll('.bf-seg-fill.is-ok')).toHaveLength(0);
    view.unmount();
  });

  it('R2 QC P1 (#4451): CLI-auth host with EMPTY acctUsageStore.providers fetches & renders live AGY + Codex blue bars on expand and force-probes on manual refresh', async () => {
    clearQuotaSwrCache();
    acctUsageStore.providers = [];
    acctUsageStore.quotaByProvider = {};
    acctUsageStore.quotaByDevice = {};
    catalogStore.harnessDiag = {};

    const quotaRpcCalls: Array<{ method: string; vendor: string; force: unknown }> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        const body = JSON.parse(new TextDecoder().decode(req.bodyBytes || new Uint8Array())) as {
          params?: { vendor?: string; force?: unknown };
          vendor?: string;
          force?: unknown;
        };
        const vendor = body.params?.vendor ?? body.vendor ?? '';
        const force = body.params?.force ?? body.force;
        quotaRpcCalls.push({ method: req.method, vendor, force });
        if (vendor === 'codex') {
          return {
            ok: true,
            result: {
              vendor: 'codex',
              valid: true,
              stale: false,
              data_source: 'exact',
              plan_type: 'prolite',
              remaining_ratio: 0.35,
              buckets: [{ group: 'Codex', window: '7d', remaining_ratio: 0.35 }],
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
            plan: 'Antigravity',
            buckets: [
              { group: 'Gemini Models', window: '5h', remaining_ratio: 1.0 },
              { group: 'Claude and GPT models', window: '5h', remaining_ratio: 1.0 },
            ],
          },
        };
      }
      return { ok: true, result: {} };
    });

    const view = render(CompactLeftDrawer, {
      open: true,
      initialQuotaExpanded: true,
      onClose: vi.fn(),
      onOpenSubpage: vi.fn(),
      onOpenPair: vi.fn(),
    });

    await waitFor(() => {
      const agyBox = screen.getByTestId('quota-buckets-agy');
      expect(agyBox.textContent).toContain('Gemini');
      expect(agyBox.textContent).toContain('Claude/GPT');
      expect(screen.getByTestId('quota-buckets-codex').textContent).toContain('7d');
    });

    expect(view.container.textContent).not.toContain('暂无配额快照');
    expect(quotaRpcCalls.some((c) => c.method === 'acct.quota.get' && c.vendor === 'agy')).toBe(true);
    expect(quotaRpcCalls.some((c) => c.method === 'acct.quota.get' && c.vendor === 'codex')).toBe(true);

    const agyPool = screen.getByTestId('quota-buckets-agy');
    const codexRow = screen.getByTestId('quota-buckets-codex');
    expect(agyPool.querySelectorAll('.bf-seg-fill.is-accent').length).toBeGreaterThan(0);
    expect(agyPool.querySelectorAll('.bf-seg-fill.is-ok')).toHaveLength(0);
    expect(codexRow.querySelectorAll('.bf-seg-fill.is-accent').length).toBeGreaterThan(0);
    expect(codexRow.querySelectorAll('.bf-seg-fill.is-ok')).toHaveLength(0);

    // Manual refresh invokes acct.quota.probe with force=true
    const countBeforeRefresh = quotaRpcCalls.length;
    await fireEvent.click(screen.getByLabelText('刷新额度'));
    await waitFor(() => {
      expect(quotaRpcCalls.length).toBeGreaterThan(countBeforeRefresh);
      expect(quotaRpcCalls.some((c) => c.method === 'acct.quota.probe' && c.force === true)).toBe(true);
    });

    // BF-859 / BF-917: single-host / 0-host hides QuotaHostSwitcher; >1 host renders shared quota-host-switcher-btn
    expect(screen.queryByTestId('quota-host-switcher-btn')).toBeNull();
    view.unmount();

    const makeHostNode = (deviceId: string, name: string, isLocal: boolean) => ({
      deviceId,
      name,
      platform: 'macos',
      osLabel: 'macOS',
      rttMs: 8,
      remoteControlAllowed: true,
      online: true,
      isPrimary: isLocal,
      isLocal,
      roleTier: ROLE_TIER.WORKSTATION,
      deviceFormFactor: 'desktop' as const,
      botCap: 'harness_ready' as const,
      harnessCaps: { agy: { enabled: true } },
    });

    clusterStore.nodes = [makeHostNode('mac-1', 'MacMini', true)];
    const singleHostView = render(CompactLeftDrawer, {
      open: true,
      initialQuotaExpanded: true,
      onClose: vi.fn(),
      onOpenSubpage: vi.fn(),
      onOpenPair: vi.fn(),
    });
    expect(screen.queryByTestId('quota-host-switcher-btn')).toBeNull();
    singleHostView.unmount();

    clusterStore.nodes = [makeHostNode('mac-1', 'MacMini', true), makeHostNode('win-1', 'PowerPC', false)];
    const multiHostView = render(CompactLeftDrawer, {
      open: true,
      initialQuotaExpanded: true,
      onClose: vi.fn(),
      onOpenSubpage: vi.fn(),
      onOpenPair: vi.fn(),
    });
    expect(screen.getByTestId('quota-host-switcher-btn')).toBeTruthy();
    multiHostView.unmount();
    clusterStore.nodes = [];
  });
});
