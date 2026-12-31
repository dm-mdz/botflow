<script lang="ts">
  import { untrack } from 'svelte';
  import './control_only_pair_modal.css';
  import appIconUrl from '../../assets/app-icon.png';
  import { isEn } from '../../lib/i18n/index.svelte';
  import {
    hostBridge, setRuntimeCoreCredentials, type NativeLanPeer, type NativePairResult,
  } from '../../app/host_platform_adapter';
  import type { PairGuidePrefill } from '../../bindings/router.svelte';
  import { clearOnDestroy } from '../common';
  import { sortLanPeersPrimaryFirst } from '../workbench';
  import { attachModalKeyboardAvoidance } from './AccountLoginModal.svelte';
  import ControlOnlyManualPairBox from './ControlOnlyManualPairBox.svelte';
  import { parseHostAndPort, runNativeQrPairScan } from './control_only_pair_qr';

  interface Props {
    open: boolean;
    prefill?: PairGuidePrefill | null;
    canDismiss?: boolean;
    onClose?: () => void;
    onPaired: (res: NativePairResult) => void;
  }

  let { open, prefill = null, canDismiss = false, onClose, onPaired }: Props = $props();

  let lanPeers = $state<NativeLanPeer[]>([]);
  let scanningLan = $state(false);
  let selectedPeerHost = $state<string>('');
  let hostInput = $state('');
  let accountInput = $state('');
  let cardEl: HTMLDivElement | undefined = $state();
  let hostEl: HTMLInputElement | undefined = $state();
  let passphraseEl: HTMLInputElement | undefined = $state();
  let busyMode = $state<'idle' | 'login' | 'qr'>('idle');
  let pairError = $state<string | null>(null);
  let qrNoticeKind = $state<'none' | 'unsupported' | 'permission_denied'>('none');
  let manualPairOpen = $state(false);
  let lanAutoTriggered = false;

  const isBusy = $derived(busyMode !== 'idle');

  function wipePassphrase(): void {
    if (passphraseEl) passphraseEl.value = '';
  }

  function isPrimaryPeer(peer: NativeLanPeer): boolean {
    const tagged = peer as NativeLanPeer & { isPrimary?: boolean };
    return tagged.isPrimary === true || (peer.role ?? '').trim().toLowerCase() === 'primary' || peer.roleTier === 0;
  }

  function applyPeerSelection(peer: NativeLanPeer): void {
    selectedPeerHost = peer.host;
    hostInput = `${peer.host}:${peer.port || 41689}`;
    if (!accountInput.trim() && peer.accountHint) {
      accountInput = peer.accountHint;
    }
  }

  async function refreshLanDiscovery(): Promise<void> {
    if (scanningLan) return;
    scanningLan = true;
    try {
      const res = await hostBridge.nativeDiscoverLan?.();
      const peers = Array.isArray(res?.peers) ? sortLanPeersPrimaryFirst(res.peers) : [];
      lanPeers = peers;
      if (peers.length > 0 && !hostInput.trim()) {
        applyPeerSelection(peers[0]!);
      }
    } catch (err) {
      // Ignore transient discovery errors; user can always enter host or scan QR.
      void err;
    } finally {
      scanningLan = false;
    }
  }

  $effect(() => {
    if (!open) {
      lanAutoTriggered = false;
      untrack(() => {
        pairError = null;
        qrNoticeKind = 'none';
        manualPairOpen = false;
      });
      wipePassphrase();
      return;
    }
    if (prefill?.host) {
      untrack(() => { selectedPeerHost = prefill.host; });
      untrack(() => { hostInput = `${prefill.host}:${prefill.port || 41689}`; });
    }
    if (!lanAutoTriggered) {
      lanAutoTriggered = true;
      void refreshLanDiscovery();
    }
  });

  $effect(() => {
    if (!open || !cardEl) return;
    return attachModalKeyboardAvoidance(cardEl);
  });

  function commitSuccess(res: NativePairResult): void {
    setRuntimeCoreCredentials({
      apiBaseUrl: res.apiBaseUrl,
      wsUrl: res.wsUrl,
      authToken: res.authToken,
      primaryDeviceName: res.primaryDeviceName,
    });
    wipePassphrase();
    pairError = null;
    onPaired(res);
  }

  async function handleAccountLogin(ev: SubmitEvent): Promise<void> {
    ev.preventDefault();
    if (isBusy) return;
    const rawPass = passphraseEl?.value ?? '';
    wipePassphrase();
    pairError = null;

    const { host, port } = parseHostAndPort(hostInput);
    const accountName = accountInput.trim();
    if (!host) {
      pairError = isEn()
        ? 'Enter your primary computer LAN address (e.g. 192.168.1.10:41689)'
        : '请输入或选择局域网主电脑地址（例如 192.168.1.10:41689）';
      return;
    }
    if (!accountName || !rawPass) {
      pairError = isEn()
        ? 'Enter your BotFlow account name and passphrase'
        : '请输入 BotFlow 账号和安全口令';
      return;
    }

    const trimmedHostRaw = hostInput.trim();
    const isExplicitHttps = /^https:\/\//i.test(trimmedHostRaw);
    const matchedPeer = lanPeers.find((p) => p.host === host);
    busyMode = 'login';
    try {
      const res = await hostBridge.nativeLoginPrimary?.({
        host: isExplicitHttps ? `https://${host}` : host,
        port,
        accountName,
        passphrase: rawPass,
        spkiFingerprint: isExplicitHttps ? matchedPeer?.spkiFingerprint || undefined : undefined,
      });
      if (!res?.ok || !res.authToken) {
        pairError =
          res?.error ||
          (isEn()
            ? 'Could not sign in to primary computer. Check address and credentials.'
            : '连接主电脑登录失败，请核对地址、账号与口令');
        return;
      }
      commitSuccess(res);
    } catch (err) {
      pairError =
        err instanceof Error
          ? err.message
          : isEn()
            ? 'Primary computer login failed'
            : '主电脑账号登录失败，请重试';
    } finally {
      busyMode = 'idle';
    }
  }

  async function handleQrPair(): Promise<void> {
    if (isBusy) return;
    busyMode = 'qr';
    pairError = null;
    qrNoticeKind = 'none';
    try {
      const scanOutcome = await runNativeQrPairScan(isEn());
      if (scanOutcome.kind === 'paired') {
        commitSuccess(scanOutcome.res);
        return;
      }
      if (scanOutcome.kind === 'prefill_host') {
        hostInput = `${scanOutcome.host}:${scanOutcome.port}`;
        hostEl?.focus();
        return;
      }
      if (scanOutcome.kind === 'permission_denied') {
        qrNoticeKind = 'permission_denied';
        pairError = scanOutcome.message;
        return;
      }
      if (scanOutcome.kind === 'unsupported') {
        qrNoticeKind = 'unsupported';
        pairError = scanOutcome.message;
        hostEl?.focus();
        return;
      }
      if (scanOutcome.kind === 'error') {
        pairError = scanOutcome.message;
        return;
      }
      const { host, port } = parseHostAndPort(hostInput);
      const res = await hostBridge.nativePairPrimary?.(
        host ? { fallbackHost: host, fallbackPort: port } : undefined,
      );
      if (!res?.ok || !res.authToken) {
        pairError =
          res?.error ||
          (isEn()
            ? 'Failed to pair with primary computer'
            : '未能完成主电脑扫码配对，请重试');
        return;
      }
      commitSuccess(res);
    } catch (err) {
      pairError =
        err instanceof Error
          ? err.message
          : isEn()
            ? 'Primary pairing failed'
            : '主电脑配对失败，请重试';
    } finally {
      busyMode = 'idle';
    }
  }
