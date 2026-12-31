import type { ViewportMetricsPayload } from '../state/index';
import { resolveDeviceProfile } from './device_profiles_vm';

export type ResponsiveShellMode = 'phone_portrait' | 'three_pane';

export type ResponsiveViewportInput = Pick<ViewportMetricsPayload, 'width' | 'height'> &
  Partial<Pick<ViewportMetricsPayload, 'sizeClass' | 'orientation' | 'folded' | 'formFactor' | 'posture'>> & {
    hostPlatform?: string;
  };

/**
 * Pure FE-L2 responsive posture router (BF-651 / BF-764 / BF-785 / TC-PH-01-R2):
 * Resolves declarative breakpoints & posture rules via `device_profiles_vm.ts`:
 * - Desktop / non-control-only hosts ALWAYS mount 'three_pane'.
 * - Control-only hosts:
 *   1) folded === true -> 'phone_portrait'
 *   2) ANY portrait viewport (orientation === 'portrait' || height > width), incl. iPad Portrait 820x1180 -> 'phone_portrait'
 *   3) Landscape with width >= spec.wideMinWidthPx (600, incl. compact phone landscape 844x390 & 874x402) -> 'three_pane'
 *   4) Narrow landscape (width < 600) -> 'phone_portrait'
 */
export function deriveResponsiveShellMode(
  metrics: ResponsiveViewportInput,
  isControlOnly: boolean,
  hostPlatform?: string,
): ResponsiveShellMode {
  const { spec } = resolveDeviceProfile({
    hostPlatform: hostPlatform ?? metrics.hostPlatform,
    formFactor: metrics.formFactor,
    width: metrics.width,
    height: metrics.height,
    posture: metrics.posture,
    folded: metrics.folded,
    isControlOnly,
  });

  if (!isControlOnly || spec.forceThreePane) return 'three_pane';
  if (spec.foldedForcesPhoneShell && metrics.folded === true) return 'phone_portrait';
  if (spec.compactForcesPhoneShell && metrics.sizeClass === 'compact') return 'phone_portrait';
  if (spec.portraitForcesPhoneShell && (metrics.orientation === 'portrait' || metrics.height > metrics.width)) {
    return 'phone_portrait';
  }
  if (metrics.width >= metrics.height && metrics.width >= spec.wideMinWidthPx) {
    return 'three_pane';
  }
  return 'phone_portrait';
}
