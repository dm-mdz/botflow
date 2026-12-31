import { t } from '../../../lib/i18n/index.svelte';
import type { PluginManifestSummary } from '../../../app/host_platform_adapter';
import { pluginsStore } from '../../../bindings/plugins.svelte';
import type { IconName } from '../../common';
import {
  parseAllowedPluginUrl,
  type PluginConnectionMode,
  type PluginMode,
  type PluginPermission,
} from './plugin_frame_security';

export type PluginStatus = 'ready' | 'running' | 'starting' | 'stopped' | 'untrusted' | 'invalid' | 'failed';

export interface PluginViewItem {
  id: string;
  name: string;
  label: string;
  version: string;
  description: string;
  icon: IconName;
  mode: PluginMode;
  connectionMode: PluginConnectionMode;
  status: PluginStatus;
  trusted: boolean;
  verified: boolean;
  enabled: boolean;
  hasCommand: boolean;
  url: string;
  defaultUrl: string;
  origin: string;
  remoteUrl?: string;
  healthPath: string;
  permissions: readonly PluginPermission[];
  cspReloadRequired?: boolean;
  error?: string;
  errorCode?: string;
}

export function resolvePluginIcon(pluginIdOrIcon: string): IconName {
  const low = pluginIdOrIcon.toLowerCase();
  if (low === 'dao' || low.endsWith('.dao')) return 'dao';
  if (low === 'dao-botflow' || low.includes('botflow')) return 'dao-botflow';
  if (low === 'dao-video' || low.includes('video')) return 'dao-video';
  if (low === 'dao-novel' || low.includes('novel')) return 'dao-novel';
  if (low === 'dao-ops' || low.includes('ops')) return 'dao-ops';
  if (low === 'dao-code' || low.includes('code')) return 'dao-code';
  return 'blocks';
}

export function toPluginViewItem(manifest: PluginManifestSummary): PluginViewItem {
  const mode: PluginMode =
    manifest.mode === 'static' || manifest.mode === 'loopback'
      ? manifest.mode
      : manifest.entryUrl.startsWith('bfplugin://')
        ? 'static'
        : 'loopback';
  const isStatic = mode === 'static';
  const parsedLoopback = !isStatic ? parseAllowedPluginUrl(manifest.entryUrl) : null;
  const connectionMode: PluginConnectionMode =
    parsedLoopback && !parsedLoopback.isLoopback ? 'remote' : 'local';
  const hasLiveUrl = Boolean(manifest.entryUrl?.trim());
  const status: PluginStatus = !manifest.trusted
    ? 'untrusted'
    : manifest.enabled
      ? isStatic || !hasLiveUrl
        ? 'ready'
        : 'running'
      : 'stopped';
  const rawHealth = typeof manifest.healthPath === 'string' ? manifest.healthPath.trim() : '';
  const healthPath = rawHealth ? (rawHealth.startsWith('/') ? rawHealth : `/${rawHealth}`) : '/health';
  const icon = resolvePluginIcon(manifest.icon?.trim() ? manifest.icon : manifest.id);

  return {
    id: manifest.id,
    name: manifest.name,
    label: manifest.name,
    version: manifest.version || '1.0.0',
    description: manifest.description || '',
    icon,
    mode,
    connectionMode,
    status,
    trusted: manifest.trusted,
    verified: manifest.trusted,
    enabled: manifest.enabled,
    hasCommand: manifest.hasCommand === true,
    url: manifest.entryUrl,
    defaultUrl: manifest.entryUrl,
    origin: manifest.origin || manifest.entryUrl,
    healthPath,
    permissions: manifest.trusted ? ['context:read'] : [],
  };
}

export function formatPluginModeLabel(p: PluginViewItem): string {
  if (p.mode === 'static') return t('静态 (static)');
  if (p.connectionMode === 'remote') return t('远端服务器 (remote)');
  return p.hasCommand ? t('本机托管 (loopback)') : t('外置 (loopback)');
}

export function formatPluginStartLabel(p: PluginViewItem): string {
  if (p.connectionMode === 'remote') return p.trusted ? t('连接') : t('授信并连接');
  return p.trusted ? t('启用') : t('授信并启用');
}

export function pluginStatusBadgeClass(status: PluginStatus): string {
  if (status === 'running') return 'is-ok';
  if (status === 'ready' || status === 'starting' || status === 'stopped') return 'is-warn';
  return 'is-err';
}

export async function togglePluginFromHost(
  pluginId: string,
  enabled: boolean,
): Promise<{ ok: boolean; error?: string }> {
  try {
    const ok = await pluginsStore.togglePlugin(pluginId, enabled);
    if (!ok) return { ok: false, error: enabled ? t('启用插件失败') : t('停用插件失败') };
    return { ok: true };
  } catch (err) {
    return { ok: false, error: err instanceof Error ? err.message : t('插件状态更新失败') };
  }
}
