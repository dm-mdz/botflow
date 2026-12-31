/**
 * BF-844 / BF-1031: Deterministic OS-matched cross-host peer resolution (0 blind broadcast),
 * unified 5696 target_url remote file:// & loopback (/preview/lb/<ticket>/) preview minting,
 * and fail-closed loopback fallback (0 SSRF).
 */
import { getCoreEndpoints } from '../../app/host_platform_adapter';
import { callFilesRpc } from '../../bindings/actions/files_rpc_actions';
import type { ClusterNode } from '../../bindings/cluster.svelte';
import { mediaPreviewStore, type MediaPreviewTarget } from '../../bindings/media_preview.svelte';
import { routerStore } from '../../bindings/router.svelte';
import { workspaceStore } from '../../bindings/workspace.svelte';

export type PathOsFamily = 'windows' | 'macos' | 'linux' | 'unknown';
export const LOOPBACK_BLOCKED_MIME = 'application/x-botflow-loopback-blocked';
export const PEER_UNMATCHED_MIME = 'application/x-botflow-peer-unmatched';
export interface PeerDeviceRouteResult { readonly status: 'matched' | 'unmatched_os' | 'none'; readonly deviceId?: string; readonly pathOs: PathOsFamily; readonly redirectedFrom?: string; }
export interface RemotePreviewMintContext { execDeviceId?: string; deviceId?: string; projId?: number; botId?: number; convId?: number; ttlMs?: number; maxUses?: number; }
export interface RemotePreviewMintResult { readonly mode: 'file' | 'loopback_proxy'; readonly url: string; readonly baseUrl?: string; readonly mimeType?: string; }

const WIN_PATH_RE = /^[A-Za-z]:[\\/]/;
const MAC_PATH_RE = /^\/(?:Users|Volumes|Applications)\//;
const LINUX_PATH_RE = /^\/(?:home|opt|var)\//;
const TAILSCALE_IPV4_RE = /^100\.(6[4-9]|[7-9]\d|1[01]\d|12[0-7])\.\d{1,3}\.\d{1,3}$/;
const IPV4_LOOPBACK_RE = /^127(?:\.\d{1,3}){3}$/;
const LOOPBACK_PROXY_PATH_RE = /^\/preview\/lb\/[0-9a-f]{48}(?:\/|$)/i;

export function detectLocalPathOsFamily(localPath: string): PathOsFamily {
  const s = localPath.trim();
  if (!s) return 'unknown';
  if (WIN_PATH_RE.test(s)) return 'windows';
  if (MAC_PATH_RE.test(s)) return 'macos';
  return LINUX_PATH_RE.test(s) ? 'linux' : 'unknown';
}

export function detectClusterNodeOsFamily(node: Pick<ClusterNode, 'platform' | 'osLabel'>): PathOsFamily {
  const raw = `${node.platform ?? ''} ${node.osLabel ?? ''}`.toLowerCase();
  if (/\b(?:win32|win64|windows)\b/.test(raw)) return 'windows';
  if (/\b(?:darwin|macos|mac\s*os|osx)\b/.test(raw)) return 'macos';
  return /\b(?:linux|ubuntu|debian|fedora|arch|wsl)\b/.test(raw) ? 'linux' : 'unknown';
}

const pickDeterministicOnlineNode = (nodes: readonly ClusterNode[], targetOs: PathOsFamily): ClusterNode | null =>
  nodes
    .filter((n) => n.online && n.deviceId && detectClusterNodeOsFamily(n) === targetOs)
    .sort((a, b) => (a.isPrimary !== b.isPrimary ? (a.isPrimary ? -1 : 1) : a.deviceId.localeCompare(b.deviceId)))[0] ?? null;

