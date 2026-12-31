import { BF_AFAR_VIEWER_UNAVAILABLE, type AfarPresentationMode, type BoundsRect, type NativeRemoteDeskMetrics, type RemoteDisplayInfo } from '../../../bindings/remote_desk.svelte';

export const AFAR_MINI_PROFILE = Object.freeze({ maxWidth: 1280, maxHeight: 720, fps: 30 } as const);
export const AFAR_FULL_PROFILE_DEFAULT = Object.freeze({ maxWidth: 2560, maxHeight: 1440, fps: 60 } as const);
export const AFAR_PILL_IDLE_DIM_MS = 2500;
export const AFAR_HUD_AUTO_COLLAPSE_MS = 8000;
export const AFAR_PILL_POS_STORAGE_KEY = 'bf.prefs.afarPillPos';
export const AFAR_RESOLUTION_PRESETS = Object.freeze([
  { id: 'auto', labelZh: '自适应', labelEn: 'Auto', maxWidth: 0, maxHeight: 0 }, { id: '720p', labelZh: '720p', labelEn: '720p', maxWidth: 1280, maxHeight: 720 },
  { id: '1080p', labelZh: '1080p', labelEn: '1080p', maxWidth: 1920, maxHeight: 1080 }, { id: '2k', labelZh: '2K', labelEn: '2K', maxWidth: 2560, maxHeight: 1440 },
] as const);
export const AFAR_FPS_PRESETS = Object.freeze([30, 60, 120] as const);
export type AfarDockEdge = 'left' | 'right' | 'top';
export type AfarOverlayPhase = 'none' | 'connecting' | 'reconnecting' | 'viewer_unavailable' | 'error';

export function loadSavedAfarPillPos(): { edge: AfarDockEdge; topPx: number } | null {
  try {
    const raw = typeof sessionStorage !== 'undefined' ? sessionStorage.getItem(AFAR_PILL_POS_STORAGE_KEY) : null;
    if (!raw) return null;
    const p = JSON.parse(raw) as { edge?: string; topPx?: number };
    const edge: AfarDockEdge = p.edge === 'left' || p.edge === 'top' || p.edge === 'right' ? p.edge : 'right';
    return typeof p.topPx === 'number' && Number.isFinite(p.topPx) ? { edge, topPx: Math.max(12, Math.round(p.topPx)) } : null;
  } catch { return null; }
}
export function saveAfarPillPos(edge: AfarDockEdge, topPx: number): void {
  try { if (typeof sessionStorage !== 'undefined') sessionStorage.setItem(AFAR_PILL_POS_STORAGE_KEY, JSON.stringify({ edge, topPx: Math.max(12, Math.round(topPx)) })); } catch (err) { void err; }
}

