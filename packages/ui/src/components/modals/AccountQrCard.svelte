<script lang="ts">
  import { untrack } from 'svelte';
  import { copyTextToClipboard } from '../../lib/clipboard';
  import { buildQrSvgData } from '../../lib/qr_svg';
  import { accountStore } from '../../bindings/account.svelte';
  import { connStore } from '../../bindings/conn.svelte';

  interface Props {
    open: boolean;
    busy?: boolean;
    onNotice?: (msg: string) => void;
  }

  let { open, busy = false, onNotice }: Props = $props();

  let qrLoading = $state(false);
  let qrAutoTried = $state(false);
  let qrError = $state<string | null>(null);

  const effectiveQrPayload = $derived(accountStore.pairingToken.trim());
  const qrSvg = $derived.by(() => {
    if (!effectiveQrPayload) return null;
    try {
      return buildQrSvgData(effectiveQrPayload, { ecLevel: 'M', quietZone: 4 });
    } catch {
      return null;
    }
  });

  async function refreshQr(showNotice = false): Promise<void> {
    if (qrLoading) return;
    qrLoading = true;
    qrError = null;
    try {
      let uri = await accountStore.issuePairingQr();
      if (!uri) {
        await accountStore.refresh();
        uri = accountStore.pairingToken.trim();
      }
      if (!uri) {
        qrError = '暂未获取到可用配对二维码，请确认桌面网络就绪后重试';
      } else if (showNotice) {
        onNotice?.('已刷新手机配对二维码');
      }
    } catch (err) {
      qrError = err instanceof Error ? err.message : '生成配对二维码失败，请稍后重试';
    } finally {
      qrLoading = false;
    }
  }

  $effect(() => {
    if (!open) {
      untrack(() => { qrError = null; });
      untrack(() => { qrAutoTried = false; });
    }
  });

  $effect(() => {
    if (!open || !accountStore.enrolled || effectiveQrPayload || qrAutoTried) return;
    if (connStore.status !== 'connected') return;
    untrack(() => { qrAutoTried = true; });
    untrack(() => void refreshQr(false));
  });

  async function handleCopyQr(): Promise<void> {
    if (!effectiveQrPayload) return;
    const ok = await copyTextToClipboard(effectiveQrPayload);
    onNotice?.(ok ? '已复制手机配对码，可在手机端直接粘贴连接' : '复制手机配对码失败');
  }
</script>

<div class="bf-alm-qr-card" data-testid="account-modal-qr-box">
  {#if qrSvg}
    <div class="bf-alm-qr-frame">
      <svg
        class="bf-alm-qr-svg"
        data-testid="account-modal-qr-svg"
        viewBox="0 0 {qrSvg.viewBoxSize} {qrSvg.viewBoxSize}"
        shape-rendering="crispEdges"
        role="img"
        aria-label="手机扫码同步二维码"
      >
        <rect width={qrSvg.viewBoxSize} height={qrSvg.viewBoxSize} fill="white" />
        <path d={qrSvg.pathData} fill="black" />
      </svg>
    </div>
    <div class="bf-alm-qr-meta">
      <strong>手机扫码同步</strong>
      <span class="bf-alm-sub">打开手机端 BotFlow 扫描二维码，即可一键连接并同步工作区</span>
      <div class="bf-alm-qr-links">
        <button
          type="button"
          class="bf-alm-link"
          data-testid="account-modal-refresh-qr-btn"
          disabled={busy || qrLoading}
          onclick={() => void refreshQr(true)}
        >
          {qrLoading ? '刷新中…' : '刷新二维码'}
        </button>
        <button
          type="button"
          class="bf-alm-link"
          data-testid="account-modal-copy-qr-btn"
          disabled={busy}
          onclick={() => void handleCopyQr()}
        >
          复制配对链接
        </button>
      </div>
    </div>
  {:else if qrLoading}
    <div class="bf-alm-qr-placeholder" data-testid="account-modal-qr-loading">正在生成二维码…</div>
    <div class="bf-alm-qr-meta">
      <strong>手机扫码同步</strong>
      <span class="bf-alm-sub">正在签发一次性安全配对二维码，请稍候…</span>
    </div>
  {:else}
    <div class="bf-alm-qr-placeholder">未生成二维码</div>
    <div class="bf-alm-qr-meta">
      <strong>手机扫码同步</strong>
      <span class="bf-alm-sub">{qrError ?? '点击下方按钮生成手机扫码连接二维码'}</span>
      <button
        type="button"
        class="bf-alm-link"
        data-testid="account-modal-refresh-qr-btn"
        disabled={busy || qrLoading}
        onclick={() => void refreshQr(true)}
      >
        重新生成二维码
      </button>
    </div>
  {/if}
</div>