export function resolveDeterministicPeerDeviceId(opts: { localPath: string; explicitDeviceId?: string; nodes: readonly ClusterNode[]; localDeviceId?: string }): PeerDeviceRouteResult {
  const pathOs = detectLocalPathOsFamily(opts.localPath);
  const explicit = (opts.explicitDeviceId ?? '').trim();
  if (explicit) {
    const explicitNode = opts.nodes.find((n) => n.deviceId === explicit);
    if (explicitNode && pathOs !== 'unknown') {
      const nodeOs = detectClusterNodeOsFamily(explicitNode);
      if (nodeOs !== 'unknown' && nodeOs !== pathOs) {
        const matched = pickDeterministicOnlineNode(opts.nodes, pathOs);
        return matched ? { status: 'matched', deviceId: matched.deviceId, pathOs, redirectedFrom: explicit } : { status: 'unmatched_os', pathOs, redirectedFrom: explicit };
      }
    }
    return { status: 'matched', deviceId: explicit, pathOs };
  }
  if (pathOs === 'unknown') return { status: 'none', pathOs };
  const matched = pickDeterministicOnlineNode(opts.nodes, pathOs);
  if (matched) return { status: 'matched', deviceId: matched.deviceId, pathOs };
  return opts.nodes.some((n) => detectClusterNodeOsFamily(n) !== 'unknown') ? { status: 'unmatched_os', pathOs } : { status: 'none', pathOs };
}

export function isLoopbackHttpUrl(rawUrl: string): boolean {
  const trimmed = rawUrl.trim();
  if (!trimmed) return false;
  try {
    const u = new URL(trimmed);
    if (u.protocol !== 'http:' && u.protocol !== 'https:') return false;
    const host = u.hostname.toLowerCase();
    return host === 'localhost' || host === '::1' || host === '[::1]' || host === '0.0.0.0' || IPV4_LOOPBACK_RE.test(host);
  } catch { return false; }
}

export function isTailscalePlainHttpUrl(rawUrl: string): boolean {
  try {
    const u = new URL(rawUrl.trim());
    return u.protocol === 'http:' && TAILSCALE_IPV4_RE.test(u.hostname);
  } catch { return false; }
}

export function isCoreLoopbackProxyUrl(rawUrl: string | null | undefined): boolean {
  if (typeof rawUrl !== 'string') return false;
  const s = rawUrl.trim();
  if (!s || s.includes('\\') || s.includes('..') || s.startsWith('//')) return false;
  try {
    if (s.startsWith('/')) {
      const u = new URL(s, 'http://core.invalid');
      return u.origin === 'http://core.invalid' && LOOPBACK_PROXY_PATH_RE.test(u.pathname);
    }
    const u = new URL(s);
    if ((u.protocol !== 'http:' && u.protocol !== 'https:') || !LOOPBACK_PROXY_PATH_RE.test(u.pathname)) return false;
    const base = getCoreEndpoints().apiBaseUrl.trim();
    const expectedOrigin = base ? new URL(base).origin : (typeof window !== 'undefined' && /^https?:$/i.test(window.location.protocol) ? window.location.origin : '');
    return Boolean(expectedOrigin) && u.origin === expectedOrigin;
  } catch { return false; }
}

export const isRemoteLoopbackLink = (rawUrl: string, opts?: { isControlOnly?: boolean; isFollowerOrRemote?: boolean }): boolean =>
  !isCoreLoopbackProxyUrl(rawUrl) && isLoopbackHttpUrl(rawUrl) && Boolean(opts?.isControlOnly || opts?.isFollowerOrRemote);

export const buildLoopbackFailClosedTarget = (url: string, title?: string): MediaPreviewTarget =>
  ({ path: '', name: (title ?? '').trim() || url.trim(), kind: 'external', url: url.trim(), mimeType: LOOPBACK_BLOCKED_MIME });

export const isLoopbackBlockedTarget = (target: MediaPreviewTarget | null | undefined): boolean =>
  Boolean(target && target.mimeType === LOOPBACK_BLOCKED_MIME);

