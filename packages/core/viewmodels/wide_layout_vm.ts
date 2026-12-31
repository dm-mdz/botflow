/**
 * L2 pure ViewModel for the 3-pane wide workspace (Desktop / iPad / Wide Phone Landscape).
 * Extracted from packages/ui/src/lib/layout_responsive.ts:1-74; zero DOM or Svelte imports.
 */

export const LAYOUT_COLLAPSE_WORKBENCH_WIDTH = 960;
export const LAYOUT_COLLAPSE_SIDEBAR_WIDTH = 640;
export const LAYOUT_MIN_MAIN_WIDTH = 280;

export interface ThreePaneState {
  sidebarOpen: boolean;
  workbenchOpen: boolean;
}

/**
 * Pure responsive state resolver for the 3-pane desktop workspace.
 * - >= 960px: keep both panes as requested (3-pane coexistence on tri-fold >=960px e.g. 1080px, iPad landscape 1180px & Desktop).
 * - < 960px: if both sidebar and workbench are open, auto-collapse the right workbench (dual-fold 600..959px uses mutual yield).
 * - < 640px: if the left sidebar is open, auto-collapse the left sidebar as well.
 */
export function resolveResponsivePaneState(width: number, state: ThreePaneState): ThreePaneState {
  if (!Number.isFinite(width) || width <= 0) {
    return { ...state };
  }
  let { sidebarOpen, workbenchOpen } = state;
  if (width < LAYOUT_COLLAPSE_WORKBENCH_WIDTH && sidebarOpen && workbenchOpen) {
    workbenchOpen = false;
  }
  if (width < LAYOUT_COLLAPSE_SIDEBAR_WIDTH && sidebarOpen) {
    sidebarOpen = false;
  }
  return { sidebarOpen, workbenchOpen };
}

/**
 * Mutual-yield toggle for the left sidebar.
 * Below 960px, opening the sidebar automatically collapses the right workbench.
 */
export function toggleSidebarWithMutualYield(width: number, state: ThreePaneState): ThreePaneState {
  const nextSidebar = !state.sidebarOpen;
  if (nextSidebar && Number.isFinite(width) && width > 0 && width < LAYOUT_COLLAPSE_WORKBENCH_WIDTH) {
    return { sidebarOpen: true, workbenchOpen: false };
  }
  return { sidebarOpen: nextSidebar, workbenchOpen: state.workbenchOpen };
}

/**
 * Mutual-yield toggle for the right workbench.
 * Below 960px, opening the workbench automatically collapses the left sidebar.
 */
export function toggleWorkbenchWithMutualYield(
  width: number,
  state: ThreePaneState,
): ThreePaneState {
  const nextWorkbench = !state.workbenchOpen;
  if (
    nextWorkbench &&
    Number.isFinite(width) &&
    width > 0 &&
    width < LAYOUT_COLLAPSE_WORKBENCH_WIDTH
  ) {
    return { sidebarOpen: false, workbenchOpen: true };
  }
  return { sidebarOpen: state.sidebarOpen, workbenchOpen: nextWorkbench };
}

/**
 * Mutual-yield explicit open for the right workbench (e.g., jumping directly to a tab).
 */
export function openWorkbenchWithMutualYield(
  width: number,
  state: ThreePaneState,
): ThreePaneState {
  if (Number.isFinite(width) && width > 0 && width < LAYOUT_COLLAPSE_WORKBENCH_WIDTH) {
    return { sidebarOpen: false, workbenchOpen: true };
  }
  return { sidebarOpen: state.sidebarOpen, workbenchOpen: true };
}