export function resolveAfarPillDock(x: number, y: number, vw: number, vh: number): { edge: AfarDockEdge; topPx: number; leftPx: number } {
  const m = 12;
  const cx = Math.max(m, Math.min(Math.max(m, vw - m), x));
  const cy = Math.max(m, Math.min(Math.max(m, vh - 40), y));
  if (cy <= 48) return { edge: 'top', topPx: m, leftPx: Math.round(cx) };
  return cx < vw / 2 ? { edge: 'left', topPx: Math.round(cy), leftPx: m } : { edge: 'right', topPx: Math.round(cy), leftPx: Math.max(m, vw - m) };
}
export function computeAfarViewportRect(el: HTMLElement | null, presentation: AfarPresentationMode, opts?: { ignoreElementRect?: boolean }): BoundsRect {
  const winW = typeof window !== 'undefined' && window.innerWidth > 0 ? window.innerWidth : 1280;
  const winH = typeof window !== 'undefined' && window.innerHeight > 0 ? window.innerHeight : 800;
  const rect = opts?.ignoreElementRect ? undefined : el?.getBoundingClientRect();
  const staleMini = presentation === 'fullscreen' && rect && (rect.width < winW * 0.85 || rect.height < winH * 0.85);
  if (rect && rect.width >= 160 && rect.height >= 120 && !staleMini) {
    return { x: Math.round(rect.left), y: Math.round(rect.top), width: Math.round(rect.width), height: Math.round(rect.height) };
  }
  if (presentation === 'fullscreen') {
    return { x: 0, y: 0, width: Math.max(320, Math.round(winW)), height: Math.max(240, Math.round(winH)) };
  }
  const width = Math.max(320, Math.min(AFAR_MINI_PROFILE.maxWidth, Math.round(winW - 48)));
  const height = Math.max(240, Math.min(AFAR_MINI_PROFILE.maxHeight, Math.round(winH - 120)));
  return { x: Math.max(0, Math.round((winW - width) / 2)), y: Math.max(48, Math.round((winH - height) / 2)), width, height };
}
export function resolveTargetDisplayResolution(displays: readonly RemoteDisplayInfo[], activeDisplayId: number, presentation: AfarPresentationMode): { displayId: number; maxWidth: number; maxHeight: number; fps: number } {
  const picked = displays.find((d) => d.display_id === activeDisplayId) ?? displays.find((d) => d.is_primary) ?? displays[0];
  const displayId = picked?.display_id ?? activeDisplayId ?? 0;
  if (presentation === 'mini_centered') return { displayId, ...AFAR_MINI_PROFILE };
  return {
    displayId,
    maxWidth: picked && picked.width > 0 ? picked.width : AFAR_FULL_PROFILE_DEFAULT.maxWidth,
    maxHeight: picked && picked.height > 0 ? picked.height : AFAR_FULL_PROFILE_DEFAULT.maxHeight,
    fps: picked?.refresh_hz && picked.refresh_hz >= 60 ? 60 : AFAR_FULL_PROFILE_DEFAULT.fps,
  };
}
export function formatDisplayOptionLabel(disp: RemoteDisplayInfo, primaryTag: string): string {
  const base = disp.name.trim() || `#${disp.display_id}`;
  const res = disp.width > 0 && disp.height > 0 ? `${disp.width}x${disp.height}` : '';
  const hz = disp.refresh_hz && disp.refresh_hz > 0 ? `@${disp.refresh_hz}Hz` : '';
  const meta = [res, hz].filter(Boolean).join('');
  const primary = disp.is_primary ? ` · ${primaryTag}` : '';
  return meta ? `${base} (${meta})${primary}` : `${base}${primary}`;
}
export function formatMetricsPillText(metrics: NativeRemoteDeskMetrics | null, activeFps: number, waitingLabel: string): string {
  if (!metrics) return activeFps > 0 ? `${Math.round(activeFps)} fps · ${waitingLabel}` : waitingLabel;
  const fps = Math.max(0, Math.round(metrics.decodeFps || activeFps));
  const rtt = Math.max(0, Math.round(metrics.rttMs));
  const loss = metrics.packetLossPct > 0.5 ? ` · ${metrics.packetLossPct.toFixed(1)}%` : '';
  return `${fps} fps · ${rtt} ms${loss}`;
}
export function resolveAfarOverlayPhase(state: { readonly transport: string; readonly afarState: string | null; readonly errorCode: string | null; readonly metrics?: { readonly decodeFps?: number; readonly connectedAddr?: string } | null }): AfarOverlayPhase {
  if (state.errorCode === BF_AFAR_VIEWER_UNAVAILABLE) return 'viewer_unavailable';
  if (state.errorCode && state.transport !== 'afar_hevc') return 'error';
  if (state.transport === 'escalating_afar') return 'connecting';
  if (state.afarState === 'crashed') return 'reconnecting';
  if (state.afarState === 'disconnected_by_policy') return 'error';
  if (state.transport === 'afar_hevc' && (state.afarState === 'starting' || state.afarState === 'wait_handshake')) {
    return state.metrics && ((state.metrics.decodeFps ?? 0) > 0 || Boolean(state.metrics.connectedAddr)) ? 'none' : 'connecting';
  }
  return 'none';
}
