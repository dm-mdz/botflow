// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import App from '../app/App.svelte';
import { resetNativeAsrProbeCache } from '../bindings/actions/voice_native_asr';
import { clusterStore } from '../bindings/cluster.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import BotModal from '../components/modals/BotModal.svelte';
import ProjectModal from '../components/modals/ProjectModal.svelte';
import BotModelRow from '../components/settings/settings/BotModelRow.svelte';
import PrefsSettingsPane from '../components/settings/settings/PrefsSettingsPane.svelte';
import SettingsModal from '../components/settings/settings/SettingsModal.svelte';
import VaultSettingsPane from '../components/settings/settings/VaultSettingsPane.svelte';
import VoiceAsrSettingsCard from '../components/settings/settings/VoiceAsrSettingsCard.svelte';
import UsageBreakdownSection from '../components/settings/usage/UsageBreakdownSection.svelte';
import UsageHeroSummary from '../components/settings/usage/UsageHeroSummary.svelte';
import CompactDevicesTab from '../shells/compact/CompactDevicesTab.svelte';
import CompactLeftDrawer from '../shells/compact/CompactLeftDrawer.svelte';
import { assertTargetFilesZeroCssIssues } from './css_isolation_audit';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

const UI_SRC_ROOT = path.resolve(process.cwd(), 'src');
const readUi = (rel: string): string => fs.readFileSync(path.join(UI_SRC_ROOT, rel), 'utf8');

function setViewport(width: number, height: number): void {
  Object.defineProperty(window, 'innerWidth', { configurable: true, writable: true, value: width });
  Object.defineProperty(window, 'innerHeight', { configurable: true, writable: true, value: height });
  document.documentElement.dataset.shellMode = 'phone_portrait';
}

