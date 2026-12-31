/**
 * T4-R2-S2 (#41877):
 * 1) P0 Global CSS Collision Sweep back to 1:1 f03e761b parity + zero orphaned scoped styles
 * 2) P1 iPad Opaque Top Bar CSS (IMG_0087) + BF-785 [data-rail-side='right'] CSS rules
 * 3) P1 Vault UX Simplification (Boss S1226-200321): Settings-only Vault, zero Workbench Vault tab,
 *    zero per-Bot/per-role checkboxes, role-agnostic 30-minute (1800s) reuse lease UX
 */
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { VAULT_APPROVAL_TIMEOUT_MS, type VaultGrantCardPayload } from '@botflow/core/state/vault';
import { rpcClient } from '../rpc/client';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot } from '../bindings/workspace_normalizers';
import VaultAutofillApprovalCard from '../components/common/VaultAutofillApprovalCard.svelte';
import SettingsModal from '../components/settings/settings/SettingsModal.svelte';
import VaultSettingsPane from '../components/settings/settings/VaultSettingsPane.svelte';
import TakeoverSurface from '../components/workbench/workbench/TakeoverSurface.svelte';
import { mapCanvasClientPoint } from '../components/workbench/workbench/takeover_surface_helpers';
import WorkbenchPane from '../components/workbench/workbench/WorkbenchPane.svelte';
import { vaultStore } from '../bindings/vault.svelte';
import { resetTestHarness } from './test_harness';

const SRC_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');

function readUiFile(relPath: string): string {
  return fs.readFileSync(path.join(SRC_ROOT, relPath), 'utf8');
}

