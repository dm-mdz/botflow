<script lang="ts">
  import './control-only-pair-modal.css';
  import appIconUrl from '../../assets/app-icon.png';
  import { isEn } from '../../lib/i18n/index.svelte';
  import {
    hostBridge,
    setRuntimeCoreCredentials,
    type NativeLanPeer,
    type NativePairResult,
  } from '../../rpc/host_bridge';
  import type { PairGuidePrefill } from '../../stores/router.svelte';
  import { clearOnDestroy } from '../common/dom-actions';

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
  let passphraseEl: HTMLInputElement | undefined = $state();
  let busyMode = $state<'idle' | 'login' | 'qr'>('idle');
  let pairError = $state<string | null>(null);
  let lanAutoTriggered = false;

  const isBusy = $derived(busyMode !== 'idle');

  function wipePassphrase(): void {
    if (passphraseEl) passphraseEl.value = '';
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
      const peers = Array.isArray(res?.peers) ? [...res.peers] : [];
      peers.sort((a, b) => {
        const aPri = a.role?.toLowerCase() === 'primary' ? 1 : 0;
        const bPri = b.role?.toLowerCase() === 'primary' ? 1 : 0;
        return bPri - aPri;
      });
      lanPeers = peers;
      if (peers.length > 0 && !hostInput.trim()) {
        const preferred = peers.find((p) => p.role?.toLowerCase() === 'primary') ?? peers[0]!;
        applyPeerSelection(preferred);
      }
    } catch {
      // Ignore transient discovery errors; user can always enter host or scan QR.
    } finally {
      scanningLan = false;
    }
  }

  $effect(() => {
    if (!open) {
      lanAutoTriggered = false;
      pairError = null;
      wipePassphrase();
      return;
    }
    if (prefill?.host) {
      selectedPeerHost = prefill.host;
      hostInput = `${prefill.host}:${prefill.port || 41689}`;
    }
    if (!lanAutoTriggered) {
      lanAutoTriggered = true;
      void refreshLanDiscovery();
    }
  });

  function parseHostAndPort(raw: string): { host: string; port: number } {
    const trimmed = raw.trim();
    if (!trimmed) return { host: '', port: 41689 };
    const noScheme = trimmed.replace(/^https?:\/\//i, '').split('/')[0] ?? '';
    const idx = noScheme.lastIndexOf(':');
    if (idx > 0) {
      const portNum = Number(noScheme.slice(idx + 1));
      if (Number.isInteger(portNum) && portNum > 0 && portNum <= 65535) {
        return { host: noScheme.slice(0, idx).trim(), port: portNum };
      }
    }
    return { host: noScheme.trim(), port: 41689 };
  }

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
    try {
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
    <div class="bf-pair-card">
      {#if canDismiss && onClose}
        <button
          type="button"
          class="bf-pair-close"
          aria-label={isEn() ? 'Close' : '关闭'}
          data-testid="control-only-pair-close-btn"
          onclick={onClose}
        >
          ×
        </button>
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
          <span
            class="bf-pair-lan-dot"
            class:is-found={lanPeers.length > 0}
            class:is-scanning={scanningLan}
          ></span>
          <span class="bf-pair-lan-text">
            {#if scanningLan}
              {isEn() ? 'Searching LAN primary computers...' : '正在搜索同局域网主电脑…'}
            {:else if lanPeers.length > 0}
              {isEn()
                ? `Found ${lanPeers.length} primary PC(s) on LAN`
                : `已发现 ${lanPeers.length} 台局域网主电脑`}
            {:else}
              {isEn()
                ? 'No LAN computer detected yet — enter IP or scan QR'
                : '暂未自动发现主电脑，可手动填写地址或扫码'}
            {/if}
          </span>
        </div>
        <button
          type="button"
          class="bf-pair-lan-refresh"
          data-testid="control-only-lan-refresh-btn"
          disabled={scanningLan || isBusy}
          onclick={() => void refreshLanDiscovery()}
        >
          {scanningLan ? (isEn() ? 'Scanning...' : '搜索中') : isEn() ? 'Refresh' : '刷新'}
        </button>
      </div>

      {#if lanPeers.length > 0}
        <div class="bf-pair-peers" data-testid="control-only-lan-peers">
          {#each lanPeers as peer (peer.host)}
            <button
              type="button"
              class="bf-pair-peer-chip"
              class:is-selected={selectedPeerHost === peer.host}
              onclick={() => applyPeerSelection(peer)}
            >
              {peer.deviceName} · {peer.host}{#if peer.role} · {peer.role.toLowerCase() === 'primary' ? (isEn() ? 'Primary' : '主设备') : (isEn() ? 'Follower' : '从机')}{/if}
            </button>
          {/each}
        </div>
      {/if}

      <form class="bf-pair-form" onsubmit={handleAccountLogin}>
        <label class="bf-pair-field">
          <span>{isEn() ? 'Primary Computer Address (LAN)' : '主电脑地址（局域网 IP）'}</span>
          <input
            type="text"
            class="bf-pair-input"
            data-testid="control-only-host-input"
            placeholder={isEn() ? 'e.g. 192.168.1.10:41689' : '例如：192.168.1.10:41689'}
            autocomplete="off"
            autocapitalize="off"
            autocorrect="off"
            spellcheck={false}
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
            autocomplete="username"
            autocapitalize="off"
            autocorrect="off"
            spellcheck={false}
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
            autocomplete="current-password"
            autocapitalize="off"
            autocorrect="off"
            spellcheck={false}
          />
        </label>

        {#if pairError}
          <p class="bf-pair-err" role="alert" data-testid="control-only-pair-err">{pairError}</p>
        {/if}

        <button
          type="submit"
          class="bf-pair-pri-btn"
          data-testid="control-only-login-btn"
          disabled={isBusy}
        >
          {busyMode === 'login'
            ? isEn()
              ? 'Signing in...'
              : '正在连接并登录…'
            : isEn()
              ? 'Sign In & Connect'
              : '连接并登录'}
        </button>
      </form>

      <div class="bf-pair-divider">
        <span>{isEn() ? 'or quick pair without typing' : '或免打字快捷连接'}</span>
      </div>

      <button
        type="button"
        class="bf-pair-btn"
        data-testid="control-only-pair-btn"
        disabled={isBusy}
        onclick={() => void handleQrPair()}
      >
        {busyMode === 'qr'
          ? isEn()
            ? 'Pairing...'
            : '正在扫码配对…'
          : isEn()
            ? 'Scan Desktop QR Code'
            : '扫码配对主电脑'}
      </button>
    </div>
  </div>
{/if}
