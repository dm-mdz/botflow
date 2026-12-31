import { t } from '../../../lib/i18n/index.svelte';
import { getCoreEndpoints } from '../../../app/host_platform_adapter';

const MIN_UNPRIVILEGED_PORT = 1024;
const MAX_PORT = 65535;
const STRICT_IPV4_RE = /^(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})$/;
const ALLOWED_PLUGIN_URL_RE = /^(https?):\/\/([A-Za-z0-9.-]+):(\d{1,5})(\/[^\s?#\\]*)?$/i;

export type PluginMode = 'static' | 'loopback';
export type PluginConnectionMode = 'local' | 'remote';
export type PluginPermission = 'context:read' | string;

export interface ParsedAllowedPluginUrl {
  readonly origin: string;
  readonly url: string;
  readonly host: string;
  readonly port: number;
  readonly isLoopback: boolean;
}

export interface PluginOriginCheckOk {
  ok: true;
  origin: string;
}

export interface PluginOriginCheckFail {
  ok: false;
  reason: string;
}

export type PluginOriginCheckResult = PluginOriginCheckOk | PluginOriginCheckFail;

export interface PluginContextPayload {
  type: 'bf:context:update';
  protocolVersion: 1;
  pluginId: string;
  projId: string | null;
  projName: string | null;
  projPath: string | null;
  theme: 'light' | 'dark';
  locale: string;
}

function parseStrictIpv4Octets(host: string): readonly [number, number, number, number] | null {
  const m = STRICT_IPV4_RE.exec(host);
  if (!m) return null;
  const parts = [m[1]!, m[2]!, m[3]!, m[4]!];
  const nums: number[] = [];
  for (const part of parts) {
    if (part.length > 1 && part.startsWith('0')) return null;
    const val = Number(part);
    if (!Number.isInteger(val) || val < 0 || val > 255) return null;
    nums.push(val);
  }
  return [nums[0]!, nums[1]!, nums[2]!, nums[3]!];
}

export function isAllowedPrivateOrLoopbackHost(host: string): boolean {
  const lower = host.toLowerCase();
  if (lower === '127.0.0.1' || lower === 'localhost') return true;
  const octets = parseStrictIpv4Octets(lower);
  if (!octets) return false;
  const [a, b] = octets;
  if (a === 10) return true;
  if (a === 172 && b >= 16 && b <= 31) return true;
  if (a === 192 && b === 168) return true;
  if (a === 100 && b >= 64 && b <= 127) return true;
  return false;
}

function parsePrimaryCorePluginProxyUrl(raw: string): ParsedAllowedPluginUrl | null {
  const trimmed = raw.trim();
  if (!trimmed) return null;
  let parsed: URL;
  try {
    parsed = new URL(trimmed);
  } catch {
    return null;
  }
  if (parsed.protocol !== 'http:' && parsed.protocol !== 'https:') return null;
  if (parsed.username !== '' || parsed.password !== '') return null;
  if (parsed.search !== '' || parsed.hash !== '') return null;
  if (!parsed.pathname.startsWith('/plugin/')) return null;

  let primaryUrl: URL;
  try {
    primaryUrl = new URL(getCoreEndpoints().apiBaseUrl);
  } catch {
    return null;
  }
  if (parsed.origin !== primaryUrl.origin) return null;

  const host = parsed.hostname.toLowerCase();
  const port = parsed.port ? Number(parsed.port) : parsed.protocol === 'https:' ? 443 : 80;
  if (!Number.isInteger(port) || port <= 0 || port > MAX_PORT) return null;
  const isLoopback = host === '127.0.0.1' || host === 'localhost';
  return {
    origin: parsed.origin,
    url: `${parsed.origin}${parsed.pathname}`,
    host,
    port,
    isLoopback,
  };
}

export function parseAllowedPluginUrl(raw: string): ParsedAllowedPluginUrl | null {
  const trimmed = raw.trim();
  const match = ALLOWED_PLUGIN_URL_RE.exec(trimmed);
  if (!match) return parsePrimaryCorePluginProxyUrl(trimmed);
  const protoRaw = match[1]!.toLowerCase();
  const hostRaw = match[2]!.toLowerCase();
  const portRaw = match[3]!;
  if (portRaw.startsWith('0')) return null;
  if (!isAllowedPrivateOrLoopbackHost(hostRaw)) return parsePrimaryCorePluginProxyUrl(trimmed);
  const port = Number(portRaw);
  if (!Number.isInteger(port) || port < MIN_UNPRIVILEGED_PORT || port > MAX_PORT) {
    return parsePrimaryCorePluginProxyUrl(trimmed);
  }

  let parsed: URL;
  try {
    parsed = new URL(trimmed);
  } catch {
    return null;
  }
  if (parsed.protocol !== `${protoRaw}:`) return null;
  if (parsed.username !== '' || parsed.password !== '') return null;
  if (parsed.search !== '' || parsed.hash !== '') return null;
  if (parsed.hostname.toLowerCase() !== hostRaw) return null;
  if (parsed.port !== String(port)) return null;

  const origin = `${protoRaw}://${hostRaw}:${port}`;
  const pathPart = parsed.pathname && parsed.pathname !== '/' ? parsed.pathname : '';
  const isLoopback = hostRaw === '127.0.0.1' || hostRaw === 'localhost';
  if (isLoopback && protoRaw !== 'http') return parsePrimaryCorePluginProxyUrl(trimmed);
  return { origin, url: `${origin}${pathPart}`, host: hostRaw, port, isLoopback };
}

export function getHostWindowOrigin(): string {
  if (typeof window !== 'undefined' && window.location?.origin) {
    return window.location.origin;
  }
  return 'botflow://app';
}

export function resolvePluginIframeOrigin(
  rawUrl: string,
  hostOrigin: string = getHostWindowOrigin(),
): PluginOriginCheckResult {
  let parsed: URL;
  try {
    parsed = new URL(rawUrl);
  } catch {
    return { ok: false, reason: t('插件入口 URL 无效，已阻止加载') };
  }
  if (parsed.protocol === 'botflow:') {
    return { ok: false, reason: t('安全拦截：禁止在插件容器内挂载宿主 botflow:// 源') };
  }
  if (parsed.protocol === 'bfplugin:' && parsed.hostname.length > 0) {
    const origin = `${parsed.protocol}//${parsed.host}`;
    if (origin === hostOrigin || origin === 'botflow://app') {
      return { ok: false, reason: t('安全拦截：插件源与宿主同源，已阻止同源提权挂载') };
    }
    return { ok: true, origin };
  }
  const primaryProxy = parsePrimaryCorePluginProxyUrl(rawUrl);
  if (primaryProxy) {
    if (primaryProxy.origin === hostOrigin || primaryProxy.origin === 'botflow://app') {
      return { ok: false, reason: t('安全拦截：插件源与宿主同源，已阻止同源提权挂载') };
    }
    return { ok: true, origin: primaryProxy.origin };
  }
  const allowed = parseAllowedPluginUrl(rawUrl);
  const isAllowedHttpPlugin =
    allowed !== null && (!allowed.isLoopback || parsed.protocol === 'http:');
  if (!isAllowedHttpPlugin) {
    return {
      ok: false,
      reason: t('安全拦截：仅允许 bfplugin:// 静态源、本机回环 HTTP 源或局域网/虚拟专网内网 IPv4 源'),
    };
  }
  const origin = allowed.origin;
  if (origin === hostOrigin || origin === 'botflow://app') {
    return { ok: false, reason: t('安全拦截：插件源与宿主同源，已阻止同源提权挂载') };
  }
  return { ok: true, origin };
}

export function isAllowedPluginEntryUrl(rawUrl: string, expectedPluginId?: string): boolean {
  const res = resolvePluginIframeOrigin(rawUrl);
  if (!res.ok) return false;
  if (expectedPluginId && rawUrl.startsWith('bfplugin://')) {
    try {
      const parsed = new URL(rawUrl);
      return parsed.hostname.toLowerCase() === expectedPluginId.toLowerCase();
    } catch {
      return false;
    }
  }
  return true;
}

export function buildPluginEmbedUrl(
  entryUrl: string,
  opts?: { theme?: string; projId?: number | string | null; reloadSeq?: number },
): string {
  try {
    const parsed = new URL(entryUrl);
    parsed.searchParams.set('embed', '1');
    if (opts?.theme) parsed.searchParams.set('theme', opts.theme);
    if (opts?.projId !== undefined && opts?.projId !== null && String(opts.projId) !== '') {
      parsed.searchParams.set('proj_id', String(opts.projId));
    }
    if (opts?.reloadSeq && opts.reloadSeq > 0) {
      parsed.searchParams.set('r', String(opts.reloadSeq));
    }
    return parsed.toString();
  } catch {
    return entryUrl;
  }
}

export function computePluginSandbox(
  mode: PluginMode,
  permissions: readonly PluginPermission[],
  crossOriginOk: boolean,
): string {
  const canReadContext = crossOriginOk && permissions.includes('context:read');
  if (mode === 'static') {
    return canReadContext ? 'allow-scripts allow-same-origin' : 'allow-scripts';
  }
  return canReadContext
    ? 'allow-scripts allow-forms allow-same-origin'
    : 'allow-scripts allow-forms';
}

export function canDispatchPluginContext(
  plugin: {
    verified: boolean;
    permissions: readonly PluginPermission[];
    origin?: string | null;
    url?: string;
    defaultUrl?: string;
  },
  expectedOrigin: string | null,
  hostOrigin: string = getHostWindowOrigin(),
): boolean {
  if (!plugin.verified) return false;
  if (!plugin.permissions.includes('context:read')) return false;
  if (!expectedOrigin || expectedOrigin === 'null' || expectedOrigin === hostOrigin) return false;
  if (expectedOrigin === 'botflow://app') return false;
  if (plugin.origin !== undefined && plugin.origin !== expectedOrigin) return false;
  if (
    plugin.url !== undefined &&
    plugin.defaultUrl !== undefined &&
    plugin.url !== plugin.defaultUrl
  ) {
    return false;
  }
  return true;
}

export function isValidPluginReadyEvent(
  ev: MessageEvent,
  expectedWindow: Window | null,
  expectedOrigin: string | null,
): boolean {
  if (!expectedWindow || !expectedOrigin) return false;
  if (ev.source !== expectedWindow || ev.origin !== expectedOrigin) return false;
  if (typeof ev.data !== 'object' || ev.data === null) return false;
  const msg = ev.data as Record<string, unknown>;
  return msg.type === 'bf:plugin:ready' && msg.protocolVersion === 1;
}

export function buildPluginContextMessage(input: {
  pluginId: string;
  projId: string | null;
  projName: string | null;
  projPath: string | null;
  theme: 'light' | 'dark';
  locale: string;
}): PluginContextPayload {
  return {
    type: 'bf:context:update',
    protocolVersion: 1,
    pluginId: input.pluginId,
    projId: input.projId,
    projName: input.projName,
    projPath: input.projPath,
    theme: input.theme,
    locale: input.locale,
  };
}

export async function probeLoopbackHealth(
  url: string,
  healthPath = '/health',
  timeoutMs = 3000,
): Promise<'online' | 'offline'> {
  const controller = new AbortController();
  const timer = setTimeout(() => controller.abort(), timeoutMs);
  try {
    const res = await fetch(`${url.replace(/\/$/, '')}${healthPath}`, {
      method: 'GET',
      cache: 'no-store',
      signal: controller.signal,
    });
    return res.ok || res.status === 401 ? 'online' : 'offline';
  } catch {
    return 'offline';
  } finally {
    clearTimeout(timer);
  }
}

export type PluginStateCardKind =
  | 'origin-blocked'
  | 'csp-reload'
  | 'starting'
  | 'blocked'
  | 'offline';

export function derivePluginFrameFlags(
  plugin: {
    mode: PluginMode;
    connectionMode?: PluginConnectionMode;
    hasCommand?: boolean;
    status: string;
    trusted: boolean;
    verified: boolean;
    url: string;
    defaultUrl: string;
  } | null,
  ctrlBusy: boolean,
): {
  isHostVerifiedRunning: boolean;
  isStartingState: boolean;
  isBlockedState: boolean;
} {
  const isHostVerifiedRunning = Boolean(
    plugin &&
      plugin.mode === 'loopback' &&
      !plugin.hasCommand &&
      plugin.status === 'running' &&
      plugin.verified &&
      (plugin.connectionMode === 'remote' || plugin.url === plugin.defaultUrl),
  );
  const isStartingState = Boolean(
    plugin && (plugin.status === 'starting' || (ctrlBusy && plugin.trusted)),
  );
  const isBlockedState = Boolean(
    plugin &&
      !isStartingState &&
      (plugin.status === 'untrusted' ||
        plugin.status === 'invalid' ||
        plugin.status === 'failed' ||
        plugin.status === 'stopped'),
  );
  return { isHostVerifiedRunning, isStartingState, isBlockedState };
}

export function resolvePluginStateCardKind(
  originOk: boolean,
  flags: { isStartingState: boolean; isBlockedState: boolean },
  probeStatus: 'checking' | 'online' | 'offline',
  cspReloadRequired = false,
): PluginStateCardKind | null {
  if (!originOk) return 'origin-blocked';
  if (flags.isStartingState) return 'starting';
  if (flags.isBlockedState) return 'blocked';
  if (cspReloadRequired) return 'csp-reload';
  if (probeStatus === 'offline') return 'offline';
  return null;
}
