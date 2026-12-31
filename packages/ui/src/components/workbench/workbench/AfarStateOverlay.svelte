<script lang="ts">
  import { t } from '../../../lib/i18n/index.svelte';
  import { UiIcon } from '../../common';
  import type { AfarOverlayPhase } from './afar_stage_helpers';

  interface Props {
    phase: Exclude<AfarOverlayPhase, 'none'>;
    hostName: string;
    errorCode?: string | null;
    canReconnect?: boolean;
    busy?: boolean;
    onReconnect?: () => void;
    onClose: () => void;
  }

  let {
    phase,
    hostName,
    errorCode = null,
    canReconnect = false,
    busy = false,
    onReconnect,
    onClose,
  }: Props = $props();

  const isDanger = $derived(phase === 'viewer_unavailable' || phase === 'error');
  const titleText = $derived.by(() => {
    if (phase === 'viewer_unavailable') return t('无法启动远程桌面');
    if (phase === 'connecting') return t('正在连接远程桌面…');
    if (phase === 'reconnecting') return t('正在重新连接远程桌面…');
    return t('远程桌面连接已中断');
  });
  const descText = $derived.by(() => {
    if (phase === 'viewer_unavailable') {
      return t('当前设备缺少已签名 afar-viewer 组件，无法启动远程桌面（不降级至旧画布）');
    }
    if (phase === 'connecting') {
      return hostName || t('远程桌面');
    }
    if (phase === 'reconnecting') {
      return hostName || t('远程桌面');
    }
    return errorCode || t('远程桌面连接已中断');
  });
</script>

<div
  class="afar-stage-overlay"
  role={isDanger ? 'alert' : 'status'}
  data-testid={phase === 'viewer_unavailable' ? 'afar-viewer-unavailable-overlay' : 'afar-state-overlay'}
  data-phase={phase}
  data-error-code={errorCode ?? ''}
>
  <div class="afar-stage-overlay-card" class:is-danger={isDanger}>
    <UiIcon name={isDanger ? 'shield-alert' : 'monitor'} size={22} />
    <h3 class="afar-stage-overlay-title">{titleText}</h3>
    <p class="afar-stage-overlay-desc">{descText}</p>
    {#if phase === 'viewer_unavailable' && errorCode}
      <span class="afar-stage-overlay-code">{errorCode}</span>
    {/if}
    <div class="afar-stage-overlay-acts">
      {#if canReconnect && onReconnect && phase !== 'viewer_unavailable'}
        <button
          type="button"
          class="afar-stage-btn is-primary"
          disabled={busy}
          data-testid="afar-overlay-reconnect-btn"
          onclick={onReconnect}
        >
          <UiIcon name="refresh" size={13} />
          <span>{t('重新连接')}</span>
        </button>
      {/if}
      <button
        type="button"
        class="afar-stage-btn"
        disabled={busy}
        data-testid="afar-overlay-close-btn"
        onclick={onClose}
      >
        <UiIcon name="x" size={13} />
        <span>{t('关闭')}</span>
      </button>
    </div>
  </div>
</div>
