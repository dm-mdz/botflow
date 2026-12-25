<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import { isControlOnlyHost } from '../../rpc/host_bridge';
  import { clusterStore, formatDeviceLabel } from '../../stores/cluster.svelte';
  import type {
    VoiceProxyCandidate,
    VoiceProxyPolicy,
  } from '../../stores/voice_asr_config.svelte';

  interface Props {
    proxyDeviceId: string;
    proxyPolicy: VoiceProxyPolicy;
    activeProxyDeviceId: string;
    proxyCandidates: readonly VoiceProxyCandidate[];
    disabled?: boolean;
    onChangeProxyDevice: (deviceId: string) => void;
    onChangeProxyPolicy: (policy: VoiceProxyPolicy) => void;
  }

  let {
    proxyDeviceId,
    proxyPolicy,
    activeProxyDeviceId,
    proxyCandidates,
    disabled = false,
    onChangeProxyDevice,
    onChangeProxyPolicy,
  }: Props = $props();

  const controlOnly = $derived(isControlOnlyHost());

  const resolvedCandidates = $derived.by<VoiceProxyCandidate[]>(() => {
    if (proxyCandidates.length > 0) return [...proxyCandidates];
    return clusterStore
      .getDesktopComputeNodes()
      .filter((n) => n.botCap !== 'control_only')
      .map((n) => ({
        device_id: n.deviceId,
        name: formatDeviceLabel(n.deviceId, n),
        online: n.online,
        is_primary: n.isPrimary,
        is_local: n.isLocal,
        has_api_key: false,
        local_asr_ready: false,
      }));
  });

  function formatCandidateOptionLabel(item: VoiceProxyCandidate): string {
    const tags: string[] = [];
    if (item.is_local) tags.push(controlOnly ? t('当前连接') : t('本机'));
    if (item.is_primary) tags.push(t('主节点'));
    tags.push(item.online ? t('在线') : t('离线'));
    if (item.local_asr_ready) tags.push(t('本地就绪'));
    else if (item.has_api_key) tags.push(t('云端就绪'));
    const displayName =
      item.name === '当前连接电脑' || item.name === '本机电脑' ? t(item.name) : item.name;
    return `${displayName} (${tags.join(' · ')})`;
  }

  const activeProxyName = $derived.by(() => {
    const targetId = activeProxyDeviceId || proxyDeviceId;
    if (targetId) {
      const hit = resolvedCandidates.find((c) => c.device_id === targetId);
      if (hit) {
        return hit.name === '当前连接电脑' || hit.name === '本机电脑' ? t(hit.name) : hit.name;
      }
      const node = clusterStore.nodes.find((n) => n.deviceId === targetId);
      if (node) {
        const lbl = formatDeviceLabel(node.deviceId, node);
        return lbl === '当前连接电脑' || lbl === '本机电脑' ? t(lbl) : lbl;
      }
      return targetId;
    }
    const localNode = resolvedCandidates.find((c) => c.is_local) ?? resolvedCandidates.find((c) => c.online);
    if (localNode) {
      return localNode.name === '当前连接电脑' || localNode.name === '本机电脑'
        ? t(localNode.name)
        : localNode.name;
    }
    return controlOnly ? t('当前连接电脑') : t('本机电脑');
  });
</script>

<div class="bf-st-col bf-net-field" data-testid="settings-asr-proxy-section">
  <label class="bf-st-col bf-net-field">
    <span>{t('首选语音代理主机')}</span>
    <select
      class="bf-st-sel"
      data-testid="settings-asr-proxy-host"
      {disabled}
      value={proxyDeviceId}
      onchange={(ev) => onChangeProxyDevice((ev.currentTarget as HTMLSelectElement).value)}
    >
      <option value="">{t('自动选择在线电脑（推荐）')}</option>
      {#each resolvedCandidates as item (item.device_id)}
        <option value={item.device_id}>{formatCandidateOptionLabel(item)}</option>
      {/each}
    </select>
  </label>

  <label class="bf-st-row bf-asr-toggle">
    <div class="bf-st-meta">
      <span class="bf-st-lbl">{t('首选主机离线自动切换')}</span>
      <span class="bf-st-sub">
        {t('首选电脑离线或语音服务不可达时，自动通过其他在线电脑代理转写，外网设备经 Tailscale 虚拟局域网回连，绝不直连 ASR')}
      </span>
    </div>
    <input
      type="checkbox"
      class="bf-st-chk"
      data-testid="settings-asr-proxy-failover"
      {disabled}
      checked={proxyPolicy === 'auto_failover'}
      onchange={(ev) =>
        onChangeProxyPolicy((ev.currentTarget as HTMLInputElement).checked ? 'auto_failover' : 'pinned')}
    />
  </label>

  <div class="bf-st-sub" data-testid="settings-asr-active-proxy">
    {t('当前生效代理：{host}', { host: activeProxyName })}
  </div>
</div>
