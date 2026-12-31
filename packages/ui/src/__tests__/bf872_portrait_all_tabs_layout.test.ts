// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, render, screen } from '@testing-library/svelte';
import ApprovalsCenterPane from '../components/workbench/tasks/ApprovalsCenterPane.svelte';
import CompactLibraryTab from '../shells/compact/CompactLibraryTab.svelte';
import { filesStore } from '../bindings/files.svelte';
import { assertTargetFilesZeroCssIssues } from './css_isolation_audit';
import { mockRpcTransport, resetTestHarness } from './test_harness';

const UI_SRC_ROOT = path.resolve(process.cwd(), 'src');
const readUiSrc = (rel: string): string => fs.readFileSync(path.join(UI_SRC_ROOT, rel), 'utf8');

describe('BF-872 Part B (#4481 Car-C): Full Portrait All-Tabs Layout & Overflow Fixes', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    mockRpcTransport(async () => ({ ok: true, result: { items: [], has_more: false } }));
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('ApprovalsCenterPane binds .is-portrait when portraitMode=true, omits it in wide mode, and stays <=400L with extracted CSS', () => {
    const portrait = render(ApprovalsCenterPane, { projId: 1, portraitMode: true });
    const portraitRoot = screen.getByTestId('approvals-center-pane');
    expect(portraitRoot.classList.contains('bf-ac')).toBe(true);
    expect(portraitRoot.classList.contains('is-portrait')).toBe(true);
    portrait.unmount();

    const wide = render(ApprovalsCenterPane, { projId: 1 });
    const wideRoot = screen.getByTestId('approvals-center-pane');
    expect(wideRoot.classList.contains('bf-ac')).toBe(true);
    expect(wideRoot.classList.contains('is-portrait')).toBe(false);
    wide.unmount();

    const appSrc = readUiSrc('app/App.svelte');
    expect(appSrc).toMatch(/<ApprovalsCenterPane[\s\S]*?portraitMode=\{true\}/);
    expect(appSrc.split('\n').length).toBeLessThanOrEqual(400);

    const paneSrc = readUiSrc('components/workbench/tasks/ApprovalsCenterPane.svelte');
    expect(paneSrc).toContain("import './approvals_center_pane.css';");
    expect(paneSrc).not.toContain('<style>');
    expect(paneSrc.split('\n').length).toBeLessThanOrEqual(400);

    const paneCss = readUiSrc('components/workbench/tasks/approvals_center_pane.css');
    expect(paneCss).toMatch(/\.bf-ac\.is-portrait\s*\{[^}]*flex:\s*1 1 auto;/s);
    expect(paneCss).toMatch(/\.bf-ac\.is-portrait\s+\.bf-ac-head\s*\{[^}]*flex-wrap:\s*nowrap;/s);
    expect(paneCss).toMatch(/\.bf-ac\.is-portrait\s+\.bf-ac-tabs\s*\{[^}]*overflow-x:\s*auto;[^}]*scrollbar-width:\s*none;/s);
    expect(paneCss).toContain('.bf-ac.is-portrait .bf-ac-tabs::-webkit-scrollbar');
    expect(paneCss).toMatch(/\.bf-ac\.is-portrait\s+\.bf-ac-tab\s*\{[^}]*min-height:\s*32px;[^}]*border-radius:\s*999px;/s);
    expect(paneCss).toMatch(/\.bf-ac\.is-portrait\s+\.bf-ac-btn\s*\{[^}]*min-height:\s*32px;/s);
    expect(paneCss).toContain(
      'padding: 10px 14px calc(var(--ph-dock-h, 58px) + var(--bf-safe-bottom, 0px) + 24px);',
    );
  });

  it('bot_sidebar.css preserves z-index:auto on .bf-sidebar.is-portrait and moves bottom dock clearance onto .bf-scroll', () => {
    const sidebarCss = readUiSrc('shells/wide/sidebar/bot_sidebar.css');
    const portraitRule = sidebarCss.match(/\.bf-sidebar\.is-portrait[^{]*\{([^}]*)\}/s);
    expect(portraitRule).toBeTruthy();
    expect(portraitRule![1]).toMatch(/\bz-index:\s*auto\s*;/);
    expect(portraitRule![1]).toContain('padding: calc(var(--bf-safe-top, 0px) + 8px) 12px 0;');

    const scrollRule = sidebarCss.match(/\.bf-sidebar\.is-portrait\s+\.bf-scroll\s*\{([^}]*)\}/s);
    expect(scrollRule).toBeTruthy();
    expect(scrollRule![1]).toContain(
      'padding-bottom: calc(var(--ph-dock-h, 58px) + var(--bf-safe-bottom, 0px) + 20px);',
    );
  });

  it('CompactLibraryTab renders subtle compact meta row while preserving testids, hides chip scrollbar, and guards row/name truncation', () => {
    filesStore.items = [
      {
        id: 77,
        projId: 1,
        name: 'extremely_long_architecture_specification_document_2026_final_v9.pdf',
        mime: 'application/pdf',
        sizeBytes: 2048,
        sha256: 'bf872deadbeef',
        category: 'doc',
        createdAtMs: Date.now(),
      },
    ];
    const view = render(CompactLibraryTab, {
      activeProjId: 1,
      onOpenPreviewUrl: vi.fn(),
    });
    expect(screen.getByTestId('phone-library-tab')).toBeTruthy();
    expect(screen.getByTestId('phone-library-count').textContent?.trim()).toBe('1');
    expect(screen.getByTestId('phone-lib-cat-all')).toBeTruthy();
    expect(screen.getByTestId('phone-lib-file-77')).toBeTruthy();
    expect(view.container.querySelector('h2.ph-lib-title')).toBeNull();
    view.unmount();

    const libSrc = readUiSrc('shells/compact/CompactLibraryTab.svelte');
    expect(libSrc).toMatch(/\.ph-lib-title\s*\{[^}]*font-size:\s*13px;/s);
    expect(libSrc).toMatch(/\.ph-lib-chips\s*\{[^}]*scrollbar-width:\s*none;/s);
    expect(libSrc).toContain('.ph-lib-chips::-webkit-scrollbar');
    expect(libSrc).toMatch(/\.ph-lib-row\s*\{[^}]*min-width:\s*0;/s);
    expect(libSrc).toMatch(/\.ph-lib-name\s*\{[^}]*min-width:\s*0;[^}]*text-overflow:\s*ellipsis;/s);
  });

  it('CompactDevicesTab uses 2-col parallel card grid (3-col >=640px) + text ellipsis, CompactSubpageSheet & compact_drawer guard horizontal overflow', () => {
    // Boss #44235 Item 5: symmetric 2-column parallel device card grid (3-col on portrait tablets >=640px) matching Desktop DeviceSquareCard aesthetics.
    const devSrc = readUiSrc('shells/compact/CompactDevicesTab.svelte');
    expect(devSrc).toContain('grid-template-columns: repeat(2, minmax(0, 1fr));');
    expect(devSrc).toContain('grid-template-columns: repeat(3, minmax(0, 1fr));');
    expect(devSrc).toMatch(/\.ph-dev-card\s*\{[^}]*min-width:\s*0;/s);
    expect(devSrc).toMatch(/\.ph-dev-name\s*\{[^}]*text-overflow:\s*ellipsis;/s);
    expect(devSrc).toMatch(/\.ph-dev-sub\s*\{[^}]*text-overflow:\s*ellipsis;/s);
    expect(devSrc).toMatch(/\.ph-dev-remote-cta\s*\{[^}]*white-space:\s*nowrap;/s);
    expect(devSrc).not.toMatch(/\bbackdrop-filter\s*:/);

    const sheetSrc = readUiSrc('shells/compact/CompactSubpageSheet.svelte');
    expect(sheetSrc).toMatch(/\.ph-subpage-body\s*\{[^}]*overflow-x:\s*hidden;/s);
    expect(sheetSrc).toMatch(/:global\(\.ph-subpage-body\s+\.bf-st-meta\)\s*\{[^}]*min-width:\s*0;/s);

    const drawerCss = readUiSrc('shells/compact/compact_drawer.css');
    expect(drawerCss).toMatch(/\.ph-drawer-scroll\s*\{[^}]*overflow-x:\s*hidden;/s);
    expect(drawerCss).toMatch(/\.ph-drawer-acct-name\s*\{[^}]*text-overflow:\s*ellipsis;/s);
    expect(drawerCss).toMatch(/\.ph-drawer-acct-sub\s*\{[^}]*text-overflow:\s*ellipsis;/s);
    expect(drawerCss).toMatch(/\.ph-drawer-item-meta\s*>\s*span,\s*\.ph-drawer-item-meta\s+small\s*\{[^}]*text-overflow:\s*ellipsis;/s);
  });

  it('introduces zero CSS collisions, zero :global() in plain .css, and zero orphaned Svelte styles across all Car-C files', () => {
    const res = assertTargetFilesZeroCssIssues(UI_SRC_ROOT, [
      'components/workbench/tasks/approvals_center_pane.css',
      'components/workbench/tasks/ApprovalsCenterPane.svelte',
      'shells/wide/sidebar/bot_sidebar.css',
      'shells/compact/CompactLibraryTab.svelte',
      'shells/compact/CompactDevicesTab.svelte',
      'shells/compact/CompactSubpageSheet.svelte',
      'shells/compact/compact_drawer.css',
    ]);
    expect(res.collisionsInvolvingTargets).toEqual([]);
    expect(res.globalInCssInTargets).toEqual([]);
    expect(res.orphansInTargets).toEqual([]);
  });
});
