import { readFileSync } from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { clusterStore } from '../bindings/cluster.svelte';
import { connStore } from '../bindings/conn.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import { vaultStore } from '../bindings/vault.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ClusterPrimaryDevicesCard from '../components/settings/settings/ClusterPrimaryDevicesCard.svelte';
import SecuritySettingsPane from '../components/settings/settings/SecuritySettingsPane.svelte';
import SettingsModal from '../components/settings/settings/SettingsModal.svelte';
import UsageHeroSummary from '../components/settings/usage/UsageHeroSummary.svelte';
import NotificationDrawer from '../shells/wide/sidebar/NotificationDrawer.svelte';
import SidebarProjectTree from '../shells/wide/sidebar/SidebarProjectTree.svelte';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

const readUi = (rel: string): string => readFileSync(path.resolve(process.cwd(), rel), 'utf8');

function mockMatchMedia(matchesFn: (query: string) => boolean): void {
  vi.stubGlobal('matchMedia', vi.fn((query: string) => ({
    matches: matchesFn(query),
    media: query,
    onchange: null,
    addListener: vi.fn(),
    removeListener: vi.fn(),
    addEventListener: vi.fn(),
    removeEventListener: vi.fn(),
    dispatchEvent: vi.fn(),
  })));
}

describe('T4-FE-WB-6: T4-ISS-19 Portrait Settings Overhaul + T4-ISS-18 (BF-912) + BF-889', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    connStore.status = 'connected';
    prefsStore.setLanguage('zh-CN');
    vaultStore.reset();
    workspaceStore.projects = [{
      id: 1, projUid: 'p1', name: 'DemoProj', description: '',
      workspacePath: '/srv/workspaces/Very/Long/Unbroken/Workspace/Path/botflow_demo/main',
      archived: false, managerBotId: 10, stages: [], homeModulesOrder: [],
    }];
    workspaceStore.bots = [
      {
        id: 10, botUid: 'b10', projId: 1, groupId: 0, name: 'DirectorBot', role: 'director',
        isManager: true, orgRole: 'worker', vendor: 'agy', model: 'gemini', reasoningTier: 'high',
        permMode: 'standard', dmConvId: 100, execDeviceId: 'dev_pri', bindEpoch: 1, sortOrder: 0,
        hidden: false, pinned: false, handoffSummary: '', extraDirs: [],
      },
      {
        id: 11, botUid: 'b11', projId: 1, groupId: 0, name: 'LeadFE', role: 'lead',
        isManager: false, orgRole: 'foreman', vendor: 'agy', model: 'gemini', reasoningTier: 'high',
        permMode: 'standard', dmConvId: 101, execDeviceId: 'dev_pri', bindEpoch: 1, sortOrder: 1,
        hidden: false, pinned: false, handoffSummary: '', extraDirs: [],
      },
      {
        id: 12, botUid: 'b12', projId: 1, groupId: 11, parentBotId: 11, name: 'WorkerUI', role: 'worker',
        isManager: false, orgRole: 'worker', vendor: 'agy', model: 'gemini', reasoningTier: 'high',
        permMode: 'standard', dmConvId: 102, execDeviceId: 'dev_pri', bindEpoch: 1, sortOrder: 2,
        hidden: false, pinned: false, handoffSummary: '', extraDirs: [],
      },
    ];
    mockRpcTransport(async () => ({ ok: true, result: { items: [], nodes: [], ok: true } }));
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    mockHostBridge(null);
    delete (window as { bfHost?: unknown }).bfHost;
    vi.unstubAllGlobals();
    vi.restoreAllMocks();
  });

  it('T4-ISS-19: triggers mobile portrait grouped menu on narrow phone (<=640px) AND portrait tablet (<820px) while keeping Desktop 2-pane untouched', async () => {
    // 1) Portrait narrow tablet (control-only, 768px portrait -> Master-Detail grouped menu)
    mockHostBridge({ isControlOnly: true, formFactor: 'tablet', hostPlatform: 'ios' });
    (window as { bfHost?: unknown }).bfHost = { isControlOnly: true, formFactor: 'tablet', hostPlatform: 'ios' };
    mockMatchMedia((q) => q.includes('orientation: portrait') && q.includes('819px'));

    const tabletView = render(SettingsModal, { open: true, projId: 1 });
    await tick();
    expect(screen.getByTestId('settings-modal').getAttribute('data-mobile-view')).toBe('menu');
    expect(screen.getByTestId('settings-mobile-menu').querySelector('.bf-set-list')?.getAttribute('data-portrait-grouped')).toBe('true');
    // Tapping a menu item drills into detail view, and back button returns to grouped menu
    await fireEvent.click(screen.getByTestId('settings-nav-security'));
    expect(screen.getByTestId('settings-modal').getAttribute('data-mobile-view')).toBe('detail');
    await fireEvent.click(screen.getByTestId('settings-mobile-back-btn'));
    expect(screen.getByTestId('settings-modal').getAttribute('data-mobile-view')).toBe('menu');
    tabletView.unmount();

    // 2) Desktop wide (>640px, non-control-only) keeps classic 2-pane layout unchanged
    mockHostBridge({ isControlOnly: false, formFactor: 'desktop', hostPlatform: 'desktop' });
    delete (window as { bfHost?: unknown }).bfHost;
    mockMatchMedia(() => false);
    const deskView = render(SettingsModal, { open: true, projId: 1 });
    await tick();
    expect(screen.getByTestId('settings-modal').getAttribute('data-mobile-view')).toBe('desktop');
    expect(screen.getByTestId('settings-mobile-menu').querySelector('.bf-set-list')?.getAttribute('data-portrait-grouped')).toBeNull();
    deskView.unmount();
  });

  it('T4-ISS-19 (BF-887/896/894/888): phone vs tablet security copy, break-all workspace path, nowrap primary badge & non-empty online prefix', async () => {
    // BF-887 Phone vs Tablet + BF-896 workspace path
    mockHostBridge({ isControlOnly: true, hostPlatform: 'android', formFactor: 'phone' });
    (window as { bfHost?: unknown }).bfHost = { isControlOnly: true, hostPlatform: 'android', formFactor: 'phone' };
    const phoneSec = render(SecuritySettingsPane, { projId: 1 });
    await tick();
    const phoneCard = screen.getByTestId('security-control-only-card');
    expect(phoneCard.getAttribute('data-control-form')).toBe('phone');
    expect(phoneCard.textContent).toContain('手机控制端');
    expect(phoneCard.textContent).not.toContain('平板控制端');
    expect(screen.getByTestId('security-workspace-path').classList.contains('bf-sec-path')).toBe(true);
    phoneSec.unmount();

    mockHostBridge({ isControlOnly: true, hostPlatform: 'ios', formFactor: 'tablet' });
    (window as { bfHost?: unknown }).bfHost = { isControlOnly: true, hostPlatform: 'ios', formFactor: 'tablet' };
    const tabSec = render(SecuritySettingsPane, { projId: 1 });
    await tick();
    const tabCard = screen.getByTestId('security-control-only-card');
    expect(tabCard.getAttribute('data-control-form')).toBe('tablet');
    expect(tabCard.textContent).toContain('平板控制端');
    tabSec.unmount();

    // BF-894 & BF-888: primary badge nowrap + never dangling leading dot even on punctuation-only osLabel
    clusterStore.nodes = [
      { deviceId: 'dev_pri', name: 'MacMini', osLabel: '·', deviceFormFactor: 'desktop', roleTier: 20, online: true, isPrimary: true, isLocal: true, rttMs: 1, remoteControlAllowed: true, harnessCaps: {} },
      { deviceId: 'dev_ph', name: 'vivo', osLabel: '', deviceFormFactor: 'phone', botCap: 'control_only', roleTier: 1, online: true, isPrimary: false, isLocal: false, rttMs: 4, remoteControlAllowed: false, harnessCaps: {} },
    ];
    const clusterView = render(ClusterPrimaryDevicesCard);
    await tick();
    expect(screen.getByTestId('settings-primary-badge-dev_pri').textContent?.trim()).toBe('主设备');
    const priSub = screen.getByTestId('settings-cluster-sub-dev_pri').textContent?.trim() ?? '';
    expect(priSub.startsWith('·')).toBe(false);
    expect(priSub).toContain('在线');
    const phSub = screen.getByTestId('settings-cluster-sub-dev_ph').textContent?.trim() ?? '';
    expect(phSub.startsWith('·')).toBe(false);
    expect(phSub).toContain('移动设备');
    clusterView.unmount();
  });

  it('T4-ISS-18 (BF-912) & BF-889: SidebarProjectTree 3-tier 1px guides + lead count, UsageHeroSummary minimal KPI, NotificationDrawer routes to approvals', async () => {
    // SidebarProjectTree 3-tier guide lines & right-aligned lead count
    const treeView = render(SidebarProjectTree, {
      activeProjId: 1,
      activeConvId: 101,
      searchQuery: '',
      onSelectBot: vi.fn(),
      onSelectConv: vi.fn(),
      onOpenProjectMenu: vi.fn(),
      onOpenProjectQuickAdd: vi.fn(),
      onOpenBotMenu: vi.fn(),
      onOpenGroupConvMenu: vi.fn(),
    });
    await tick();
    expect(treeView.container.querySelector('.bf-tree-scroll')?.getAttribute('data-tree-guides')).toBe('true');
    expect(screen.getByTestId('sidebar-lead-count-11').textContent?.trim()).toBe('1');
    treeView.unmount();

    // UsageHeroSummary minimal 1-hero KPI + corner badge + concentric radii
    const usageView = render(UsageHeroSummary, {
      summary: {
        totalTurns: 42, inputTokens: 12000, outputTokens: 8000, cacheReadTokens: 60000,
        cacheCreationTokens: 0, reasoningTokens: 0, totalTokens: 80000, effectiveBilledTokens: 20000,
        cacheHitPct: 75, costUsd: 0.42,
      },
      totalTokens: 80000,
      billedTokens: 20000,
      cacheHitPct: 75,
      avgTokensPerTurn: 1904,
      avgCostPerTurn: 0.01,
      periodDelta: { currentTokens: 80000, prevTokens: 70000, deltaPct: 14.3 },
      deltaLabel: '较上期',
      budgetProgress: { enabled: false, todayCostUsd: 0, todayTotalTokens: 0, limitUsd: 0, warnUsd: 0, warnTokens: 0, ratioPct: 0, tone: 'disabled' },
      budgetError: null,
      scopeType: 'daily_global',
    });
    expect(screen.getByTestId('usage-kpi-strip').getAttribute('data-bf912-kpi')).toBe('minimal');
    expect(screen.getByTestId('usage-kpi-input').textContent).toContain('12,000');
    expect(screen.getByTestId('usage-hero-total').textContent).toContain('80K');
    usageView.unmount();

    // BF-889: NotificationDrawer "去审批中心" forces approvals view even when custom callback omits it
    routerStore.tasksViewMode = 'schedules';
    const onOpenApprovals = vi.fn();
    const nd = render(NotificationDrawer, { open: true, onClose: vi.fn(), onOpenApprovals });
    await fireEvent.click(screen.getByTestId('notification-go-approvals-btn'));
    expect(onOpenApprovals).toHaveBeenCalledTimes(1);
    expect(routerStore.tasksViewMode).toBe('approvals');
    nd.unmount();
  });

  it('enforces CSS cascade order (980px before 640px), BF-893/886/895/896 portrait CSS, LOC caps & 0 hardcoded hex/rgba/blur', () => {
    const modalCss = readUi('src/components/settings/settings/settings_modal.css');
    const sharedCss = readUi('src/components/settings/settings/settings_shared.css');
    const asrCss = readUi('src/components/settings/settings/voice_asr_card.css');
    const vaultCss = readUi('src/components/settings/settings/vault_settings_pane.css');
    const modalSvelte = readUi('src/components/settings/settings/SettingsModal.svelte');
    const prefsSvelte = readUi('src/components/settings/settings/PrefsSettingsPane.svelte');
    const vaultSvelte = readUi('src/components/settings/settings/VaultSettingsPane.svelte');
    const treeSvelte = readUi('src/shells/wide/sidebar/SidebarProjectTree.svelte');
    const usageSvelte = readUi('src/components/settings/usage/UsageHeroSummary.svelte');

    // Cascade bug fixed: @media (max-width: 980px) MUST precede @media (max-width: 640px)
    const idx980 = modalCss.indexOf('@media (max-width: 980px)');
    const idx640 = modalCss.indexOf('@media (max-width: 640px)');
    expect(idx980).toBeGreaterThan(-1);
    expect(idx640).toBeGreaterThan(idx980);
    expect(modalCss).toContain('.bf-set.is-mobile-portrait .bf-set-list');
    expect(modalCss).toContain('min-height: 48px;');
    expect(modalCss).toContain('font-size: var(--bf-st-fs-card);');

    // Portrait typography lift & BF-895/896 rules in settings_shared.css + voice_asr_card.css (0 cross-file collisions)
    expect(sharedCss).toContain('--bf-st-fs-title: 1.05rem;');
    expect(sharedCss).toContain('--bf-st-fs-body: 0.90rem;');
    expect(sharedCss).not.toContain('.bf-asr-hdr-row');
    expect(asrCss).toContain('.bf-set.is-mobile-portrait .bf-asr-hdr-row');
    expect(sharedCss).toContain('.bf-sec-path');

    // BF-893/886 portrait vault rules for both 640px and .is-mobile-portrait
    expect(vaultCss).toContain('.bf-set.is-mobile-portrait .bf-vsp-table tr');
    expect(vaultCss).toContain('.bf-set.is-mobile-portrait .bf-vsp-toolbar input[type=\'search\']');

    // BF-912 SidebarProjectTree guide lines & calm active pill
    expect(treeSvelte).toContain('border-left: 1px solid var(--color-border-subtle);');
    expect(treeSvelte).toContain('font-variant-numeric: tabular-nums;');

    // Strict LOC budgets
    expect(modalSvelte.split(/\r?\n/).length).toBeLessThanOrEqual(380);
    expect(prefsSvelte.split(/\r?\n/).length).toBeLessThanOrEqual(395);
    expect(vaultSvelte.split(/\r?\n/).length).toBeLessThanOrEqual(375);
    expect(treeSvelte.split(/\r?\n/).length).toBeLessThanOrEqual(378);

    // Zero hardcoded hex/rgba, zero backdrop-filter: blur(, zero setInterval
    for (const src of [modalCss, sharedCss, vaultCss, treeSvelte, usageSvelte]) {
      expect(src).not.toMatch(/#[0-9a-fA-F]{3,8}\b/);
      expect(src).not.toMatch(/\brgba?\s*\(/i);
      expect(src).not.toMatch(/backdrop-filter\s*:\s*blur\(/i);
      expect(src).not.toMatch(/\bsetInterval\s*\(/);
    }
  });
});
