/**
 * Thin UI DOM viewport wrapper re-exporting pure 3-pane layout rules from
 * `@botflow/core/viewmodels` (wide_layout_vm.ts) so existing callers remain 100% compatible.
 */
export {
  LAYOUT_COLLAPSE_WORKBENCH_WIDTH,
  LAYOUT_COLLAPSE_SIDEBAR_WIDTH,
  LAYOUT_MIN_MAIN_WIDTH,
  resolveResponsivePaneState,
  toggleSidebarWithMutualYield,
  toggleWorkbenchWithMutualYield,
  openWorkbenchWithMutualYield,
  type ThreePaneState,
} from '@botflow/core/viewmodels';

export function getViewportWidth(el?: HTMLElement | null): number {
  if (el && el.clientWidth > 0) {
    return el.clientWidth;
  }
  if (typeof window !== 'undefined' && window.innerWidth > 0) {
    return window.innerWidth;
  }
  return 0;
}
