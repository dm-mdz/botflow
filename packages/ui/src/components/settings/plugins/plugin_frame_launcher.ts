/**
 * Managed loopback plugin launch helpers (RPC proxy + desktop host launcher) for PluginFramePane.svelte.
 */
import { clientDiagRing, extractDiagErr } from '../../../lib/client_diag_ring';
import { t } from '../../../lib/i18n/index.svelte';
import { callSettingsRpc } from '../../../bindings/actions/settings_rpc_actions';
import { getCoreEndpoints, hostBridge } from '../../../app/host_platform_adapter';
import { pluginsStore } from '../../../bindings/plugins.svelte';
import { resolvePluginIframeOrigin } from './plugin_frame_security';

export interface PluginLaunchOutcome {
  ok: boolean;
  url?: string;
  error?: string;
  stale?: boolean;
}

export function formatPluginLaunchError(rawError: string, targetId: string): string {
  if (/ENOENT|not found|cannot find|no such file|spawn|未安装/i.test(rawError)) {
    if (targetId.toLowerCase().includes('dao')) {
      return t('未检测到本机 dao 引擎，请先安装 dao CLI 并确认在 PATH 中后点击重试');
    }
    return t('未检测到插件所需的本机可执行程序，请先完成安装并确认在 PATH 中后点击重试');
  }
  return t('启动本机托管服务失败：{err}', { err: rawError });
}

export async function launchPluginViaControlRpc(
  targetId: string,
  isCurrentEpoch: () => boolean,
): Promise<PluginLaunchOutcome> {
  let res: { entryUrl?: string; origin?: string; proxy_entry_path?: string; error?: string };
  try {
    res = await callSettingsRpc('tool.plugin.launch', { plugin_id: targetId });
  } catch (err) {
    if (!isCurrentEpoch()) return { ok: false, stale: true };
    const { rc, err_name } = extractDiagErr(err, 'PLUGIN_LAUNCH_FAIL');
    clientDiagRing.record('CLI_WS', 3, 'RPC_FAIL', { method: 'tool.plugin.launch', rc, err_name }, { coalesceKey: `tool.plugin.launch:${rc}` });
    return { ok: false, error: formatPluginLaunchError(err instanceof Error ? err.message : String(err), targetId) };
  }
  if (!isCurrentEpoch()) return { ok: false, stale: true };
  if (res?.error) return { ok: false, error: formatPluginLaunchError(res.error, targetId) };

  const proxyPath = String(res?.proxy_entry_path ?? '').trim();
  let baseUrl = '';
  if (proxyPath.startsWith('/plugin/')) {
    try { baseUrl = new URL(proxyPath, getCoreEndpoints().apiBaseUrl).toString(); } catch { baseUrl = ''; }
  } else {
    clientDiagRing.record('CLI_WS', 4, 'PRIMARY_REDIRECT_FAIL', { method: 'tool.plugin.launch', reason: 'missing_proxy_path', err_name: 'NO_PROXY_PATH' }, { coalesceKey: `b3a_plugin_origin_${targetId}` });
    const direct = String(res?.entryUrl ?? '').trim();
    if (direct && resolvePluginIframeOrigin(direct).ok) baseUrl = direct;
  }
  const check = baseUrl ? resolvePluginIframeOrigin(baseUrl) : { ok: false as const, reason: '' };
  if (!check.ok) {
    clientDiagRing.record('CLI_WS', 4, 'PRIMARY_REDIRECT_FAIL', { method: 'tool.plugin.launch', reason: 'origin_denied', err_name: 'ORIGIN_DENIED' }, { coalesceKey: `b3a_plugin_origin_${targetId}` });
    return { ok: false, error: formatPluginLaunchError('invalid launch endpoint', targetId) };
  }
  pluginsStore.patchEndpoint(targetId, baseUrl, check.origin);
  return { ok: true, url: baseUrl };
}

export async function launchPluginViaDesktopHost(
  targetId: string,
  fallbackUrl: string,
  isCurrentEpoch: () => boolean,
): Promise<PluginLaunchOutcome> {
  try {
    const res = await hostBridge.pluginLaunch(targetId);
    if (!isCurrentEpoch()) return { ok: false, stale: true };
    if (res.error) return { ok: false, error: formatPluginLaunchError(res.error, targetId) };
    const nextUrl = res.entryUrl?.trim() || (res.port ? `http://127.0.0.1:${res.port}/` : fallbackUrl);
    const nextCheck = nextUrl ? resolvePluginIframeOrigin(nextUrl) : { ok: false as const, reason: '' };
    if (!nextCheck.ok) return { ok: false, error: formatPluginLaunchError('invalid launch endpoint', targetId) };
    pluginsStore.patchEndpoint(targetId, nextUrl, res.origin?.trim() || nextCheck.origin);
    await pluginsStore.refresh().catch(() => undefined);
    if (!isCurrentEpoch()) return { ok: false, stale: true };
    return { ok: true, url: nextUrl };
  } catch (err) {
    if (!isCurrentEpoch()) return { ok: false, stale: true };
    return { ok: false, error: formatPluginLaunchError(err instanceof Error ? err.message : String(err), targetId) };
  }
}
