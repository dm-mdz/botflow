import type { ViewportMetricsPayload } from '../state/index';
import rawProfilesDoc from './device_profiles_specs.json' with { type: 'json' };

export const DEVICE_PROFILE_IDS = [
  'desktop',
  'ipad',
  'iphone',
  'iphone-duo',
  'android-fold',
  'harmonyos',
] as const;

export type DeviceProfileId = (typeof DEVICE_PROFILE_IDS)[number];
export type RailSide = 'left' | 'right';
export type SafeAreaPolicy = 'none' | 'env_only' | 'viewport_and_env';
export type CutoutEdgePolicy = 'none' | 'top' | 'dynamic_island' | 'top_right_cutout';

export interface DeviceProfileSpec {
  readonly label: string;
  readonly forceThreePane: boolean;
  readonly wideMinWidthPx: number;
  readonly compactMaxWidthPx: number;
  readonly portraitForcesPhoneShell: boolean;
  readonly compactForcesPhoneShell: boolean;
  readonly foldedForcesPhoneShell: boolean;
  readonly defaultRailSide: RailSide;
  readonly allowRailSideOverride: boolean;
  readonly safeAreaPolicy: SafeAreaPolicy;
  readonly cutoutEdge: CutoutEdgePolicy;
}

export interface DeviceProfileResolveInput {
  readonly hostPlatform?: string;
  readonly formFactor?: ViewportMetricsPayload['formFactor'] | string;
  readonly width?: number;
  readonly height?: number;
  readonly posture?: ViewportMetricsPayload['posture'] | string;
  readonly folded?: boolean;
  readonly isControlOnly?: boolean;
  readonly userRailSide?: RailSide | null;
}

export interface ResolvedDeviceProfile {
  readonly id: DeviceProfileId;
  readonly spec: DeviceProfileSpec;
  readonly railSide: RailSide;
  readonly railSideSource: 'user_override' | 'profile_default';
}

interface RawProfilePatch {
  label?: string;
  forceThreePane?: boolean;
  wideMinWidthPx?: number;
  compactMaxWidthPx?: number;
  portraitForcesPhoneShell?: boolean;
  compactForcesPhoneShell?: boolean;
  foldedForcesPhoneShell?: boolean;
  defaultRailSide?: string;
  allowRailSideOverride?: boolean;
  safeAreaPolicy?: string;
  cutoutEdge?: string;
}

interface RawProfilesSchema {
  version: number;
  defaults: RawProfilePatch;
  profiles: Record<string, RawProfilePatch>;
}

const PROFILES_DOC = rawProfilesDoc as RawProfilesSchema;

function asRailSide(val: unknown, fallback: RailSide): RailSide {
  return val === 'right' ? 'right' : val === 'left' ? 'left' : fallback;
}

function asSafeAreaPolicy(val: unknown, fallback: SafeAreaPolicy): SafeAreaPolicy {
  return val === 'none' || val === 'env_only' || val === 'viewport_and_env' ? val : fallback;
}

function asCutoutEdge(val: unknown, fallback: CutoutEdgePolicy): CutoutEdgePolicy {
  return val === 'none' || val === 'top' || val === 'dynamic_island' || val === 'top_right_cutout'
    ? val
    : fallback;
}

function buildProfileSpec(id: string, patch?: RawProfilePatch): DeviceProfileSpec {
  const d = PROFILES_DOC.defaults;
  const p = patch ?? {};
  return {
    label: typeof p.label === 'string' && p.label ? p.label : id,
    forceThreePane: p.forceThreePane ?? d.forceThreePane ?? false,
    wideMinWidthPx: p.wideMinWidthPx ?? d.wideMinWidthPx ?? 600,
    compactMaxWidthPx: p.compactMaxWidthPx ?? d.compactMaxWidthPx ?? 599,
    portraitForcesPhoneShell: p.portraitForcesPhoneShell ?? d.portraitForcesPhoneShell ?? true,
    compactForcesPhoneShell: p.compactForcesPhoneShell ?? d.compactForcesPhoneShell ?? false,
    foldedForcesPhoneShell: p.foldedForcesPhoneShell ?? d.foldedForcesPhoneShell ?? true,
    defaultRailSide: asRailSide(p.defaultRailSide, asRailSide(d.defaultRailSide, 'left')),
    allowRailSideOverride: p.allowRailSideOverride ?? d.allowRailSideOverride ?? true,
    safeAreaPolicy: asSafeAreaPolicy(
      p.safeAreaPolicy,
      asSafeAreaPolicy(d.safeAreaPolicy, 'viewport_and_env'),
    ),
    cutoutEdge: asCutoutEdge(p.cutoutEdge, asCutoutEdge(d.cutoutEdge, 'top')),
  };
}

