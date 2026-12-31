<script lang="ts">
  import { tick } from 'svelte';
  import { isEn } from '../../lib/i18n/index.svelte';
  import type { NativePairResult } from '../../app/host_platform_adapter';
  import { parseManualPairCode } from './control_only_pair_qr';

  interface Props {
    noticeKind: 'none' | 'unsupported' | 'permission_denied';
    pairError: string | null;
    busy: boolean;
    manualOpen: boolean;
    onOpenManual: () => void;
    onPaired: (res: NativePairResult) => void;
    onPrefillHost: (host: string, port: number) => void;
  }

  let {
    noticeKind,
    pairError,
    busy,
    manualOpen,
    onOpenManual,
    onPaired,
    onPrefillHost,
  }: Props = $props();

  let manualCode = $state('');
  let manualError = $state<string | null>(null);
  let manualInputEl: HTMLInputElement | undefined = $state();

  async function handleOpenManual(): Promise<void> {
    manualError = null;
    onOpenManual();
    await tick();
    manualInputEl?.focus();
  }

  function handleManualSubmit(ev: SubmitEvent): void {
    ev.preventDefault();
    if (busy) return;
    manualError = null;
    const outcome = parseManualPairCode(manualCode, isEn());
    if (outcome.kind === 'paired') {
      manualCode = '';
      onPaired(outcome.res);
      return;
    }
    if (outcome.kind === 'prefill_host') {
      manualCode = '';
      onPrefillHost(outcome.host, outcome.port);
      return;
    }
    if (outcome.kind === 'error') {
      manualError = outcome.message;
    }
  }
</script>

{#if pairError}
  {#if noticeKind === 'unsupported' || noticeKind === 'permission_denied'}
    <div
      class="bf-pair-qr-box"
      role="alert"
      data-testid={noticeKind === 'permission_denied'
        ? 'control-only-qr-permission-hint'
        : 'control-only-qr-unsupported-notice'}
      data-qr-status={noticeKind === 'permission_denied' ? 'permission_denied' : 'unsupported_on_host'}
    >
      <p class="bf-pair-qr-msg">{pairError}</p>
      <button
        type="button"
        class="bf-pair-manual-btn"
        data-testid="control-only-manual-pair-btn"
        disabled={busy}
        onclick={() => void handleOpenManual()}
      >
        {isEn() ? 'Manual Pair Code' : '手动输入配对码'}
      </button>
    </div>
  {:else}
    <p class="bf-pair-err" role="alert" data-testid="control-only-pair-err">
      {pairError}
    </p>
  {/if}
{/if}

{#if manualOpen}
  <form
    class="bf-pair-manual-form"
    data-testid="control-only-manual-pair-form"
    onsubmit={handleManualSubmit}
  >
    <label class="bf-pair-field">
      <span>{isEn() ? 'Manual Pairing Code / Link' : '手动配对码或链接'}</span>
      <input
        bind:this={manualInputEl}
        type="text"
        class="bf-pair-input"
        data-testid="control-only-manual-code-input"
        placeholder={isEn() ? 'Paste botflow://account-pair?... or JSON code' : '粘贴从主电脑复制的配对链接或配对码'}
        autocomplete="off"
        autocapitalize="none"
        autocorrect="off"
        spellcheck={false}
        bind:value={manualCode}
      />
    </label>
    {#if manualError}
      <p class="bf-pair-err" role="alert" data-testid="control-only-manual-code-err">
        {manualError}
      </p>
    {/if}
    <button
      type="submit"
      class="bf-pair-pri-btn"
      data-testid="control-only-manual-code-submit-btn"
      disabled={busy}
    >
      {isEn() ? 'Complete Manual Pair' : '提交配对码连接'}
    </button>
  </form>
{/if}
