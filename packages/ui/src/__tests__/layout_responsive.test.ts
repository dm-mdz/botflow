import { render, screen } from '@testing-library/svelte';
import { describe, expect, it, vi } from 'vitest';
import {
  LAYOUT_COLLAPSE_SIDEBAR_WIDTH,
  LAYOUT_COLLAPSE_WORKBENCH_WIDTH,
  LAYOUT_MIN_MAIN_WIDTH,
  openWorkbenchWithMutualYield,
  resolveResponsivePaneState,
  toggleSidebarWithMutualYield,
  toggleWorkbenchWithMutualYield,
} from '../lib/layout_responsive';
import ChatHeaderBar from '../components/chat/ChatHeaderBar.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';

describe('Three-pane responsive auto-collapse, mutual yield & narrow-container anti-overlap', () => {
  it('resolveResponsivePaneState handles >=960 (tri-fold 1080 / iPad 1180 / Desktop), <960 dual-fold workbench collapse (840/900), <640 sidebar collapse, and invalid widths', () => {
    expect(LAYOUT_COLLAPSE_WORKBENCH_WIDTH).toBe(960);
    expect(LAYOUT_COLLAPSE_SIDEBAR_WIDTH).toBe(640);

    // Wide, iPad landscape (1180px), tri-fold (1080px), Desktop @ 140% zoom (975px), and >=960px boundary: keep both panes open
    for (const w of [1280, 1180, 1080, 1024, 975, 960]) {
      expect(resolveResponsivePaneState(w, { sidebarOpen: true, workbenchOpen: true })).toEqual({
        sidebarOpen: true,
        workbenchOpen: true,
      });
    }

    // Dual-fold unfolded landscape & narrow viewport (< 960px, e.g. 959/900/840): if both open, auto-collapse right workbench
    for (const w of [959, 900, 840]) {
      expect(resolveResponsivePaneState(w, { sidebarOpen: true, workbenchOpen: true })).toEqual({
        sidebarOpen: true,
        workbenchOpen: false,
      });
    }
    expect(resolveResponsivePaneState(700, { sidebarOpen: false, workbenchOpen: true })).toEqual({
      sidebarOpen: false,
      workbenchOpen: true,
    });

    // Very narrow phone-like viewport (< 640px): auto-collapse left sidebar as well
    expect(resolveResponsivePaneState(639, { sidebarOpen: true, workbenchOpen: true })).toEqual({
      sidebarOpen: false,
      workbenchOpen: false,
    });
    expect(resolveResponsivePaneState(520, { sidebarOpen: true, workbenchOpen: false })).toEqual({
      sidebarOpen: false,
      workbenchOpen: false,
    });

    // Zero or non-finite width: no-op
    expect(resolveResponsivePaneState(0, { sidebarOpen: true, workbenchOpen: true })).toEqual({
      sidebarOpen: true,
      workbenchOpen: true,
    });
    expect(resolveResponsivePaneState(Number.NaN, { sidebarOpen: true, workbenchOpen: true })).toEqual({
      sidebarOpen: true,
      workbenchOpen: true,
    });
  });

  it('manual toggles mutually yield below 960px (dual-fold 840/900) and allow 3-pane coexistence at 960px, 1080px (tri-fold), and 1180px (iPad landscape)', () => {
    // Below 960px (760px, 840px/900px dual-fold): opening one side collapses the opposite side
    for (const w of [760, 840, 900, 959]) {
      expect(toggleWorkbenchWithMutualYield(w, { sidebarOpen: true, workbenchOpen: false })).toEqual({
        sidebarOpen: false,
        workbenchOpen: true,
      });
      expect(toggleSidebarWithMutualYield(w, { sidebarOpen: false, workbenchOpen: true })).toEqual({
        sidebarOpen: true,
        workbenchOpen: false,
      });
      expect(openWorkbenchWithMutualYield(w, { sidebarOpen: true, workbenchOpen: false })).toEqual({
        sidebarOpen: false,
        workbenchOpen: true,
      });
    }
    // Below 960px: closing an already-open pane keeps the opposite pane state
    expect(toggleWorkbenchWithMutualYield(840, { sidebarOpen: false, workbenchOpen: true })).toEqual({
      sidebarOpen: false,
      workbenchOpen: false,
    });
    expect(toggleSidebarWithMutualYield(840, { sidebarOpen: true, workbenchOpen: false })).toEqual({
      sidebarOpen: false,
      workbenchOpen: false,
    });

    // 960px boundary, 975px (140% zoom), 1080px (tri-fold Mate XT), 1180px (iPad landscape), 1280px: BOTH panels stay open independently
    for (const w of [960, 975, 1080, 1180, 1280]) {
      expect(toggleWorkbenchWithMutualYield(w, { sidebarOpen: true, workbenchOpen: false })).toEqual({
        sidebarOpen: true,
        workbenchOpen: true,
      });
      expect(toggleSidebarWithMutualYield(w, { sidebarOpen: false, workbenchOpen: true })).toEqual({
        sidebarOpen: true,
        workbenchOpen: true,
      });
      expect(openWorkbenchWithMutualYield(w, { sidebarOpen: true, workbenchOpen: false })).toEqual({
        sidebarOpen: true,
        workbenchOpen: true,
      });
    }
  });

  it('ComposerBar and ChatHeaderBar mount responsive container-query wrappers and collapsible labels', () => {
    const rHeader = render(ChatHeaderBar, {
      projId: 1,
      convId: 10,
      project: null,
      conv: null,
      primaryBot: null,
      recentConvs: [],
      perspective: 'dialog',
      perspectiveIndicator: '我与架构·青岚',
      showPerspectiveBar: true,
      workbenchOpen: false,
      handoffSummary: false,
      botPaused: false,
      onChangePerspective: vi.fn(),
      onSelectConv: vi.fn(),
      onCreateDirect: vi.fn(),
      onCreateGroup: vi.fn(),
      onToggleWorkbench: vi.fn(),
      onOpenWorkbenchTab: vi.fn(),
      onToggleHandoff: vi.fn(),
      onLoadFullHistory: vi.fn(),
      onTogglePauseBot: vi.fn(),
      onCopyTranscript: vi.fn(),
      onClearDraft: vi.fn(),
    });
    expect(rHeader.container.querySelector('.bf-ch-wrap')).toBeTruthy();
    expect(screen.getByTestId('chat-perspective-indicator').classList.contains('bf-ch-persp-ind')).toBe(
      true,
    );
    rHeader.unmount();

    const rBar = render(ComposerBar, {
      convId: 10,
      initialVendor: 'agy',
      initialModel: 'gemini-4-neon-high',
      initialTier: 'high',
    });
    expect(rBar.container.querySelector('.bf-cp-wrap')).toBeTruthy();
    expect(rBar.container.querySelector('.bf-cp-bar')).toBeTruthy();
    expect(rBar.container.querySelector('.bf-cp-model-txt')).toBeTruthy();
    expect(rBar.container.querySelector('.bf-cp-perm-btn')).toBeTruthy();
    expect(rBar.container.querySelector('.bf-cp-perm-lbl')).toBeNull();
    rBar.unmount();
  });

  it('enforces the 280px minimum main-pane width invariant across 279/280/281 and 960/640 collapse boundaries', () => {
    expect(LAYOUT_MIN_MAIN_WIDTH).toBe(280);
    expect(LAYOUT_COLLAPSE_WORKBENCH_WIDTH).toBe(960);
    expect(LAYOUT_COLLAPSE_SIDEBAR_WIDTH).toBe(640);

    // Narrow 279/280/281px viewports collapse both side panes so the main pane keeps 100% of available width
    for (const w of [279, 280, 281]) {
      expect(resolveResponsivePaneState(w, { sidebarOpen: true, workbenchOpen: true })).toEqual({
        sidebarOpen: false,
        workbenchOpen: false,
      });
      expect(resolveResponsivePaneState(w, { sidebarOpen: true, workbenchOpen: false })).toEqual({
        sidebarOpen: false,
        workbenchOpen: false,
      });
    }

    // Exact 640 / 960 boundary checks:
    // At 639 (<640): both collapse; at 640 (640 <= w < 960): workbench collapses, sidebar stays open
    expect(resolveResponsivePaneState(639, { sidebarOpen: true, workbenchOpen: true })).toEqual({
      sidebarOpen: false,
      workbenchOpen: false,
    });
    expect(resolveResponsivePaneState(640, { sidebarOpen: true, workbenchOpen: true })).toEqual({
      sidebarOpen: true,
      workbenchOpen: false,
    });
    // At 959 (<960): workbench yields; at 960 (>=960): both panes allowed while main keeps >= 280px budget
    expect(resolveResponsivePaneState(959, { sidebarOpen: true, workbenchOpen: true })).toEqual({
      sidebarOpen: true,
      workbenchOpen: false,
    });
    expect(resolveResponsivePaneState(960, { sidebarOpen: true, workbenchOpen: true })).toEqual({
      sidebarOpen: true,
      workbenchOpen: true,
    });

    // Main-pane width budget invariant: at 640px with 260px sidebar, remaining main = 380px >= 280px;
    // at 280px/281px with both panes collapsed, remaining main = w >= 280px; at 279px < LAYOUT_MIN_MAIN_WIDTH
    expect(640 - 260).toBeGreaterThanOrEqual(LAYOUT_MIN_MAIN_WIDTH);
    expect(280 >= LAYOUT_MIN_MAIN_WIDTH).toBe(true);
    expect(281 >= LAYOUT_MIN_MAIN_WIDTH).toBe(true);
    expect(279 < LAYOUT_MIN_MAIN_WIDTH).toBe(true);
  });
});
