<script lang="ts">
  import { resolveDeviceIcon } from '../../../lib/device_icon';
  import { t } from '../../../lib/i18n/index.svelte';
  import { isControlOnlyHost } from '../../../app/host_platform_adapter';
  import { formatDeviceLabel, type ClusterNode } from '../../../bindings/cluster.svelte';
  import { OsBrandIcon, UiIcon } from '../../common';
  import DeviceRemoteDeskPopover from './DeviceRemoteDeskPopover.svelte';

  export type DeviceConnectMode = 'remote' | 'terminal';

  interface Props {
    node: ClusterNode;
    managed: boolean;
    isCurrent?: boolean;
    isPrimaryNode?: boolean;
    canSetPrimary?: boolean;
    pendingPrimary?: boolean;
    saving?: boolean;
    popoverOpen?: boolean;
    onToggleManaged: (node: ClusterNode, checked: boolean) => void;
    onConnect: (node: ClusterNode, mode: DeviceConnectMode) => void;
    onSetPrimary?: (node: ClusterNode) => void;
    onPopoverOpenChange?: (deviceId: string, open: boolean) => void;
  }

  let {
    node,
    managed,
    isCurrent = false,
    isPrimaryNode = node.isPrimary,
    canSetPrimary = false,
    pendingPrimary = false,
    saving = false,
    popoverOpen: controlledPopoverOpen,
    onToggleManaged,
    onConnect,
    onSetPrimary,
    onPopoverOpenChange,
  }: Props = $props();

  const controlOnly = $derived(isControlOnlyHost());
  const label = $derived(formatDeviceLabel(node.deviceId, node));
  const displayName = $derived.by(() => {
    if (controlOnly && (label === '本机电脑' || label === '本机')) return t('当前连接电脑');
    if (label === '当前连接电脑') return t('当前连接电脑');
    if (label === '本机电脑') return t('本机电脑');
    return label;
  });
  const headless = $derived.by(() => {
    if (node.headless === true) return true;
    const text = `${node.osLabel ?? ''} ${node.platform ?? ''} ${node.deviceType ?? ''}`.toLowerCase();
    return /\bheadless\b|\bno[-_\s]?gui\b/.test(text);
  });

  const cardIcon = $derived.by<'laptop' | 'monitor' | 'server'>(() => {
    if (headless) return 'server';
    const resolved = resolveDeviceIcon(node);
    if (resolved === 'laptop') return 'laptop';
    if (resolved === 'server') return 'server';
    return 'monitor';
  });

  const osTag = $derived(node.osLabel === '桌面端' ? t('桌面端') : node.osLabel);
  const channelTag = $derived.by(() => {
    const addr = node.addrLan?.trim() ?? '';
    return addr ? 'LAN' : '';
  });
  const onlineTag = $derived(
    node.online ? (node.rttMs > 0 ? `${node.rttMs}ms` : t('在线')) : t('离线'),
  );
  const primaryMetaTag = $derived(controlOnly && node.isLocal && node.isPrimary ? t('主节点') : '');
  const metaTitle = $derived(
    [osTag, primaryMetaTag, channelTag, onlineTag].filter(Boolean).join(' · '),
  );
  const connectMode = $derived<DeviceConnectMode>(headless ? 'terminal' : 'remote');
  let localPopoverOpen = $state(false);
  let moreBtnEl = $state<HTMLButtonElement | null>(null);
  const effectivePopoverOpen = $derived(
    controlledPopoverOpen !== undefined ? controlledPopoverOpen : localPopoverOpen,
  );
  function setPopoverOpen(next: boolean): void {
    if (onPopoverOpenChange) onPopoverOpenChange(node.deviceId, next);
    else localPopoverOpen = next;
  }
</script>

<article
  class="bf-dev-sq"
  class:is-current={isCurrent}
  class:is-managed={managed}
  class:is-offline={!node.online}
  data-is-current={isCurrent ? 'true' : 'false'}
  data-device-id={node.deviceId}
  data-managed-device-id={node.deviceId}
  data-testid="device-square-card-{node.deviceId}"
