<script lang="ts">
  import './quota_panel_shared.css';
  import { isEn } from '../../lib/i18n/index.svelte';
  import { formatDeviceLabel, type ClusterNode } from '../../bindings/cluster.svelte';
  import OsBrandIcon from './OsBrandIcon.svelte';
  import UiIcon from './UiIcon.svelte';

  interface Props {
    desktopNodes: readonly ClusterNode[];
    selectedNode: ClusterNode | null;
    activeDeviceId: string;
    showHostSwitcher: boolean;
    localHostPill: string;
    hostMenuOpen: boolean;
    onToggleMenu: () => void;
    onSelectHost: (devId: string) => void;
  }

  let {
    desktopNodes,
    selectedNode,
    activeDeviceId,
    showHostSwitcher,
    localHostPill,
    hostMenuOpen,
    onToggleMenu,
    onSelectHost,
  }: Props = $props();
</script>

{#if showHostSwitcher && selectedNode}
  <div class="bf-qp-host-bar">
    <button
      type="button"
      class="bf-qp-host-btn"
      data-testid="quota-host-switcher-btn"
      aria-label={isEn()
        ? `Switch quota host (${formatDeviceLabel(selectedNode.deviceId, selectedNode)})`
        : `切换额度主机（${formatDeviceLabel(selectedNode.deviceId, selectedNode)}）`}
      aria-expanded={hostMenuOpen ? 'true' : 'false'}
      onclick={onToggleMenu}
    >
      <span class="bf-qp-host-dot is-online"></span>
      <OsBrandIcon node={selectedNode} size={13} />
      <span class="bf-qp-host-name">{formatDeviceLabel(selectedNode.deviceId, selectedNode)}</span>
      {#if selectedNode.isLocal}
        <span class="bf-qp-host-pill">{localHostPill}</span>
      {/if}
      <span class="bf-qp-host-chev" class:is-open={hostMenuOpen}>
        <UiIcon name="chevron-down" size={12} />
      </span>
    </button>
    {#if hostMenuOpen}
      <div
        class="bf-qp-host-list"
        role="radiogroup"
        aria-label={isEn() ? 'Select quota host' : '选择额度主机'}
        data-testid="quota-host-list"
      >
        {#each desktopNodes as node (node.deviceId)}
          {@const checked = node.deviceId === activeDeviceId}
          <button
            type="button"
            role="radio"
            aria-checked={checked ? 'true' : 'false'}
            class="bf-qp-host-opt"
            class:is-selected={checked}
            data-testid="quota-host-opt-{node.deviceId}"
            onclick={() => onSelectHost(node.deviceId)}
          >
            <span class="bf-qp-host-dot is-online"></span>
            <OsBrandIcon {node} size={13} />
            <span class="bf-qp-host-name">{formatDeviceLabel(node.deviceId, node)}</span>
            {#if node.isLocal}
              <span class="bf-qp-host-pill">{localHostPill}</span>
            {/if}
            {#if checked}
              <span class="bf-qp-host-check"><UiIcon name="check" size={12} /></span>
            {/if}
          </button>
        {/each}
      </div>
    {/if}
  </div>
{/if}