export function getDeviceProfileDefaults(): DeviceProfileSpec {
  return buildProfileSpec('defaults');
}

export function getDeviceProfileSpec(id: DeviceProfileId): DeviceProfileSpec {
  return buildProfileSpec(id, PROFILES_DOC.profiles[id]);
}

const DESKTOP_PLATFORMS: ReadonlySet<string> = new Set([
  'desktop',
  'electron',
  'macos',
  'darwin',
  'windows',
  'win32',
  'linux',
]);

export function resolveDeviceProfileId(input: DeviceProfileResolveInput): DeviceProfileId {
  const platform = String(input.hostPlatform ?? '').trim().toLowerCase();
  const formFactor = String(input.formFactor ?? '').trim().toLowerCase();
  const posture = String(input.posture ?? '').trim().toLowerCase();
  const width = typeof input.width === 'number' && Number.isFinite(input.width) ? input.width : 0;
  const height = typeof input.height === 'number' && Number.isFinite(input.height) ? input.height : 0;

  const isExplicitMobileFormFactor =
    formFactor === 'phone' || formFactor === 'tablet' || formFactor === 'foldable';
  if (
    input.isControlOnly === false ||
    (DESKTOP_PLATFORMS.has(platform) && !(input.isControlOnly === true && isExplicitMobileFormFactor))
  ) {
    return 'desktop';
  }
  if (platform === 'harmonyos' || platform === 'ohos') {
    return 'harmonyos';
  }
  if (platform === 'ipad') {
    return 'ipad';
  }
  if (platform === 'ios') {
    if (formFactor === 'tablet') return 'ipad';
    const isDuoWide = width >= 880 && height >= 600;
    if (formFactor === 'foldable' || posture === 'half-opened' || input.folded === true || isDuoWide) {
      return 'iphone-duo';
    }
    return 'iphone';
  }
  if (platform === 'android' || platform === 'android_tablet') {
    return 'android-fold';
  }
  if (formFactor === 'foldable' || posture === 'half-opened' || input.folded === true) {
    return 'android-fold';
  }
  if (formFactor === 'tablet') {
    return 'ipad';
  }
  if (formFactor === 'phone') {
    return 'iphone';
  }
  return input.isControlOnly ? 'iphone' : 'desktop';
}

export interface SafeAreaInsetsPx {
  readonly top: number;
  readonly bottom: number;
  readonly left: number;
  readonly right: number;
}

function clampInsetPx(v: number | undefined): number {
  return typeof v === 'number' && Number.isFinite(v) && v > 0 ? v : 0;
}

export function resolveSafeAreaInsetsPx(
  policy: SafeAreaPolicy,
  insets: Partial<SafeAreaInsetsPx>,
): SafeAreaInsetsPx {
  if (policy === 'none' || policy === 'env_only') {
    return { top: 0, bottom: 0, left: 0, right: 0 };
  }
  return {
    top: clampInsetPx(insets.top),
    bottom: clampInsetPx(insets.bottom),
    left: clampInsetPx(insets.left),
    right: clampInsetPx(insets.right),
  };
}

export function resolveRailSideForSpec(
  spec: Pick<DeviceProfileSpec, 'defaultRailSide' | 'allowRailSideOverride'>,
  userRailSide?: RailSide | null,
): { readonly railSide: RailSide; readonly railSideSource: 'user_override' | 'profile_default' } {
  const validOverride =
    spec.allowRailSideOverride && (userRailSide === 'left' || userRailSide === 'right');
  return {
    railSide: validOverride ? userRailSide : spec.defaultRailSide,
    railSideSource: validOverride ? 'user_override' : 'profile_default',
  };
}

export function resolveDeviceProfile(input: DeviceProfileResolveInput): ResolvedDeviceProfile {
  const id = resolveDeviceProfileId(input);
  const spec = getDeviceProfileSpec(id);
  const { railSide, railSideSource } = resolveRailSideForSpec(spec, input.userRailSide);
  return {
    id,
    spec,
    railSide,
    railSideSource,
  };
}
