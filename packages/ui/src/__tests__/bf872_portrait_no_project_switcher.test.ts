import fs from 'node:fs';
import path from 'node:path';
import { createRawSnippet, tick } from 'svelte';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { connStore } from '../bindings/conn.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import CompactShell from '../shells/compact/CompactShell.svelte';
import CompactTopBar from '../shells/compact/CompactTopBar.svelte';
import { DEFAULT_PHONE_METRICS } from '../shells/compact/compact_types';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function seedFixture(): void {
  resetTestHarness();
  workspaceStore.projects = [
    normalizeProject({ id: 1, name: 'AlphaProj', work_dir: '/tmp/alpha', manager_bot_id: 10 }),
    normalizeProject({ id: 2, name: 'BetaProj', work_dir: '/tmp/beta', manager_bot_id: 20 }),
  ];
  workspaceStore.bots = [
    normalizeBot({ id: 10, proj_id: 1, name: 'DirectorA', vendor: 'agy', is_manager: true }),
    normalizeBot({ id: 20, proj_id: 2, name: 'DirectorB', vendor: 'agy', is_manager: true }),
  ];
  connStore.status = 'connected';
  routerStore.projId = 1;
  routerStore.convId = 0;
  routerStore.activePane = 'home';
}

describe('BF-872 (Boss S1228-032302): Delete Portrait Project Switcher & Clean CompactTopBar', () => {
  beforeEach(() => {
    seedFixture();
    mockRpcTransport(async () => ({ ok: true, result: { items: [] } }));
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
    mockRpcTransport(null);
  });

  it('renders clean .ph-topbar-lead (circular drawer menu + static page title, 0 switcher/dot/chevron) and conditional Bell/Add actions', async () => {
    const onOpenDrawer = vi.fn();
    const onTapBell = vi.fn();
    const onTapRightAction = vi.fn();

    const view = render(CompactTopBar, {
      props: {
        title: '首页',
        pendingBellCount: 2,
        onOpenDrawer,
        onTapBell,
        onTapRightAction,
      },
    });
    await tick();

    expect(screen.queryByTestId('phone-project-switcher-btn')).toBeNull();
    expect(screen.queryByTestId('phone-topbar-pill')).toBeNull();
    expect(screen.getByTestId('phone-topbar-lead')).toBeTruthy();

    const titleEl = screen.getByTestId('phone-topbar-title');
    expect(titleEl.tagName).toBe('SPAN');
    expect(titleEl.textContent?.trim()).toBe('首页');
    expect(view.container.querySelector('.ph-dot')).toBeNull();

    await fireEvent.click(screen.getByTestId('phone-drawer-open-btn'));
    expect(onOpenDrawer).toHaveBeenCalledTimes(1);

    await fireEvent.click(screen.getByTestId('phone-topbar-bell-btn'));
    expect(onTapBell).toHaveBeenCalledTimes(1);

    await fireEvent.click(screen.getByTestId('phone-topbar-add-btn'));
    expect(onTapRightAction).toHaveBeenCalledTimes(1);

    // Omitting onTapBell / onTapRightAction hides both right-side action buttons cleanly
    await view.rerender({ title: '审批', onOpenDrawer, onTapBell: undefined, onTapRightAction: undefined });
    await tick();
    expect(screen.queryByTestId('phone-topbar-bell-btn')).toBeNull();
    expect(screen.queryByTestId('phone-topbar-add-btn')).toBeNull();
    expect(screen.getByTestId('phone-topbar-title').textContent?.trim()).toBe('审批');
    view.unmount();
  });

  it('shows static Chinese tab titles & zero project switcher across master/approvals/library/devices, omits Bell on approvals & Add on non-master, and removes mascot project button', async () => {
    const onCreateProject = vi.fn();
    const view = render(CompactShell, {
      props: { metrics: DEFAULT_PHONE_METRICS, initialTab: 'master', onCreateProject },
    });
    await tick();

    // Master tab: title='首页', Bell + Add visible, 0 project switcher
    expect(screen.getByTestId('phone-topbar-title').textContent?.trim()).toBe('首页');
    expect(screen.queryByTestId('phone-project-switcher-btn')).toBeNull();
    expect(screen.getByTestId('phone-topbar-bell-btn')).toBeTruthy();
    expect(screen.getByTestId('phone-topbar-add-btn')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('phone-topbar-add-btn'));
    expect(onCreateProject).toHaveBeenCalledTimes(1);

    // BF-933: 0 mascot quick card / 0 phone-mascot-quick-projects button anywhere
    expect(screen.queryByTestId('phone-mascot-quick-card')).toBeNull();
    expect(screen.queryByTestId('phone-mascot-quick-projects')).toBeNull();

    // Approvals tab: title='审批', 0 Bell, 0 Add, 0 switcher
    await fireEvent.click(screen.getByTestId('phone-nav-approvals'));
    await tick();
    expect(screen.getByTestId('phone-topbar-title').textContent?.trim()).toBe('审批');
    expect(screen.queryByTestId('phone-project-switcher-btn')).toBeNull();
    expect(screen.queryByTestId('phone-topbar-bell-btn')).toBeNull();
    expect(screen.queryByTestId('phone-topbar-add-btn')).toBeNull();

    // Library tab: title='资料', Bell visible, 0 Add, 0 switcher
    await fireEvent.click(screen.getByTestId('phone-nav-library'));
    await tick();
    expect(screen.getByTestId('phone-topbar-title').textContent?.trim()).toBe('资料');
    expect(screen.queryByTestId('phone-project-switcher-btn')).toBeNull();
    expect(screen.getByTestId('phone-topbar-bell-btn')).toBeTruthy();
    expect(screen.queryByTestId('phone-topbar-add-btn')).toBeNull();

    // Devices tab: title='设备', Bell visible, 0 Add, 0 switcher
    await fireEvent.click(screen.getByTestId('phone-nav-devices'));
    await tick();
    expect(screen.getByTestId('phone-topbar-title').textContent?.trim()).toBe('设备');
    expect(screen.queryByTestId('phone-project-switcher-btn')).toBeNull();
    expect(screen.getByTestId('phone-topbar-bell-btn')).toBeTruthy();
    expect(screen.queryByTestId('phone-topbar-add-btn')).toBeNull();

    // Tapping Bell navigates to Approvals
    await fireEvent.click(screen.getByTestId('phone-topbar-bell-btn'));
    await tick();
    expect(screen.getByTestId('phone-topbar-title').textContent?.trim()).toBe('审批');

    view.unmount();
  });

  it('mounts approvalsSlot and default ApprovalsCenterPane directly inside .ph-stage (0 double .ph-scroll wrapper, 0 CompactApprovalsTab)', async () => {
    const approvalsSlot = createRawSnippet(() => ({
      render: () => '<section data-testid="mock-wide-approvals-pane">WideApprovals</section>',
    }));

    const withSlot = render(CompactShell, {
      props: { metrics: DEFAULT_PHONE_METRICS, initialTab: 'approvals', approvalsSlot },
    });
    await tick();
    const slotPane = screen.getByTestId('mock-wide-approvals-pane');
    expect(slotPane.parentElement?.classList.contains('ph-stage')).toBe(true);
    expect(slotPane.closest('.ph-scroll')).toBeNull();
    withSlot.unmount();

    const directDefault = render(CompactShell, {
      props: { metrics: DEFAULT_PHONE_METRICS, initialTab: 'approvals' },
    });
    await tick();
    const defaultPane = screen.getByTestId('approvals-center-pane');
    expect(defaultPane.classList.contains('is-portrait')).toBe(true);
    expect(defaultPane.parentElement?.classList.contains('ph-stage')).toBe(true);
    expect(defaultPane.closest('.ph-scroll')).toBeNull();
    directDefault.unmount();
  });

  it('enforces static dead-code deletion, line caps, zero hardcoded z-index, and BF-840 token preservation', () => {
    const uiSrc = path.resolve(__dirname, '..');
    const topBarSrc = fs.readFileSync(path.join(uiSrc, 'shells/compact/CompactTopBar.svelte'), 'utf8');
    const shellSrc = fs.readFileSync(path.join(uiSrc, 'shells/compact/CompactShell.svelte'), 'utf8');
    const chromeCss = fs.readFileSync(path.join(uiSrc, 'shells/compact/compact_chrome.css'), 'utf8');
    const shellCss = fs.readFileSync(path.join(uiSrc, 'shells/compact/compact_shell.css'), 'utf8');

    expect(topBarSrc).not.toContain('phone-project-switcher-btn');
    expect(topBarSrc).not.toContain('onTapProjectSwitcher');
    expect(topBarSrc).not.toContain('chevron-down');
    expect(topBarSrc).not.toContain('ph-topbar-pill');
    expect(topBarSrc).not.toContain('ph-topbar-divider');
    expect(topBarSrc).not.toContain('ph-topbar-proj-btn');
    expect(topBarSrc).not.toContain('切换当前项目');

    expect(shellSrc.split('\n').length).toBeLessThanOrEqual(400);
    expect(shellSrc).not.toContain('projectPickerOpen');
    expect(shellSrc).not.toContain('ph-picker-card');
    expect(shellSrc).not.toContain('phone-mascot-quick-projects');
    expect(shellSrc).not.toContain('onTapProjectSwitcher');
    expect(shellSrc).toContain('onSwipeProject={swipeProject}');

    expect(chromeCss.split('\n').length).toBeLessThanOrEqual(400);
    expect(chromeCss).not.toContain('.ph-topbar-pill');
    expect(chromeCss).not.toContain('.ph-topbar-divider');
    expect(chromeCss).not.toContain('.ph-topbar-proj-btn');
    expect(chromeCss).not.toContain('.ph-topbar-proj-name');
    expect(chromeCss).not.toContain('.ph-topbar-menu-btn');
    expect(chromeCss).toContain('.ph-topbar-lead');
    expect(chromeCss).toContain('.ph-topbar-page-title');
    expect(chromeCss).toContain('height: var(--ph-topbar-pill-h, 36px);');
    expect(chromeCss).toContain('font-size: var(--ph-topbar-proj-fs, 13.5px);');
    expect(chromeCss).not.toMatch(/\bz-index\s*:\s*-?\d+/);

    expect(shellCss.split('\n').length).toBeLessThanOrEqual(285);
    expect(shellCss).not.toContain('.ph-picker-card');
    expect(shellCss).not.toContain('.ph-picker-row');
    expect(shellCss).not.toContain('.ph-botspace-');
    expect(shellCss).not.toContain('.ph-drawer-acct-bar');
    expect(shellCss).not.toMatch(/\bz-index\s*:\s*-?\d+/);
    expect(shellCss).not.toMatch(/^\s*backdrop-filter\s*:/m);
  });
});
