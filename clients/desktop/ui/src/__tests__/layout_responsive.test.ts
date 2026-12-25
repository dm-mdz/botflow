import { render, screen } from '@testing-library/svelte';
import { describe, expect, it, vi } from 'vitest';
import {
  LAYOUT_COLLAPSE_SIDEBAR_WIDTH,
  LAYOUT_COLLAPSE_WORKBENCH_WIDTH,
  openWorkbenchWithMutualYield,
  resolveResponsivePaneState,
  toggleSidebarWithMutualYield,
  toggleWorkbenchWithMutualYield,
} from '../lib/layout-responsive';
import ChatHeaderBar from '../view/chat/ChatHeaderBar.svelte';
import ComposerBar from '../view/chat/ComposerBar.svelte';

describe('Three-pane responsive auto-collapse, mutual yield & narrow-container anti-overlap', () => {
  it('resolveResponsivePaneState handles >=820 (140% zoom & tablet), <820 workbench collapse, <640 sidebar collapse, and invalid widths', () => {
    expect(LAYOUT_COLLAPSE_WORKBENCH_WIDTH).toBe(820);
    expect(LAYOUT_COLLAPSE_SIDEBAR_WIDTH).toBe(640);

    // Wide, tablet, and Desktop @ 140% zoom viewports (>= 820px): keep both panes open
    for (const w of [1280, 1024, 975, 900, 820]) {
      expect(resolveResponsivePaneState(w, { sidebarOpen: true, workbenchOpen: true })).toEqual({
        sidebarOpen: true,
        workbenchOpen: true,
      });
    }

    // Narrow viewport (< 820px): if both open, auto-collapse right workbench
    expect(resolveResponsivePaneState(819, { sidebarOpen: true, workbenchOpen: true })).toEqual({
      sidebarOpen: true,
      workbenchOpen: false,
    });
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

  it('manual toggles mutually yield only below 820px and allow both panes open at 900px, 975px (140% zoom), and 1024px (tablet)', () => {
    // Below 820px: opening workbench collapses sidebar
    expect(toggleWorkbenchWithMutualYield(760, { sidebarOpen: true, workbenchOpen: false })).toEqual({
      sidebarOpen: false,
      workbenchOpen: true,
    });
    // Below 820px: opening sidebar collapses workbench
    expect(toggleSidebarWithMutualYield(760, { sidebarOpen: false, workbenchOpen: true })).toEqual({
      sidebarOpen: true,
      workbenchOpen: false,
    });
    // Below 820px: explicit openWorkbench also collapses sidebar
    expect(openWorkbenchWithMutualYield(760, { sidebarOpen: true, workbenchOpen: false })).toEqual({
      sidebarOpen: false,
      workbenchOpen: true,
    });
    // Below 820px: closing an already-open pane keeps the opposite pane state
    expect(toggleWorkbenchWithMutualYield(760, { sidebarOpen: false, workbenchOpen: true })).toEqual({
      sidebarOpen: false,
      workbenchOpen: false,
    });
    expect(toggleSidebarWithMutualYield(760, { sidebarOpen: true, workbenchOpen: false })).toEqual({
      sidebarOpen: false,
      workbenchOpen: false,
    });

    // 900px, 975px (140% zoom), 1024px (tablet), 1280px: BOTH panels stay open independently
    for (const w of [900, 975, 1024, 1280]) {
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
});