describe('BF-931 (W2-B): Portrait 100dvh Modals, Vault 0-HScroll, Usage KPI Stacking, KB Form & BF-890 Audit', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    mockRpcTransport(async (req) => {
      if (req.method === 'sec.vault.list') {
        return {
          ok: true,
          result: {
            items: [
              {
                id: 1,
                scope: 'https://very-long-enterprise-sso-portal.internal.example.com/auth/login',
                username: 'architect@example.com',
                note: 'Production SSO credential',
                is_ai_managed: false,
                pre_authorized_bots: [],
              },
            ],
          },
        };
      }
      return { ok: true, result: { items: [], nodes: [] } };
    });
  });

  afterEach(() => {
    cleanup();
    delete document.documentElement.dataset.shellMode;
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('Deliverable 1: ModalShell enforces full 100dvh coverage on <=640px & phone_portrait with ZERO -24px bottom bleed-through gap', () => {
    const src = readUi('components/common/ModalShell.svelte');
    expect(src).not.toContain('env(safe-area-inset-top, 0px) - 24px');
    expect(src).toContain(":global(html[data-shell-mode='phone_portrait']) .bf-shell-dialog");
    expect(src).toContain('height: calc(100dvh - var(--bf-kb-inset, 0px));');
    expect(src).toContain('max-height: calc(100dvh - var(--bf-kb-inset, 0px));');
    expect(src).toMatch(/@media\s*\(max-width:\s*640px\)\s*\{[\s\S]*?\.bf-shell-dialog,\s*\.bf-shell-dialog-lg\s*\{[^}]*height:\s*calc\(100dvh - var\(--bf-kb-inset, 0px\)\);[^}]*overflow:\s*hidden;/s);
    // Desktop blur preserved, mobile/portrait strictly 0 blur
    expect(src).toMatch(/\.bf-shell-backdrop\s*\{[^}]*backdrop-filter:\s*blur\(6px\)/s);
    expect(src).toMatch(/:global\(html\[data-shell-mode='phone_portrait'\]\)\s*\.bf-shell-backdrop\s*\{[^}]*backdrop-filter:\s*none;/s);
  });

  it('Deliverable 2: ProjectModal + modal_form.css enforce bounded 100% flex scroll & sticky footer cleanly above --bf-kb-inset at 360x800 and 390x844', async () => {
    const mfCss = readUi('styles/modal_form.css');
    expect(mfCss).toMatch(/\.bf-mf-form\s*\{[^}]*height:\s*100%;[^}]*min-height:\s*0;[^}]*overflow:\s*hidden;/s);
    expect(mfCss).toMatch(/\.bf-mf-body\s*\{[^}]*overflow-y:\s*auto;[^}]*overflow-x:\s*hidden;/s);
    expect(mfCss).toMatch(/@media\s*\(max-width:\s*640px\)\s*\{[\s\S]*?\.bf-mf-body\s*\{[^}]*padding:\s*var\(--space-3\)\s+var\(--space-4\)\s+var\(--space-5\);/s);
    expect(mfCss).toMatch(/@media\s*\(max-width:\s*640px\)\s*\{[\s\S]*?\.bf-mf-foot\s*\{[^}]*flex-shrink:\s*0;[^}]*position:\s*sticky;[^}]*bottom:\s*0;/s);
    expect(mfCss).not.toContain('calc(var(--space-3) + max(env(safe-area-inset-bottom, 0px), var(--bf-safe-bottom, 0px)))');

    for (const [w, h] of [[360, 800], [390, 844]] as const) {
      setViewport(w, h);
      const view = render(ProjectModal, { open: true, mode: 'create', onClose: vi.fn() });
      await tick();
      expect(screen.getByTestId('project-modal')).toBeTruthy();
      expect(screen.getByTestId('proj-desc-input')).toBeTruthy();
      expect(screen.getByTestId('proj-submit-btn')).toBeTruthy();
      view.unmount();
    }
  });

  it('Deliverable 3: UsageHeroSummary + usage_pane.css stack .bf-k-top vertically on <=640px & phone_portrait so Avg/Turn label never collides with corner badge', async () => {
    const heroSrc = readUi('components/settings/usage/UsageHeroSummary.svelte');
    const usageCss = readUi('components/settings/usage/usage_pane.css');
    expect(heroSrc).toMatch(/@media\s*\(max-width:\s*640px\)\s*\{[\s\S]*?\.bf-k-top\s*\{[^}]*flex-direction:\s*column;[^}]*align-items:\s*flex-start;[^}]*gap:\s*4px;/s);
    expect(heroSrc).toContain(":global(html[data-shell-mode='phone_portrait']) .bf-k-top");
    expect(usageCss).toMatch(/@media\s*\(max-width:\s*640px\)\s*\{[\s\S]*?\.bf-k-top\s*\{[^}]*flex-direction:\s*column;[^}]*align-items:\s*flex-start;[^}]*gap:\s*4px;/s);

    setViewport(360, 800);
    const view = render(UsageHeroSummary, {
      summary: {
        totalTurns: 12, inputTokens: 4500, outputTokens: 2100, cacheReadTokens: 18000,
        cacheCreationTokens: 0, reasoningTokens: 0, totalTokens: 24600, effectiveBilledTokens: 6600,
        cacheHitPct: 73.2, costUsd: 0.0825,
      },
      totalTokens: 24600,
      billedTokens: 6600,
      cacheHitPct: 73.2,
      avgTokensPerTurn: 2050,
      avgCostPerTurn: 0.0069,
      periodDelta: { currentTokens: 24600, prevTokens: 20000, deltaPct: 23.0 },
      deltaLabel: '环比',
      budgetProgress: {
        enabled: false,
        todayCostUsd: 0,
        warnUsd: 0,
        limitUsd: 0,
        warnTokens: 0,
        todayTotalTokens: 0,
        ratioPct: 0,
        tone: 'disabled',
      },
      budgetError: null,
      scopeType: 'daily_global',
    });
    await tick();
    const avgKpi = screen.getByTestId('usage-kpi-avg-per-turn');
    expect(avgKpi.textContent).toContain('平均单轮消耗');
    expect(avgKpi.textContent).toContain('约 $0.0069 / 轮');
    view.unmount();
  });

  it('Deliverable 4: Password Vault & sibling Settings panes enforce 0 horizontal scroll stacked cards on <=860px, .bf-set.is-mobile-portrait & .ph-subpage at 360x800 and 390x844', async () => {
    const vaultCss = readUi('components/settings/settings/vault_settings_pane.css');
    const sharedCss = readUi('components/settings/settings/settings_shared.css');
    const modalCss = readUi('components/settings/settings/settings_modal.css');

    expect(vaultCss).toMatch(/\.bf-vsp\s*\{[^}]*max-width:\s*100%;[^}]*overflow-x:\s*hidden;[^}]*box-sizing:\s*border-box;/s);
    expect(vaultCss).toMatch(/@media\s*\(max-width:\s*860px\)\s*\{[\s\S]*?\.bf-vsp-table-wrap\s*\{[^}]*overflow-x:\s*hidden;/s);
    expect(vaultCss).toMatch(/@media\s*\(max-width:\s*860px\)\s*\{[\s\S]*?\.bf-vsp-table\s+tr\s*\{[^}]*flex-direction:\s*column;/s);
    expect(vaultCss).toContain('.ph-subpage .bf-vsp-table-wrap');
    expect(vaultCss).toContain('.ph-subpage .bf-vsp-table tr');
    expect(vaultCss).toContain('.bf-set.is-mobile-portrait .bf-vsp-table-wrap');

    expect(sharedCss).toMatch(/\.bf-st-stack\s*\{[^}]*max-width:\s*100%;[^}]*overflow-x:\s*hidden;[^}]*box-sizing:\s*border-box;/s);
    expect(sharedCss).toMatch(/\.bf-st-card\s*\{[^}]*max-width:\s*100%;[^}]*box-sizing:\s*border-box;/s);
    expect(modalCss).toMatch(/\.bf-set\.is-mobile-portrait\s*\{[^}]*max-width:\s*100%;[^}]*overflow:\s*hidden;/s);

    for (const [w, h] of [[360, 800], [390, 844]] as const) {
      setViewport(w, h);
      const host = document.createElement('div');
      host.className = 'ph-subpage';
      document.body.appendChild(host);
      const view = render(VaultSettingsPane, { target: host });
      await tick();
      expect(host.querySelector('.bf-vsp')).toBeTruthy();
      view.unmount();
      host.remove();
    }
  });

  it('Deliverable 5 (BF-890) & CSS isolation: ChatAcpToast stays top-right non-occluding, ComposerErrorBanner stays in-flow, and all W2-B targets have 0 CSS collisions', () => {
    const toastSrc = readUi('components/chat/ChatAcpToast.svelte');
    expect(toastSrc).toMatch(/\.bf-acp-toast\s*\{[^}]*position:\s*fixed;[^}]*top:\s*calc\(var\(--titlebar-h,\s*48px\)\s*\+\s*12px\);[^}]*right:\s*20px;/s);
    expect(toastSrc).not.toMatch(/\.bf-acp-toast\s*\{[^}]*bottom:/s);
    expect(toastSrc).toContain('max-width: min(340px, calc(100vw - 32px));');

    const popCss = readUi('components/chat/composer_bar_popovers.css');
    expect(popCss).toMatch(/\.bf-cp-err\s*\{[^}]*display:\s*flex;/s);
    expect(popCss).not.toMatch(/\.bf-cp-err\s*\{[^}]*position:\s*(fixed|absolute)/s);

    const iso = assertTargetFilesZeroCssIssues(UI_SRC_ROOT, [
      'components/common/ModalShell.svelte',
      'styles/modal_form.css',
      'components/settings/usage/UsageHeroSummary.svelte',
      'components/settings/usage/usage_pane.css',
      'components/settings/settings/vault_settings_pane.css',
      'components/settings/settings/settings_shared.css',
      'components/settings/settings/settings_modal.css',
      'components/workbench/tools/tools_shared.css',
      'components/chat/ChatAcpToast.svelte',
    ]);
    expect(iso.collisionsInvolvingTargets).toEqual([]);
    expect(iso.globalInCssInTargets).toEqual([]);
    expect(iso.orphansInTargets).toEqual([]);
  });

  it('CS-B (C5/C6/C7/C8/C10): ToolsPluginsPane portrait stack, Vault desktop fixed table, BF-985 capture Escape & static preview, SettingsModal portrait suppression & iPad <=1280px KPI stack', async () => {
    // C5 (BF-973/977): ToolsPluginsPane single-column stack on <=760px & .ph-subpage
    const toolsCss = readUi('components/workbench/tools/tools_shared.css');
    expect(toolsCss).toMatch(/@media\s*\(max-width:\s*760px\)\s*\{[\s\S]*?\.bf-tools-shell\s*\{[^}]*flex-direction:\s*column;/s);
    expect(toolsCss).toMatch(/\.ph-subpage\s+\.bf-tools-shell\s*\{[^}]*flex-direction:\s*column;/s);
    expect(toolsCss).toMatch(/\.ph-subpage\s+\.bf-tools-side\s*\{[^}]*flex-direction:\s*row;[^}]*overflow-x:\s*auto;/s);

    // C6 (BF-972/963): Vault desktop fixed table layout + balanced cols + wrap
    const vaultCss = readUi('components/settings/settings/vault_settings_pane.css');
    expect(vaultCss).toMatch(/\.bf-vsp-table\s*\{[^}]*table-layout:\s*fixed;/s);
    expect(vaultCss).toMatch(/\.bf-vsp-table-wrap\s*\{[^}]*overflow-x:\s*hidden;/s);
    expect(vaultCss).toMatch(/\.bf-vsp-table\s+th,\s*\.bf-vsp-table\s+td\s*\{[^}]*overflow-wrap:\s*anywhere;[^}]*word-break:\s*break-word;/s);
    expect(vaultCss).toMatch(/\.bf-vsp-acts\s*\{[^}]*flex-wrap:\s*wrap;/s);

    // C7 (BF-985): BotModalAvatarPreview passes animated={false} & ModalShell closes BotModal on capture-phase Escape
    const previewSrc = readUi('components/modals/BotModalAvatarPreview.svelte');
    expect(previewSrc).toContain('animated={false}');
    const modalShellSrc = readUi('components/common/ModalShell.svelte');
    expect(modalShellSrc).toContain("window.addEventListener('keydown', handleKeyDown, true)");

    routerStore.botModalMode = 'create';
    const botView = render(BotModal);
    await tick();
    expect(screen.getByTestId('bot-modal')).toBeTruthy();
    await fireEvent.keyDown(window, { key: 'Escape' });
    await tick();
    expect(routerStore.botModalMode).toBeNull();
    expect(screen.queryByTestId('bot-modal')).toBeNull();
    botView.unmount();

    // C8-pair: SettingsModal suppresses ModalShell on html[data-shell-mode='phone_portrait'] when open prop omitted, keeping routerStore.settingsOpen intact
    document.documentElement.dataset.shellMode = 'phone_portrait';
    routerStore.settingsOpen = true;
    routerStore.settingsTab = 'vault';
    const setView = render(SettingsModal);
    await tick();
    expect(screen.queryByTestId('settings-modal')).toBeNull();
    expect(routerStore.settingsOpen).toBe(true);
    // Rotating back to desktop/landscape immediately displays SettingsModal without losing settingsOpen!
    document.documentElement.dataset.shellMode = 'desktop_wide';
    await tick();
    await new Promise((r) => setTimeout(r, 10));
    await tick();
    expect(screen.getByTestId('settings-modal')).toBeTruthy();
    setView.unmount();
    routerStore.settingsOpen = false;

    // C10 (BF-984-KPI): Usage KPI stacks vertically on <=1280px (iPad Landscape)
    const heroSrc = readUi('components/settings/usage/UsageHeroSummary.svelte');
    const usageCss = readUi('components/settings/usage/usage_pane.css');
    expect(heroSrc).toMatch(/@media\s*\(max-width:\s*1280px\)\s*\{[\s\S]*?\.bf-k-top\s*\{[^}]*flex-direction:\s*column;/s);
    expect(usageCss).toMatch(/@media\s*\(max-width:\s*1280px\)\s*\{[\s\S]*?\.bf-k-top\s*\{[^}]*flex-direction:\s*column;/s);
  });

  it('CS-B Addendum (BF-986/987/988): BotModal portrait stack, Usage daily stacked cards, unified ASR toggle & mobile Prefs hide zoom/shortcuts', async () => {
    // BF-986: BotModal portrait single-col stack & orientation-neutral hint
    const plushCss = readUi('components/modals/bot_plush.css');
    const previewSrc = readUi('components/modals/BotModalAvatarPreview.svelte');
    expect(plushCss).toMatch(/@media\s*\(max-width:\s*760px\)\s*\{[\s\S]*?\.bf-bm-split\s*\{[^}]*flex-direction:\s*column;/s);
    expect(plushCss).toContain("html[data-shell-mode='phone_portrait'] .bf-bm-split");
    expect(previewSrc).not.toContain('都在右侧调整');

    // BF-987: UsageBreakdownSection 7-col table converts to stacked mobile cards on <=760px / .ph-subpage / phone_portrait
    const ubSrc = readUi('components/settings/usage/UsageBreakdownSection.svelte');
    expect(ubSrc).toMatch(/@media\s*\(max-width:\s*760px\)\s*\{[\s\S]*?\.bf-ub-tbl-wrap\s*\{[^}]*overflow-x:\s*hidden;/s);
    expect(ubSrc).toMatch(/@media\s*\(max-width:\s*760px\)\s*\{[\s\S]*?\.bf-ub-tbl\s+tr\s*\{[^}]*grid-template-columns:\s*repeat\(2,\s*minmax\(0,\s*1fr\)\);/s);
    expect(ubSrc).toContain(":global(.ph-subpage) .bf-ub-tbl-wrap");
    const ubView = render(UsageBreakdownSection, {
      byVendor: [],
      turns: [],
      totalTurns: 5,
      dailyBuckets: [
        { date: '2026-12-29', turns: 5, inputTokens: 1000, outputTokens: 500, cacheReadTokens: 3000, cacheCreationTokens: 0, reasoningTokens: 0, costUsd: 0.0123 },
      ],
    });
    await tick();
    const dailyRow = screen.getByTestId('usage-daily-row-2026-12-29');
    expect(dailyRow.querySelectorAll('td[data-label]')).toHaveLength(7);
    ubView.unmount();

    // BF-988 Part A: VoiceAsrSettingsCard master toggle reflects nativeActive=true & toggles off cleanly
    resetNativeAsrProbeCache();
    prefsStore.setVoiceNativeAsrEnabled(true);
    window.bfHost = {
      hostPlatform: 'harmonyos',
      asrProbe: vi.fn(async () => ({
        supported: true,
        engine: 'harmony_core_speech' as const,
        platform: 'harmonyos' as const,
        supportsStreamingPartial: true,
        supportsOffline: true,
      })),
    };
    const asrView = render(VoiceAsrSettingsCard);
    await waitFor(() => {
      expect(screen.getByTestId('settings-asr-native-active-badge')).toBeTruthy();
      expect((screen.getByTestId('settings-asr-enabled-toggle') as HTMLInputElement).checked).toBe(true);
    });
    await fireEvent.click(screen.getByTestId('settings-asr-enabled-toggle'));
    await waitFor(() => {
      expect(prefsStore.voiceNativeAsrEnabled).toBe(false);
      expect((screen.getByTestId('settings-asr-enabled-toggle') as HTMLInputElement).checked).toBe(false);
    });
    asrView.unmount();
    prefsStore.setVoiceNativeAsrEnabled(true);
    resetNativeAsrProbeCache();

    // BF-988 Part B: PrefsSettingsPane hides desktop-only zoom & keyboard shortcuts on mobile/control-only hosts
    mockHostBridge({ isControlOnly: true, hostPlatform: 'harmonyos', formFactor: 'phone' });
    setViewport(390, 844);
    const prefsMob = render(PrefsSettingsPane);
    await tick();
    expect(screen.queryByTestId('settings-zoom')).toBeNull();
    expect(screen.queryByTestId('prefs-shortcuts-fold')).toBeNull();
    prefsMob.unmount();

    // Desktop retains zoom & keyboard shortcuts
    mockHostBridge(null);
    delete document.documentElement.dataset.shellMode;
    Object.defineProperty(window, 'innerWidth', { configurable: true, writable: true, value: 1440 });
    const prefsDesk = render(PrefsSettingsPane);
    await tick();
    expect(screen.getByTestId('settings-zoom')).toBeTruthy();
    expect(screen.getByTestId('prefs-shortcuts-fold')).toBeTruthy();
    prefsDesk.unmount();
  });

  it('P0 BF-992: Class-wide flex-shrink crush uproot across .ph-scroll, CompactLibraryTab, Approvals, Tools, Vault, BotModel, Settings, Usage & Plugins', () => {
    const shellCss = readUi('shells/compact/compact_shell.css');
    const libSrc = readUi('shells/compact/CompactLibraryTab.svelte');
    const devSrc = readUi('shells/compact/CompactDevicesTab.svelte');
    const masterSrc = readUi('shells/compact/CompactMasterStage.svelte');
    const acCss = readUi('components/workbench/tasks/approvals_center_pane.css');
    const toolsCss = readUi('components/workbench/tools/tools_shared.css');
    const vaultCss = readUi('components/settings/settings/vault_settings_pane.css');
    const bmCss = readUi('components/settings/settings/bot_model_table.css');
    const stCss = readUi('components/settings/settings/settings_shared.css');
    const usageCss = readUi('components/settings/usage/usage_pane.css');
    const pfCss = readUi('components/settings/plugins/plugin_frame_pane.css');

    // Global portrait scroll column shield
    expect(shellCss).toMatch(/\.ph-scroll\s*>\s*\*\s*\{[^}]*flex-shrink:\s*0;/s);

    // CompactLibraryTab P0 filter-chip & list-card flex-crush guards
    expect(libSrc).toMatch(/\.ph-lib-head\s*\{[^}]*flex-shrink:\s*0;/s);
    expect(libSrc).toMatch(/\.ph-lib-chips\s*\{[^}]*flex-shrink:\s*0;[^}]*min-height:\s*34px;/s);
    expect(libSrc).toMatch(/\.ph-lib-list\s*\{[^}]*flex-shrink:\s*0;/s);

    // CompactDevicesTab & CompactMasterStage direct scroll children
    expect(devSrc).toMatch(/\.ph-dev-head\s*\{[^}]*flex-shrink:\s*0;/s);
    expect(devSrc).toMatch(/\.ph-dev-grid\s*\{[^}]*flex-shrink:\s*0;/s);
    expect(masterSrc).toMatch(/\.ph-summary-pill\s*\{[^}]*flex-shrink:\s*0;/s);
    expect(masterSrc).toMatch(/\.ph-proj-list\s*\{[^}]*flex-shrink:\s*0;/s);

    // Approvals, Tools, Vault, BotModel, Settings, Usage & Plugins vertical flex guards
    expect(acCss).toMatch(/\.bf-ac-head\s*\{[^}]*flex-shrink:\s*0;/s);
    expect(acCss).toMatch(/\.bf-ac-tabs\s*\{[^}]*flex-shrink:\s*0;/s);
    expect(acCss).toMatch(/\.bf-ac-body\s*>\s*\*\s*\{[^}]*flex-shrink:\s*0;/s);
    expect(toolsCss).toMatch(/\.bf-tools-nav\s*\{[^}]*flex-shrink:\s*0;/s);
    expect(toolsCss).toMatch(/\.ph-subpage\s+\.bf-tools-side\s*\{[^}]*flex-shrink:\s*0;/s);
    expect(toolsCss).toMatch(/@media\s*\(max-width:\s*760px\)\s*\{[\s\S]*?\.bf-tools-nav\s*\{[^}]*flex-shrink:\s*0;/s);
    expect(vaultCss).toMatch(/\.bf-vsp\s*>\s*\*\s*\{[^}]*flex-shrink:\s*0;/s);
    expect(vaultCss).toMatch(/\.bf-vsp-table-wrap\s*\{[^}]*flex-shrink:\s*0;/s);
    expect(bmCss).toMatch(/\.bf-bm-proj\s*\{[^}]*flex-shrink:\s*0;/s);
    expect(stCss).toMatch(/\.bf-st-stack\s*>\s*\*\s*\{[^}]*flex-shrink:\s*0;/s);
    expect(usageCss).toMatch(/\.bf-usage\s*>\s*\*\s*\{[^}]*flex-shrink:\s*0;/s);
    expect(pfCss).toMatch(/\.bf-pf-csp-bar\s*\{[^}]*flex-shrink:\s*0;/s);
    expect(pfCss).toMatch(/\.bf-pf-cfg\s*\{[^}]*flex-shrink:\s*0;/s);
    expect(pfCss).toMatch(/\.bf-pf-cmd\s*\{[^}]*flex-shrink:\s*0;/s);

    // Zero CSS isolation regressions across all touched stylesheets
    const iso = assertTargetFilesZeroCssIssues(UI_SRC_ROOT, [
      'shells/compact/compact_shell.css',
      'shells/compact/CompactLibraryTab.svelte',
      'shells/compact/CompactDevicesTab.svelte',
      'shells/compact/CompactMasterStage.svelte',
      'components/workbench/tasks/approvals_center_pane.css',
      'components/workbench/tools/tools_shared.css',
      'components/settings/settings/vault_settings_pane.css',
      'components/settings/settings/bot_model_table.css',
      'components/settings/settings/settings_shared.css',
      'components/settings/usage/usage_pane.css',
      'components/settings/plugins/plugin_frame_pane.css',
    ]);
    expect(iso.collisionsInvolvingTargets).toEqual([]);
    expect(iso.globalInCssInTargets).toEqual([]);
    expect(iso.orphansInTargets).toEqual([]);
  });

  it('R2-B (P0 BF-997 + P1 BF-998 + P1 BF-999): App syncs html[data-shell-mode] live, hides mobile updater/companion, renders BotModelRow labels + default tier & filters CompactDevicesTab strictly to desktops', async () => {
    // 1) P0 BF-997: Real mounted App.svelte sets document.documentElement[data-shell-mode="phone_portrait"] WITHOUT manual mocking
    delete document.documentElement.dataset.shellMode;
    Object.defineProperty(window, 'innerWidth', { configurable: true, writable: true, value: 820 });
    Object.defineProperty(window, 'innerHeight', { configurable: true, writable: true, value: 1180 });
    window.bfHost = { isControlOnly: true, hostPlatform: 'ipad', formFactor: 'tablet' };
    const appView = render(App);
    await tick();
    expect(document.documentElement.getAttribute('data-shell-mode')).toBe('phone_portrait');
    appView.unmount();
    expect(document.documentElement.getAttribute('data-shell-mode')).toBeNull();

    // 2) P1 BF-998: Hide GitHub Releases & Check Update self-updater on mobile hosts (Drawer, Prefs, SettingsModal) + hide desktop companion in Prefs
    window.bfHost = { isControlOnly: true, hostPlatform: 'ios', formFactor: 'phone' };
    const drawerView = render(CompactLeftDrawer, {
      open: true,
      onClose: vi.fn(),
      onOpenSubpage: vi.fn(),
      onOpenPair: vi.fn(),
    });
    await tick();
    const verCard = screen.getByTestId('phone-drawer-version-card');
    expect(verCard.textContent).toContain('BotFlow v');
    expect(verCard.textContent).not.toContain('GitHub Releases');
    expect(verCard.querySelector('.ph-ver-btn')).toBeNull();
    drawerView.unmount();

    const prefsView = render(PrefsSettingsPane, { showVersionCard: true });
    await tick();
    expect(screen.queryByTestId('app-version-update-card')).toBeNull();
    expect(screen.queryByTestId('prefs-virtual-companion-row')).toBeNull();
    expect(screen.getByTestId('prefs-behavior-heading').textContent).toContain('输入与交互');
    prefsView.unmount();

    const modalView = render(SettingsModal, { open: true, initialSection: 'prefs' });
    await tick();
    expect(screen.queryByTestId('settings-check-update-btn')).toBeNull();
    expect(screen.queryByTestId('app-version-update-card')).toBeNull();
    modalView.unmount();
    delete window.bfHost;

    // 3) P1 BF-999(1): BotModelRow shows field labels (供应商/模型/推理档位/权限模式/工作设备) & renders disabled 默认 option when tierChoices is empty (DeepSeek)
    const rowView = render(BotModelRow, {
      bot: {
        id: 99,
        projId: 1,
        name: 'DeepSeekWorker',
        role: 'worker',
        vendor: 'deepseek',
        model: 'deepseek-chat',
        thinkingLevel: '',
        permMode: 'default',
        execDeviceId: 'dev-mac',
        hidden: false,
      } as never,
      meta: { id: 'deepseek', label: 'DeepSeek', models: ['deepseek-chat'], modelLabels: { 'deepseek-chat': 'DeepSeek Chat' }, tiers: [] } as never,
      baseModels: [{ baseId: 'deepseek-chat', label: 'DeepSeek Chat', defaultModelId: 'deepseek-chat', tiers: [], tierToModelId: {}, isSiblingMapped: false, modelIds: ['deepseek-chat'] }],
      vendorOptions: [{ id: 'deepseek', label: 'DeepSeek' }] as never,
      harnessNodes: [{ deviceId: 'dev-mac', name: 'MacMini', online: true } as never],
      switching: false,
      devLabel: (_id: string, node?: { name?: string }) => node?.name ?? 'MacMini',
      onUpdateBot: vi.fn(),
      onUpdatePerm: vi.fn(),
      onUpdateExecDevice: vi.fn(),
    });
    const labels = Array.from(rowView.container.querySelectorAll('.bf-bm-fld-lbl')).map((el) => el.textContent?.trim());
    expect(labels).toEqual(['供应商', '模型', '推理档位', '权限模式', '工作设备']);
    const tierSel = screen.getByTestId('bot-model-tier-99') as HTMLSelectElement;
    expect(tierSel.disabled).toBe(true);
    expect(tierSel.options).toHaveLength(1);
    expect(tierSel.options[0]?.textContent?.trim()).toBe('默认');
    rowView.unmount();

    // 4) P1 BF-999(2): CompactDevicesTab counts strictly desktop compute nodes & excludes/hides Remote CTA on mobile phones
    clusterStore.nodes = [
      {
        deviceId: 'dev-mac', name: 'MacMini', osLabel: 'macOS', deviceFormFactor: 'desktop',
        roleTier: ROLE_TIER.WORKSTATION, online: true, rttMs: 2, isLocal: false, isPrimary: true,
        remoteControlAllowed: true, canRunBot: true, harnessCaps: {},
      },
      {
        deviceId: 'dev-phone', name: 'PearlPhone', osLabel: 'iOS', deviceFormFactor: 'phone',
        roleTier: ROLE_TIER.PORTABLE_CTRL, online: true, rttMs: 8, isLocal: true, isPrimary: false,
        remoteControlAllowed: false, canRunBot: false, botCap: 'control_only', harnessCaps: {},
      },
    ];
    const devView = render(CompactDevicesTab, { onOpenRemoteDesk: vi.fn(), onOpenPairEnroll: vi.fn() });
    expect(screen.getByTestId('phone-devices-heading').textContent).toContain('(1)');
    expect(screen.getByTestId('phone-device-card-dev-mac')).toBeTruthy();
    expect(screen.queryByTestId('phone-device-card-dev-phone')).toBeNull();
    expect(screen.queryByTestId('phone-device-remote-dev-phone')).toBeNull();
    devView.unmount();

    // 5) P1 BF-999(3) + BF-1168: compact_chat.css caps .ph-ctrl-pill <=142px w/ ellipsis & unified ComposerTelemetryPill keeps flex-shrink:0 unclipped on 360dp phones
    const chatCss = readUi('shells/compact/compact_chat.css');
    const telCss = readUi('components/chat/composer_telemetry_pill.css');
    expect(chatCss).toMatch(/\.ph-controls-left\s*\{[^}]*flex:\s*1 1 auto;[^}]*min-width:\s*0;/s);
    expect(chatCss).toMatch(/\.ph-ctrl-pill\s*\{[^}]*max-width:\s*142px;[^}]*min-width:\s*0;[^}]*overflow:\s*hidden;[^}]*text-overflow:\s*ellipsis;/s);
    expect(chatCss).not.toContain('.ph-ctx-ring');
    expect(telCss).toMatch(/\.bf-cp-tel-wrap\s*\{[^}]*flex-shrink:\s*0;/s);
    expect(telCss).toMatch(/\.bf-cp-tel\s*\{[^}]*flex-shrink:\s*0;/s);
  });
});