function resolveCoreRelativePreviewUrl(relUrl: string): string {
  const clean = relUrl.trim();
  if (!clean || /^https?:\/\//i.test(clean)) return clean;
  const base = getCoreEndpoints().apiBaseUrl.trim().replace(/\/+$/, '');
  const path = clean.startsWith('/') ? clean : `/${clean}`;
  return base ? `${base}${path}` : path;
}

export async function mintRemoteTargetPreviewUrl(targetUrl: string, ctx?: RemotePreviewMintContext): Promise<RemotePreviewMintResult | null> {
  const clean = targetUrl.trim();
  if (!clean || (!/^file:\/\//i.test(clean) && !isLoopbackHttpUrl(clean))) return null;
  const botExec = ctx?.botId && ctx.botId > 0 ? (workspaceStore.getBot(ctx.botId)?.execDeviceId ?? '') : '';
  const execDev = (ctx?.execDeviceId || ctx?.deviceId || botExec || '').trim();
  try {
    const res = await callFilesRpc<{ mode?: string; token?: string; ticket?: string; url?: string; base_url?: string; mime_type?: string }>('tool.file.preview_token', {
      target_url: clean,
      ...(execDev ? { exec_device_id: execDev } : {}),
      ...(ctx?.projId && ctx.projId > 0 ? { proj_id: ctx.projId } : {}),
      ...(ctx?.botId && ctx.botId > 0 ? { bot_id: ctx.botId } : {}),
      ...(ctx?.convId && ctx.convId > 0 ? { conv_id: ctx.convId } : {}),
      ...(ctx?.ttlMs && ctx.ttlMs > 0 ? { ttl_ms: ctx.ttlMs } : {}),
      ...(ctx?.maxUses && ctx.maxUses > 0 ? { max_uses: ctx.maxUses } : {}),
    });
    const rel = (res?.url || (res?.token ? `/file/${encodeURIComponent(res.token)}` : '')).trim();
    const fullUrl = resolveCoreRelativePreviewUrl(rel);
    if (!fullUrl || !/^https?:\/\//i.test(fullUrl)) return null;
    const mode = res?.mode === 'loopback_proxy' || isCoreLoopbackProxyUrl(fullUrl) ? 'loopback_proxy' : 'file';
    return { mode, url: fullUrl, ...(res?.base_url ? { baseUrl: res.base_url } : {}), ...(res?.mime_type ? { mimeType: res.mime_type } : {}) };
  } catch { return null; }
}

export function routePreviewOrExternalUrl(
  rawUrl: string,
  opts: {
    title?: string; onOpenPreviewUrl?: (url: string, title?: string) => void; onOpenExternal?: (url: string) => void;
    isControlOnly?: boolean; isFollowerOrRemote?: boolean; resolveRemoteLoopback?: boolean; ctx?: RemotePreviewMintContext;
  },
): 'loopback_blocked' | 'loopback_proxying' | 'preview_url' | 'external' | 'rejected' {
  const clean = rawUrl.trim();
  if (!/^https?:\/\//i.test(clean)) return 'rejected';
  if (isRemoteLoopbackLink(clean, opts)) {
    const openBlocked = (): void => {
      mediaPreviewStore.openWorkbenchFile(buildLoopbackFailClosedTarget(clean, opts.title));
      routerStore.openWorkbenchTab('preview');
    };
    if (!opts.resolveRemoteLoopback) {
      openBlocked();
      return 'loopback_blocked';
    }
    void mintRemoteTargetPreviewUrl(clean, opts.ctx).then((minted) => {
      if (!minted?.url) return openBlocked();
      if (opts.onOpenPreviewUrl) return opts.onOpenPreviewUrl(minted.url, opts.title);
      mediaPreviewStore.openWorkbenchFile({
        path: '', name: (opts.title ?? '').trim() || clean, kind: 'html', url: minted.url,
        ...(opts.ctx?.projId ? { projId: opts.ctx.projId } : {}), ...(opts.ctx?.botId ? { botId: opts.ctx.botId } : {}),
        ...(opts.ctx?.convId ? { convId: opts.ctx.convId } : {}), ...(opts.ctx?.execDeviceId || opts.ctx?.deviceId ? { deviceId: opts.ctx.execDeviceId || opts.ctx.deviceId } : {}),
      });
      routerStore.openWorkbenchTab('preview');
    }).catch(() => openBlocked());
    return 'loopback_proxying';
  }
  if (opts.onOpenPreviewUrl) {
    opts.onOpenPreviewUrl(clean, opts.title);
    return 'preview_url';
  }
  opts.onOpenExternal?.(clean);
  return 'external';
}
