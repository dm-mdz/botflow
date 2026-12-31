import type { RemoteInputMode } from '../../../bindings/remote_desk.svelte';

export const RESOLUTION_PRESETS = [
  { key: '1280x720', width: 1280, height: 720, label: '1280×720' },
  { key: '1920x1080', width: 1920, height: 1080, label: '1920×1080' },
  { key: '2560x1440', width: 2560, height: 1440, label: '2560×1440' },
  { key: '3840x2160', width: 3840, height: 2160, label: '3840×2160' },
] as const;

export const FPS_OPTIONS = [15, 30, 60] as const;

export const INPUT_MODES: readonly { id: RemoteInputMode; label: string }[] = [
  { id: 'view_only', label: '仅观看' },
  { id: 'shared_yield', label: '协作让渡' },
  { id: 'human_exclusive', label: '独占控制' },
];

export function matchResolutionKey(width: number, height: number): string {
  const exact = RESOLUTION_PRESETS.find((p) => p.width === width && p.height === height);
  if (exact) return exact.key;
  if (width >= 3200) return '3840x2160';
  if (width >= 2200) return '2560x1440';
  if (width <= 1366) return '1280x720';
  return '1920x1080';
}

export function mapRemoteDeskErrorKey(code?: string): string {
  const c = (code ?? '').trim().toUpperCase();
  if (c.includes('MOBILE_POLICY_SET_FORBIDDEN') || c.includes('DM_PERM')) {
    return '权限受限，仅主机桌面端可修改此设置';
  }
  if (c.includes('DM_NOT_FOUND')) return '当前无活跃远程会话';
  if (c.includes('DM_BUSY')) return '远控通道繁忙，请稍后重试';
  if (c.includes('DM_TIMEOUT')) return '目标设备响应超时';
  if (c.includes('DM_INVALID')) return '参数超出目标主机支持范围';
  return '远控操作未完成，请确认设备在线';
}

export function computePopoverStyle(anchorEl: HTMLElement | null): string {
  if (typeof window === 'undefined') return '';
  const vw = window.innerWidth || 1024;
  const vh = window.innerHeight || 768;
  const popW = Math.min(312, vw - 24);
  if (!anchorEl || vw <= 520) {
    const left = Math.max(12, Math.round((vw - popW) / 2));
    const top = Math.max(24, Math.min(Math.round(vh * 0.16), vh - 360));
    return `left:${left}px;top:${top}px;`;
  }
  const rect = anchorEl.getBoundingClientRect();
  const left = Math.max(12, Math.min(Math.round(rect.right - popW), vw - popW - 12));
  const preferBelow = rect.bottom + 8 + 340 <= vh;
  const top = preferBelow
    ? Math.max(12, Math.round(rect.bottom + 8))
    : Math.max(12, Math.round(rect.top - 348));
  return `left:${left}px;top:${top}px;`;
}