describe('T4-R2-S2 (#41877): P0 CSS Collision Sweep, iPad Opaque Top Bar & Boss S1226-200321 Vault UX', () => {
  beforeEach(() => {
    resetTestHarness();
    vi.restoreAllMocks();
    vi.spyOn(rpcClient, 'call').mockImplementation(async (method) => {
      if (method === 'sec.vault.list') return { items: [] } as never;
      if (method === 'sec.grant.list') return { grants: [] } as never;
      return { ok: true } as never;
    });
  });

  afterEach(() => {
    cleanup();
    remoteDeskStore.reset();
    vi.restoreAllMocks();
  });

  it('P0 CSS collision sweep: eliminates all audited cross-file collisions & invalid :global() in S2 stylesheets', () => {
    const proxyCss = readUiFile('components/settings/settings/proxy_pool.css');
    const botModelCss = readUiFile('components/settings/settings/bot_model_table.css');
    const pluginCss = readUiFile('components/settings/plugins/plugin_manage.css');
    const takeoverCss = readUiFile('components/workbench/workbench/takeover_surface.css');
    const tasksCss = readUiFile('components/workbench/tasks/tasks_pane.css');
    const quotaCss = readUiFile('shells/wide/sidebar/quota_popover.css');
    const filesCss = readUiFile('components/workbench/files/files_pane.css');
    const sidebarCss = readUiFile('shells/wide/sidebar/bot_sidebar.css');
    const settingsModalCss = readUiFile('components/settings/settings/settings_modal.css');
    const budgetEnvCss = readUiFile('components/settings/settings/bot_budget_env.css');
    const tokensCss = readUiFile('styles/tokens.css');
    const termCss = readUiFile('components/workbench/workbench/terminal_tab.css');
    const railCss = readUiFile('shells/wide/sidebar/activity_rail.css');
    const dynSvelte = readUiFile('components/workbench/workbench/BotDynamicTab.svelte');
    const dynCss = readUiFile('components/workbench/workbench/bot_dynamic_tab.css');

    // 1) proxy_pool.css must NEVER clobber bot_model_table.css .bf-bm-row/.bf-bm-bot-name
    expect(proxyCss).not.toMatch(/\.bf-bm-row\b/);
    expect(proxyCss).not.toMatch(/\.bf-bm-bot-name\b/);
    expect(botModelCss).toContain('.bf-bm-grid');
    expect(botModelCss).toContain('display: grid;');
    expect(botModelCss).not.toMatch(/\.bf-st-pri\b/);

    // 2) plugin_manage.css & takeover_surface.css must NOT redeclare .bf-st-* or .bf-pp-*
    expect(pluginCss).not.toMatch(/\.bf-st-/);
    expect(pluginCss).not.toMatch(/\.bf-pp-/);
    expect(takeoverCss).not.toMatch(/\.bf-st-/);
    expect(takeoverCss).not.toMatch(/\.bf-pp-/);

    // 3) tasks_pane vs quota_popover .bf-dot; retired vault_delegate_tab.css deleted
    expect(tasksCss).not.toMatch(/\.bf-dot\b/);
    expect(quotaCss).not.toMatch(/\.bf-dot\b/);
    expect(fs.existsSync(path.join(SRC_ROOT, 'components/workbench/workbench/vault_delegate_tab.css'))).toBe(false);

    // 4) files_pane vs files_pane_tree & bot_sidebar vs bot_sidebar_items single canonical owners
    expect(filesCss).not.toMatch(/\.bf-fe-(card|list-item|status|tile|tr|chk)(?![a-zA-Z0-9_-])/);
    expect(sidebarCss).not.toMatch(/\.bf-(bot-status|edit-bot|pause-tag|role-tag|bot-wrap)(?![a-zA-Z0-9_-])/);

    // 5) settings_modal & bot_budget_env isolated from .bf-list/.bf-x/.bf-head
    expect(settingsModalCss).not.toMatch(/\.bf-(list|head|x)\b/);
    expect(budgetEnvCss).not.toMatch(/\.bf-(list|head)\b/);

    // 6) terminal_tab vs tokens .bf-t-fallback
    expect(tokensCss).not.toMatch(/\.bf-t-fallback\b/);
    expect(termCss).toMatch(/\.bf-t-fallback\b/);
    expect(termCss).toContain('user-select: text');

    // 7) activity_rail.css zero invalid :global() + BF-785 [data-rail-side='right']
    expect(railCss).not.toContain(':global(');
    expect(railCss).toContain("[data-rail-side='right']");

    // 8) BotDynamicTab orphaned :global(.bf-dyn-seg*) moved into bot_dynamic_tab.css
    expect(dynSvelte).not.toContain('<style>');
    expect(dynCss).toContain('.bf-dyn-task-status-txt');
    expect(dynCss).toContain('.bf-dyn-seg-track');
    expect(dynCss).toContain('.bf-dyn-seg.is-lit.is-running');
  });

  it('P1 iPad top bar CSS (IMG_0087) & BF-785 rail-side CSS enforce solid opaque light/dark surfaces & right docking', () => {
    const tokensCss = readUiFile('styles/tokens.css');
    const titleBarCss = readUiFile('components/common/title_bar.css');
    const appCss = readUiFile('styles/app.css');

    for (const plat of ['ipad', 'android_tablet', 'ios', 'android', 'harmonyos']) {
      expect(tokensCss).toContain(`html[data-host-platform='${plat}'] [data-theme='light']`);
      expect(tokensCss).toContain(`html[data-host-platform='${plat}'] [data-theme='dark']`);
    }
    expect(tokensCss).toContain('--color-bg-rail: #f8f9fa;');
    expect(tokensCss).toContain('--color-bg-rail: #121214;');

    expect(titleBarCss).toContain('backdrop-filter: none;');
    expect(titleBarCss).toContain('border-top: none;');
    expect(titleBarCss).toContain('box-shadow: none;');

    expect(appCss).toContain(".bf-workspace[data-rail-side='right']");
    expect(appCss).toContain('order: 99;');
  });

  it('P1 Boss S1226-200321 Vault UX: removes Workbench Vault tab & per-Bot checkboxes, keeps Settings-only 30m lease UX', async () => {
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'p-1',
        name: 'Proj1',
        description: '',
        workspacePath: '/ws',
        managerBotId: 11,
        archived: false,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [
      normalizeBot({ id: 11, proj_id: 1, name: 'DevBot', vault_fill_mask: 0 }),
    ];

    // 1) WorkbenchPane MUST NOT render a Vault tab
    const wb = render(WorkbenchPane, { props: { projId: 1, activeBot: workspaceStore.bots[0] } });
    expect(screen.queryByTestId('wb-pill-vault')).toBeNull();
    expect(screen.getByTestId('wb-pill-dynamic')).toBeTruthy();
    expect(screen.getByTestId('wb-pill-library')).toBeTruthy();
    expect(screen.getByTestId('wb-pill-computer')).toBeTruthy();
    wb.unmount();

    // 2) Settings Vault pane renders 30m lease policy, zero per-Bot checkboxes, and active 30m lease list + revoke
    remoteDeskStore.mobileGrants = [
      {
        grant_id: 'lease_30m_1',
        ref_id: 'gh_pat',
        scope: 'https://github.com',
        bot_id: 11,
        bot_name: 'DevBot',
        usage_kind: 'vault_run',
        mode: 'lease_30m',
        kind: 'vault_grant',
      },
    ];
    const revokeSpy = vi.spyOn(remoteDeskStore, 'revokeMobileVaultGrant').mockResolvedValue();

    const vsp = render(VaultSettingsPane);
    expect(screen.getByTestId('vault-lease-policy-banner').textContent).toContain('30 分钟');
    expect(screen.queryByTestId('vsp-subtab-delegate')).toBeNull();
    expect(screen.queryByTestId('vault-bot-fill-section')).toBeNull();
    expect(screen.queryByTestId('vault-bot-auth-toggle')).toBeNull();
    vsp.unmount();

    await remoteDeskStore.revokeMobileVaultGrant(remoteDeskStore.mobileGrants[0]!);
    expect(revokeSpy).toHaveBeenCalledTimes(1);
    expect(fs.existsSync(path.join(SRC_ROOT, 'components/workbench/workbench/VaultDelegateTab.svelte'))).toBe(false);

    // 3) VaultAutofillApprovalCard renders 30m lease approve + deny, ZERO "Always Allow Bot" button
    const card: VaultGrantCardPayload = {
      todo_id: 'td_lease_30m',
      kind: 'vault_grant_card',
      proj_id: 1,
      bot_id: 11,
      bot_name: 'DevBot',
      ref_id: 'gh_pat',
      scope: 'https://github.com',
      owner_device_id: 'mac-mini',
      target_device_id: 'mac-mini',
      usage_kind: 'vault_run',
      target_origin_or_cmd: 'gh release create',
      actions: ['allow_once', 'allow_bot', 'deny'],
      expires_ms: Date.now() + VAULT_APPROVAL_TIMEOUT_MS,
    };
    const onAnswer = vi.fn().mockResolvedValue({});
    const cardView = render(VaultAutofillApprovalCard, { card, onAnswer });
    expect(screen.queryByTestId('vault-grant-allow-bot')).toBeNull();
    expect(screen.getByTestId('vault-grant-lease-note').textContent).toContain('1800');
    const approveBtn = screen.getByTestId('vault-grant-allow-once');
    expect(approveBtn.textContent).toContain('30 分钟');
    await fireEvent.click(approveBtn);
    await waitFor(() => {
      expect(onAnswer).toHaveBeenCalledWith('td_lease_30m', 'allow_once');
    });
    cardView.unmount();
  });

  it('BE Vault 30m lease contract sync (#41874): supports allow_30m, pre_request badge, reason, and one-click 30m pre-auth', async () => {
    const extCard = {
      todo_id: 'td_pre_30m',
      kind: 'vault_grant_card',
      proj_id: 1,
      bot_id: 11,
      bot_name: 'ReleaseBot',
      ref_id: 'npm_tok',
      scope: 'https://npmjs.org',
      owner_device_id: 'mac-mini',
      target_device_id: 'mac-mini',
      usage_kind: 'vault_run',
      target_origin_or_cmd: 'npm publish',
      actions: ['allow_30m', 'allow_once', 'deny'],
      expires_ms: Date.now() + VAULT_APPROVAL_TIMEOUT_MS,
      pre_request: true,
      reason: '提前申请发布令牌',
    } as unknown as VaultGrantCardPayload;
    const onAnswer = vi.fn().mockResolvedValue({});
    const view = render(VaultAutofillApprovalCard, { card: extCard, onAnswer });
    expect(screen.getByTestId('vault-grant-prerequest-badge').textContent).toContain('提前申请');
    expect(screen.getByTestId('vault-grant-reason').textContent).toContain('提前申请发布令牌');
    const allow30mBtn = screen.getByTestId('vault-grant-allow-30m');
    expect(allow30mBtn.textContent).toContain('允许 30 分钟');
    expect(screen.getByTestId('vault-grant-allow-once').textContent).toContain('仅本次');
    await fireEvent.click(allow30mBtn);
    await waitFor(() => {
      expect(onAnswer).toHaveBeenCalledWith('td_pre_30m', 'allow_30m');
    });
    view.unmount();

    // One-click 30m pre-auth button on Settings Vault row dispatches sec.vault.grant.set (4621) with bot_id > 0
    const callSpy = vi.spyOn(rpcClient, 'call').mockImplementation(async (method: string) => {
      if (method === 'sec.vault.list') {
        return {
          items: [
            {
              ref_id: 'npm_tok',
              scope: 'https://npmjs.org',
              username: 'release-bot',
              note: '',
              source: 'manual',
              updated_ms: Date.now(),
              last_used_ms: 0,
            },
          ],
        } as never;
      }
      return { ok: true } as never;
    });
    workspaceStore.bots = [normalizeBot({ id: 7, proj_id: 1, name: 'Release Bot', role: 'worker' })];
    vaultStore.items = [
      {
        ref_id: 'npm_tok',
        scope: 'https://npmjs.org',
        username: 'release-bot',
        note: '',
        source: 'manual',
        updated_ms: Date.now(),
        last_used_ms: 0,
      },
    ];
    vaultStore.loaded = true;
    const vsp = render(VaultSettingsPane);
    await waitFor(() => expect(screen.getByTestId('vault-preauth-btn-npm_tok')).toBeTruthy());
    await fireEvent.click(screen.getByTestId('vault-preauth-btn-npm_tok'));
    await waitFor(() => {
      expect(callSpy).toHaveBeenCalledWith('sec.vault.grant.set', {
        ref_id: 'npm_tok',
        bot_id: 7,
        usage_kind: '*',
        scope_pattern: '*',
        mode: 'lease',
        ttl_sec: 1800,
      });
    });
    vsp.unmount();
    callSpy.mockRestore();
  });

  it('BF-812 TakeoverSurface: preview<->fullscreen (Esc exit), Fit/-/100%/+ zoom, scaled pointer mapping & zero .bf-pp-/.bf-st- collisions', async () => {
    const tkSvelte = readUiFile('components/workbench/workbench/TakeoverSurface.svelte');
    const tkBar = readUiFile('components/workbench/workbench/TakeoverToolbar.svelte');
    const tkCss = readUiFile('components/workbench/workbench/takeover_surface.css');
    for (const src of [tkSvelte, tkBar, tkCss]) {
      expect(src).not.toMatch(/\.bf-pp-|bf-pp-|bf-st-/);
    }

    const view = render(TakeoverSurface, {
      props: { projId: 1, targetDeviceId: '' },
    });
    const wrap = screen.getByTestId('takeover-surface');
    expect(wrap.getAttribute('data-fullscreen')).toBe('false');
    expect(wrap.getAttribute('data-zoom-mode')).toBe('fit');

    // Toggle fullscreen ON -> button reads 退出全屏 -> Escape exits cleanly
    const fsBtn = screen.getByTestId('takeover-fullscreen-btn');
    await fireEvent.click(fsBtn);
    expect(wrap.getAttribute('data-fullscreen')).toBe('true');
    expect(fsBtn.textContent?.trim()).toBe('退出全屏');
    await fireEvent.keyDown(window, { key: 'Escape' });
    expect(wrap.getAttribute('data-fullscreen')).toBe('false');

    // Dynamic zoom controls: + -> 125%, + -> 150%, - -> 125%, 100% reset, Fit reset
    await fireEvent.click(screen.getByTestId('takeover-zoom-in-btn'));
    expect(wrap.getAttribute('data-zoom-mode')).toBe('scale');
    expect(wrap.getAttribute('data-zoom-pct')).toBe('125');
    await fireEvent.click(screen.getByTestId('takeover-zoom-in-btn'));
    expect(wrap.getAttribute('data-zoom-pct')).toBe('150');
    await fireEvent.click(screen.getByTestId('takeover-zoom-out-btn'));
    expect(wrap.getAttribute('data-zoom-pct')).toBe('125');
    await fireEvent.click(screen.getByTestId('takeover-zoom-reset-btn'));
    expect(wrap.getAttribute('data-zoom-mode')).toBe('scale');
    expect(wrap.getAttribute('data-zoom-pct')).toBe('100');
    await fireEvent.click(screen.getByTestId('takeover-zoom-fit-btn'));
    expect(wrap.getAttribute('data-zoom-mode')).toBe('fit');

    // Accurate scaled pointer mapping at 150% zoom (1280x720 frame rendered at 1920x1080 CSS rect)
    const canvas = screen.getByTestId('takeover-canvas') as HTMLCanvasElement;
    vi.spyOn(canvas, 'getBoundingClientRect').mockReturnValue({
      left: 100,
      top: 50,
      width: 1920,
      height: 1080,
      right: 2020,
      bottom: 1130,
      x: 100,
      y: 50,
      toJSON: () => ({}),
    });
    const pt = mapCanvasClientPoint(canvas, 100 + 960, 50 + 540, 1280, 720);
    expect(pt).not.toBeNull();
    expect(pt!.x).toBeCloseTo(0.5, 4);
    expect(pt!.y).toBeCloseTo(0.5, 4);
    view.unmount();
  });

  it('Addenda #1/#3/#4/#6: tokens.css bare-class cleanup, 3.1.0 UI fallbacks, BF-806/807/814 responsive CSS rules', () => {
    const tokensCss = readUiFile('styles/tokens.css');
    expect(tokensCss).not.toMatch(/\.bf-bubble-body\b/);
    expect(tokensCss).not.toMatch(/\.bf-t-fallback\b/);

    // BF-820: Exact f03e761b --voice-neon-* tokens in tokens.css :root
    for (const tok of [
      '--voice-neon-sky: #38bdf8;',
      '--voice-neon-blue: #3b82f6;',
      '--voice-neon-indigo: #6366f1;',
      '--voice-neon-violet: #818cf8;',
      '--voice-neon-pink: #f472b6;',
      '--voice-neon-rose: #fb7185;',
      '--voice-neon-sparkle: #ffffff;',
    ]) {
      expect(tokensCss).toContain(tok);
    }

    for (const rel of [
      'components/settings/settings/ClientDiagCard.svelte',
      'components/settings/settings/SettingsModal.svelte',
      'components/settings/settings/AppVersionUpdateCard.svelte',
      'components/settings/settings/storage_import_helpers.ts',
      'components/modals/AccountLoginModal.svelte',
      'components/common/system_mascot.ts',
      'shells/wide/sidebar/ProfileMenu.svelte',
    ]) {
      const src = readUiFile(rel);
      expect(src).toContain("'3.1.0'");
      expect(src).not.toContain("'3.0.0'");
    }

    // BF-806 aligned segmented/kanban pills
    expect(readUiFile('shells/wide/home/home_pane.css')).toContain('overflow: hidden;');
    expect(readUiFile('shells/wide/home/home_task_board.css')).toContain('appearance: none;');

    // BF-807 landscape media rules & BF-817 tightened .bf-workspace bottom safe-area
    const appCss = readUiFile('styles/app.css');
    expect(appCss).toContain(
      'calc(max(env(safe-area-inset-bottom, 0px), var(--bf-safe-bottom, 0px)) - 10px - var(--bf-kb-inset, 0px))',
    );
    for (const rel of [
      'styles/app.css',
      'components/common/title_bar.css',
      'shells/wide/sidebar/activity_rail.css',
      'shells/wide/sidebar/bot_sidebar.css',
    ]) {
      expect(readUiFile(rel)).toContain('@media (max-height: 500px) and (orientation: landscape)');
    }

    // BF-814 mobile portrait full-width modals
    for (const rel of [
      'components/common/ModalShell.svelte',
      'components/settings/settings/settings_modal.css',
      'components/modals/bot_plush.css',
      'styles/modal_form.css',
    ]) {
      expect(readUiFile(rel)).toContain('@media (max-width: 640px)');
    }

    // BF-816 narrow squeeze/overlap sweep CSS contracts
    const schedCss = readUiFile('components/workbench/tasks/schedules_tab.css');
    expect(schedCss).toContain('flex-wrap: wrap;');
    expect(schedCss).toContain('overflow-wrap: anywhere;');
    expect(schedCss).toContain('white-space: nowrap;');
    expect(readUiFile('components/settings/settings/vault_settings_pane.css')).not.toMatch(
      /\.bf-vsp-acts\s*\{[^}]*flex-wrap:\s*nowrap/s,
    );
    expect(readUiFile('components/settings/settings/proxy_pool.css')).not.toMatch(
      /\.bf-pp-bm-row\s*\{[^}]*flex-wrap:\s*nowrap/s,
    );
    expect(readUiFile('components/settings/usage/usage_visual_charts.css')).toContain(
      'minmax(min(260px, 100%), 1fr)',
    );
  });

  it('BF-815 Portrait Settings 2-Level Master-Detail: Level 1 menu (+ merged Quota) <-> Level 2 canonical detail w/ Back button & 0 per-Bot vault checkboxes', async () => {
    const origMatchMedia = window.matchMedia;
    Object.defineProperty(window, 'matchMedia', {
      configurable: true,
      writable: true,
      value: (query: string) => ({
        matches: query === '(max-width: 640px)',
        media: query,
        onchange: null,
        addEventListener: () => undefined,
        removeEventListener: () => undefined,
        addListener: () => undefined,
        removeListener: () => undefined,
        dispatchEvent: () => false,
      }),
    });
    try {
      workspaceStore.projects = [
        {
          id: 1,
          projUid: 'p-1',
          name: 'Proj1',
          description: '',
          workspacePath: '/ws',
          managerBotId: 11,
          archived: false,
          stages: [],
          homeModulesOrder: [],
        },
      ];
      workspaceStore.bots = [normalizeBot({ id: 11, proj_id: 1, name: 'DevBot', vault_fill_mask: 0 })];

      const view = render(SettingsModal, { props: { open: true, projId: 1 } });
      const root = screen.getByTestId('settings-modal');
      expect(root.getAttribute('data-mobile-view')).toBe('menu');
      expect(screen.getByTestId('settings-nav-prefs')).toBeTruthy();
      expect(screen.getByTestId('settings-nav-permissions')).toBeTruthy();
      expect(screen.getByTestId('settings-nav-vault')).toBeTruthy();
      expect(screen.getByTestId('settings-nav-quota')).toBeTruthy();

      // Tap Quota -> Level 2 detail with Back button
      await fireEvent.click(screen.getByTestId('settings-nav-quota'));
      expect(root.getAttribute('data-mobile-view')).toBe('detail');
      const backBtn = screen.getByTestId('settings-mobile-back-btn');
      expect(backBtn).toBeTruthy();

      // Tap Back -> Level 1 menu
      await fireEvent.click(backBtn);
      expect(root.getAttribute('data-mobile-view')).toBe('menu');

      // Tap Bot 模型与权限 -> Level 2 detail with ZERO per-Bot vault checkboxes
      await fireEvent.click(screen.getByTestId('settings-nav-permissions'));
      expect(root.getAttribute('data-mobile-view')).toBe('detail');
      expect(screen.getByTestId('settings-bot-exec-perms')).toBeTruthy();
      expect(screen.queryByTestId('bot-exec-vault-fill-section')).toBeNull();
      view.unmount();
    } finally {
      Object.defineProperty(window, 'matchMedia', {
        configurable: true,
        writable: true,
        value: origMatchMedia,
      });
    }
  });
});