</script>

{#if open}
  <div
    class="bf-pair-overlay"
    role="dialog"
    aria-modal="true"
    aria-label={isEn() ? 'Connect to Primary Computer' : '连接主电脑'}
    data-testid="control-only-pair-guide"
  >
    <div bind:this={cardEl} class="bf-pair-card">
      {#if canDismiss && onClose}
        <button type="button" class="bf-pair-close" aria-label={isEn() ? 'Close' : '关闭'} data-testid="control-only-pair-close-btn" onclick={onClose}>×</button>
      {/if}

      <div class="bf-pair-hero">
        <img src={appIconUrl} alt="BotFlow" class="bf-pair-mascot" />
        <h3>{isEn() ? 'Connect to Primary Computer' : '连接 BotFlow 主电脑'}</h3>
        <p class="bf-pair-sub">
          {isEn()
            ? 'Sign in with your BotFlow account on the same LAN, or scan the pairing QR code on your desktop computer.'
            : '使用与电脑端相同的 BotFlow 账号登录，或扫描电脑端配对二维码，即可同步项目与会话。'}
        </p>
      </div>

      <div class="bf-pair-lan-bar" data-testid="control-only-lan-pill">
        <div class="bf-pair-lan-info">
          <span class="bf-pair-lan-dot" class:is-found={lanPeers.length > 0} class:is-scanning={scanningLan}></span>
          <span class="bf-pair-lan-text">
            {#if scanningLan}
              {isEn() ? 'Searching LAN primary computers...' : '正在搜索同局域网主电脑…'}
            {:else if lanPeers.length > 0}
              {isEn() ? `Found ${lanPeers.length} primary PC(s) on LAN` : `已发现 ${lanPeers.length} 台局域网主电脑`}
            {:else}
              {isEn() ? 'No LAN computer detected yet — enter IP or scan QR' : '暂未自动发现主电脑，可手动填写地址或扫码'}
            {/if}
          </span>
        </div>
        <button type="button" class="bf-pair-lan-refresh" data-testid="control-only-lan-refresh-btn" disabled={scanningLan || isBusy} onclick={() => void refreshLanDiscovery()}>
          {scanningLan ? (isEn() ? 'Scanning...' : '搜索中') : isEn() ? 'Refresh' : '刷新'}
        </button>
      </div>

      {#if lanPeers.length > 0}
        <div class="bf-pair-peers-rail" data-testid="control-only-pair-peers-rail">
          <div class="bf-pair-peers" data-testid="control-only-lan-peers">
            {#each lanPeers as peer (peer.host)}
              {@const primary = isPrimaryPeer(peer)}
              <button
                type="button"
                class="bf-pair-peer-chip bf-pair-peer-tile"
                class:is-selected={selectedPeerHost === peer.host}
                aria-pressed={selectedPeerHost === peer.host}
                data-testid="control-only-pair-peer-tile"
                data-peer-host={peer.host}
                onclick={() => applyPeerSelection(peer)}
              >
                <span class="bf-pair-peer-name">{peer.deviceName || peer.host}</span>
                <span class="bf-pair-peer-role" class:is-primary={primary}>{primary ? (isEn() ? 'Primary' : '主控') : (isEn() ? 'Follower' : '从节点')}</span>
                <span class="bf-pair-peer-ip">{peer.host}</span>
              </button>
            {/each}
          </div>
        </div>
      {/if}

      <form class="bf-pair-form" onsubmit={handleAccountLogin}>
        <label class="bf-pair-field">
          <span>{isEn() ? 'Primary Computer Address (LAN)' : '主电脑地址（局域网 IP）'}</span>
          <input
            bind:this={hostEl}
            type="text"
            class="bf-pair-input"
            data-testid="control-only-host-input"
            placeholder={isEn() ? 'e.g. 192.168.1.10:41689' : '例如：192.168.1.10:41689'}
            autocomplete="off" autocapitalize="none" autocorrect="off" spellcheck={false}
            bind:value={hostInput}
          />
        </label>

        <label class="bf-pair-field">
          <span>{isEn() ? 'BotFlow Account' : 'BotFlow 账号'}</span>
          <input
            type="text"
            class="bf-pair-input"
            data-testid="control-only-account-input"
            placeholder={isEn() ? 'Enter your account name' : '输入电脑端登录的账号名'}
            autocomplete="username" autocapitalize="none" autocorrect="off" spellcheck={false}
            bind:value={accountInput}
          />
        </label>

        <label class="bf-pair-field">
          <span>{isEn() ? 'Passphrase' : '安全口令'}</span>
          <input
            bind:this={passphraseEl}
            use:clearOnDestroy
            type="password"
            class="bf-pair-input"
            data-testid="control-only-passphrase-input"
            placeholder={isEn() ? 'Enter your passphrase' : '输入账号安全口令'}
            autocomplete="current-password" autocapitalize="none" autocorrect="off" spellcheck={false}
          />
        </label>

        {#if pairError && qrNoticeKind === 'none'}
          <p class="bf-pair-err" role="alert" data-testid="control-only-pair-err">
            {pairError}
          </p>
        {/if}

        <button type="submit" class="bf-pair-pri-btn" data-testid="control-only-login-btn" disabled={isBusy}>
          {busyMode === 'login' ? (isEn() ? 'Signing in...' : '正在连接并登录…') : (isEn() ? 'Sign In & Connect' : '连接并登录')}
        </button>
      </form>

      {#if qrNoticeKind !== 'none' || manualPairOpen}
        <ControlOnlyManualPairBox
          noticeKind={qrNoticeKind}
          pairError={qrNoticeKind !== 'none' ? pairError : null}
          busy={isBusy}
          manualOpen={manualPairOpen}
          onOpenManual={() => { manualPairOpen = true; }}
          onPaired={(res) => commitSuccess(res)}
          onPrefillHost={(host, port) => {
            hostInput = `${host}:${port}`;
            manualPairOpen = false;
            hostEl?.focus();
          }}
        />
      {/if}

      <div class="bf-pair-divider">
        <span>{isEn() ? 'or quick pair without typing' : '或免打字快捷连接'}</span>
      </div>

      <button type="button" class="bf-pair-btn" data-testid="control-only-pair-btn" disabled={isBusy} onclick={() => void handleQrPair()}>
        {busyMode === 'qr' ? (isEn() ? 'Pairing...' : '正在扫码配对…') : (isEn() ? 'Scan Desktop QR Code' : '扫码配对主电脑')}
      </button>
    </div>
  </div>
{/if}