>
  <div class="bf-dev-sq-top">
    <span class="bf-dev-sq-status" title={onlineTag}>
      <span class="bf-dev-sq-dot" class:is-online={node.online} aria-hidden="true"></span>
      {#if isPrimaryNode}
        <span
          class="bf-dev-sq-chip is-primary"
          data-testid="device-primary-badge-{node.deviceId}"
        >{t('主设备')}</span>
      {/if}
      {#if node.isLocal}
        {#if controlOnly}
          <span
            class="bf-dev-sq-chip"
            data-testid="device-connected-chip-{node.deviceId}"
            title={node.isPrimary ? t('当前连接的核心主节点') : t('当前连接的核心节点')}
          >{t('当前连接')}</span>
        {:else}
          <span class="bf-dev-sq-chip">{t('本机')}</span>
        {/if}
      {:else if controlOnly && node.isPrimary}
        <span class="bf-dev-sq-chip" data-testid="device-primary-chip-{node.deviceId}">{t('主节点')}</span>
      {:else if headless}
        <span class="bf-dev-sq-chip">SSH</span>
      {/if}
    </span>

    <span class="bf-dev-sq-top-acts">
      {#if isCurrent}
        <span
          class="bf-dev-sq-running-badge"
          data-testid="device-running-host-badge-{node.deviceId}"
          title={t('当前 Bot 运行在此主机，默认已授权')}
        >
          {t('运行主机')}
        </span>
      {:else}
        <label class="bf-dev-sq-chk-wrap" title={t('允许当前 Bot 远程操控此设备')}>
          <input
            type="checkbox"
            class="bf-dev-sq-chk"
            checked={managed}
            disabled={saving}
            aria-label={t('纳管设备 {name}', { name: displayName })}
            data-testid="device-managed-chk-{node.deviceId}"
            onchange={(ev) =>
              onToggleManaged(node, (ev.currentTarget as HTMLInputElement).checked)}
          />
        </label>
      {/if}
      <button
        bind:this={moreBtnEl}
        type="button"
        class="bf-dev-sq-more-btn"
        aria-label={t('远程桌面设置')}
        data-testid="desktop-device-more-{node.deviceId}"
        onclick={(ev) => {
          ev.stopPropagation();
          setPopoverOpen(!effectivePopoverOpen);
        }}
      >
        <UiIcon name="more-horizontal" size={14} />
      </button>
    </span>
  </div>

  <div class="bf-dev-sq-body">
    <span class="bf-dev-sq-icon" class:is-online={node.online} aria-hidden="true">
      <UiIcon name={cardIcon} size={24} strokeWidth={1.75} />
    </span>
    <div class="bf-dev-sq-name" title={displayName}>{displayName}</div>
    <div class="bf-dev-sq-meta" title={metaTitle}>
      <OsBrandIcon {node} size={13} />
      <span>{osTag}</span>
      {#if primaryMetaTag}
        <span aria-hidden="true">·</span>
        <span data-testid="device-primary-meta-{node.deviceId}">{primaryMetaTag}</span>
      {/if}
      {#if channelTag}
        <span aria-hidden="true">·</span>
        <span class="bf-dev-sq-chan" data-testid="device-channel-tag-{node.deviceId}">{channelTag}</span>
      {/if}
      <span aria-hidden="true">·</span>
      <span class="bf-dev-sq-state" class:is-online={node.online}>{onlineTag}</span>
    </div>
  </div>

  {#if !node.isLocal || controlOnly || (canSetPrimary && onSetPrimary)}
    <div class="bf-dev-sq-foot">
      {#if !node.isLocal || controlOnly}
        <button
          type="button"
          class="bf-dev-sq-btn"
          disabled={!node.online}
          title={!node.online ? t('设备离线') : t('远程控制连接')}
          data-testid="device-connect-btn-{node.deviceId}"
          data-connect-mode={connectMode}
          onclick={() => onConnect(node, connectMode)}
        >
          <UiIcon name={headless ? 'terminal' : 'monitor'} size={13} />
          <span>{t('远程控制连接')}</span>
        </button>
      {/if}
      {#if canSetPrimary && onSetPrimary}
        <button
          type="button"
          class="bf-dev-sq-btn is-pri-act"
          disabled={pendingPrimary}
          aria-label={t('设为主设备')}
          data-testid="device-set-primary-btn-{node.deviceId}"
          onclick={() => onSetPrimary?.(node)}
        >
          <span>{pendingPrimary ? t('切主中…') : t('设为主设备')}</span>
        </button>
      {/if}
    </div>
  {/if}
</article>

<DeviceRemoteDeskPopover
  {node}
  open={effectivePopoverOpen}
  anchorEl={moreBtnEl}
  onClose={() => setPopoverOpen(false)}
/>

<style>
  .bf-dev-sq {
    min-width: 0; min-height: 162px; height: auto; padding: 10px 10px 11px; border-radius: var(--radius-md);
    background: var(--color-surface-card); border: 1px solid var(--color-border-subtle);
    display: flex; flex-direction: column; justify-content: flex-start; gap: 8px;
    box-sizing: border-box; isolation: isolate; transition: border-color 0.16s ease, box-shadow 0.16s ease;
  }
  @media (hover: hover) and (pointer: fine) {
    .bf-dev-sq:hover { border-color: var(--color-border-strong); box-shadow: var(--shadow-card); }
  }
  .bf-dev-sq.is-managed { border-color: color-mix(in srgb, var(--color-accent) 42%, var(--color-border-subtle)); }
  .bf-dev-sq.is-current { border-color: color-mix(in srgb, var(--color-accent) 62%, var(--color-border-subtle)); }
  .bf-dev-sq.is-offline { opacity: 0.72; }
  .bf-dev-sq-top {
    display: flex;
    align-items: flex-start;
    justify-content: space-between;
    flex-wrap: wrap;
    row-gap: 4px;
    column-gap: 6px;
    width: 100%;
    min-width: 0;
    min-height: 20px;
    flex-shrink: 0;
  }
  .bf-dev-sq-top-acts { display: inline-flex; align-items: center; gap: 4px; margin-left: auto; flex-shrink: 0; }
  .bf-dev-sq-more-btn {
    width: 22px; height: 22px; padding: 0; border-radius: var(--radius-sm);
    border: 1px solid transparent; background: transparent; color: var(--color-text-muted);
    display: inline-flex; align-items: center; justify-content: center; cursor: pointer;
  }
  @media (hover: hover) and (pointer: fine) {
    .bf-dev-sq-more-btn:hover { background: var(--color-surface-hover); color: var(--color-text-primary); border-color: var(--color-border-subtle); }
  }
  .bf-dev-sq-status { display: inline-flex; align-items: center; flex-wrap: wrap; gap: 5px; flex: 1 1 auto; min-width: 0; }
  .bf-dev-sq-dot { width: 7px; height: 7px; border-radius: var(--radius-pill); background: var(--color-text-muted); flex-shrink: 0; }
  .bf-dev-sq-dot.is-online { background: var(--color-success); }
  .bf-dev-sq-chip {
    font-size: 0.64rem; font-weight: 600; padding: 1px 5px; border-radius: var(--radius-pill);
    background: var(--color-surface-elevated); color: var(--color-text-muted); white-space: nowrap;
  }
  .bf-dev-sq-running-badge {
    font-size: 0.64rem; font-weight: 600; padding: 2px 7px; border-radius: var(--radius-pill);
    background: var(--color-accent-subtle); color: var(--color-accent);
    border: 1px solid color-mix(in srgb, var(--color-accent) 36%, transparent); white-space: nowrap; flex-shrink: 0;
  }
  .bf-dev-sq-chk-wrap { display: inline-flex; align-items: center; justify-content: center; cursor: pointer; flex-shrink: 0; }
  .bf-dev-sq-chk { width: 15px; height: 15px; margin: 0; accent-color: var(--color-accent); cursor: pointer; }
  .bf-dev-sq-chk:disabled { cursor: default; opacity: 0.7; }
  .bf-dev-sq-body {
    flex: 1 0 auto; width: 100%; min-width: 0; display: flex; flex-direction: column;
    align-items: center; justify-content: flex-start; text-align: center; gap: 6px; padding: 4px 0 2px;
  }
  .bf-dev-sq-icon {
    width: 38px; height: 38px; border-radius: var(--radius-md); background: var(--color-surface-elevated);
    border: 1px solid var(--color-border-subtle); color: var(--color-text-secondary);
    display: inline-flex; align-items: center; justify-content: center; flex-shrink: 0;
  }
  .bf-dev-sq-icon.is-online { color: var(--color-text-primary); }
  .bf-dev-sq-name {
    width: 100%; flex-shrink: 0; font-size: 0.8rem; font-weight: 600; line-height: 1.45; min-height: 1.45em;
    padding-block: 1px; color: var(--color-text-primary); overflow: hidden; text-overflow: ellipsis; white-space: nowrap;
  }
  .bf-dev-sq-meta {
    display: inline-flex; align-items: center; justify-content: center; gap: 4px; flex-shrink: 0; max-width: 100%;
    font-size: 0.68rem; line-height: 1.35; min-height: 1.35em; color: var(--color-text-muted);
    white-space: nowrap; overflow: hidden; text-overflow: ellipsis;
  }
  .bf-dev-sq-state.is-online { color: var(--color-success); font-family: var(--font-mono); }
  .bf-dev-sq-chip.is-primary { background: var(--color-accent-subtle); color: var(--color-accent); }
  .bf-dev-sq-foot {
    display: flex;
    flex-direction: column;
    gap: 5px;
    margin-top: auto;
    flex-shrink: 0;
    min-width: 0;
    width: 100%;
  }
  .bf-dev-sq-btn {
    width: 100%; min-width: 0; min-height: 30px; padding: 5px 8px; border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-subtle); background: var(--color-surface-elevated);
    color: var(--color-text-primary); font-size: 0.72rem; font-weight: 500; line-height: 1.25;
    display: inline-flex; align-items: center; justify-content: center; gap: 5px; cursor: pointer;
    white-space: nowrap; word-break: keep-all; overflow: hidden; text-overflow: ellipsis;
    transition: background 0.14s ease, border-color 0.14s ease, color 0.14s ease;
  }
  @media (hover: hover) and (pointer: fine) {
    .bf-dev-sq-btn:hover:not(:disabled) { border-color: var(--color-accent); background: var(--color-accent-subtle); color: var(--color-accent); }
  }
  .bf-dev-sq-btn:disabled { opacity: 0.45; cursor: not-allowed; }
</style>
