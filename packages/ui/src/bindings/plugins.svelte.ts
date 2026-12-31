import { clientDiagRing, extractDiagErr } from '../lib/client_diag_ring';
import { rpcClient } from '../rpc/client';
import { hostBridge, isControlOnlyHost, type PluginManifestSummary } from '../rpc/host_bridge';

function normalizeRpcPluginManifest(raw: Record<string, unknown>, controlOnly: boolean): PluginManifestSummary | null {
  const id = String(raw.id ?? '').trim();
  if (!id) return null;
  const mode: 'static' | 'loopback' = raw.mode === 'static' ? 'static' : 'loopback';
  let entryUrl = String(raw.entryUrl ?? raw.entry_url ?? '').trim();
  let origin = String(raw.origin ?? '').trim();
  const loopbackPort = Number(raw.loopbackPort ?? raw.loopback_port ?? -1);
  if (mode === 'loopback' && ((loopbackPort === 0 && /:0(?:\/|$)/.test(entryUrl)) || controlOnly)) {
    entryUrl = '';
    origin = '';
  }
  return {
    id, name: String(raw.name ?? id), version: String(raw.version ?? '1.0.0'),
    description: String(raw.description ?? ''), origin, entryUrl,
    enabled: Boolean(raw.enabled), trusted: Boolean(raw.trusted), mode,
    ...(typeof raw.healthPath === 'string' ? { healthPath: raw.healthPath } : {}),
    hasCommand: Boolean(raw.hasCommand ?? raw.has_command),
    ...(typeof raw.icon === 'string' ? { icon: raw.icon } : {}),
  };
}

function recordPluginRpcFail(method: string, err: unknown, fallback: string): void {
  const { rc, err_name } = extractDiagErr(err, fallback);
  clientDiagRing.record('CLI_WS', 3, 'RPC_FAIL', { method, rc, err_name }, { coalesceKey: `${method}:${rc}` });
}

class PluginsStore {
  plugins = $state<PluginManifestSummary[]>([]);
  loaded = $state<boolean>(false);

  get enabledPlugins(): PluginManifestSummary[] { return this.plugins.filter((p) => p.enabled); }
  getById(id: string | null): PluginManifestSummary | undefined { return id ? this.plugins.find((p) => p.id === id) : undefined; }

  async refresh(): Promise<PluginManifestSummary[]> {
    const controlOnly = isControlOnlyHost();
    const hasHostList = typeof window !== 'undefined' && typeof window.bfHost?.pluginList === 'function';
    try {
      if (!controlOnly && hasHostList) {
        const list = await hostBridge.pluginList();
        this.plugins = Array.isArray(list) ? list : [];
      } else {
        const res = await rpcClient.call<{ plugins?: Record<string, unknown>[] }>('tool.plugin.list', {});
        const rows = Array.isArray(res?.plugins) ? res.plugins : [];
        this.plugins = rows
          .map((row) => normalizeRpcPluginManifest(row ?? {}, controlOnly))
          .filter((item): item is PluginManifestSummary => item !== null);
      }
    } catch (err) {
      if (controlOnly || !hasHostList) recordPluginRpcFail('tool.plugin.list', err, 'PLUGIN_LIST_FAIL');
      this.plugins = [];
    } finally {
      this.loaded = true;
    }
    return this.plugins;
  }

  patchEndpoint(pluginId: string, entryUrl: string, origin?: string): void {
    this.plugins = this.plugins.map((p) => (p.id === pluginId ? { ...p, entryUrl, origin: origin ?? p.origin } : p));
  }

  async togglePlugin(pluginId: string, enabled: boolean): Promise<boolean> {
    const controlOnly = isControlOnlyHost();
    const hasHostEnable = typeof window !== 'undefined' && typeof window.bfHost?.pluginEnable === 'function';
    if (!controlOnly && hasHostEnable) {
      const res = await hostBridge.pluginEnable(pluginId, enabled);
      if (res.ok) {
        this.plugins = this.plugins.map((p) => (p.id === pluginId ? { ...p, enabled } : p));
        return true;
      }
      return false;
    }
    try {
      const res = await rpcClient.call<{ ok?: boolean }>('tool.plugin.enable', { plugin_id: pluginId, enabled });
      if (res?.ok !== false) {
        this.plugins = this.plugins.map((p) => (p.id === pluginId ? { ...p, enabled } : p));
        return true;
      }
      return false;
    } catch (err) {
      recordPluginRpcFail('tool.plugin.enable', err, 'PLUGIN_ENABLE_FAIL');
      return false;
    }
  }

  reset(): void {
    this.plugins = [];
    this.loaded = false;
  }
}

export const pluginsStore = new PluginsStore();
