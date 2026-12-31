<script lang="ts">
  import './account_avatar.css';
  import { t } from '../../lib/i18n/index.svelte';
  import { accountStore, parseAccountAvatar } from '../../bindings/account.svelte';
  import BotAvatar from './BotAvatar.svelte';

  interface Props {
    avatarJson?: string;
    name?: string;
    loggedIn?: boolean;
    size?: number;
    animated?: boolean;
    fallbackLabel?: string;
    showOnlineDot?: boolean;
    onlineDotTestId?: string;
    bareInitial?: boolean;
  }

  let {
    avatarJson,
    name,
    loggedIn,
    size = 32,
    animated = false,
    fallbackLabel,
    showOnlineDot = false,
    onlineDotTestId,
    bareInitial = false,
  }: Props = $props();

  const effectiveLoggedIn = $derived(loggedIn ?? accountStore.enrolled);
  const effectiveName = $derived(name ?? accountStore.accountName);
  const effectiveAvatarJson = $derived(avatarJson ?? accountStore.avatarJson);
  const parsed = $derived(parseAccountAvatar(effectiveAvatarJson));
  let failedImageUrl = $state<string | null>(null);
  const imgFailed = $derived(
    failedImageUrl !== null && failedImageUrl === (parsed.imageDataUrl ?? null),
  );
  const initialText = $derived.by(() => {
    const clean = (effectiveLoggedIn ? effectiveName : '').trim();
    if (clean) return Array.from(clean)[0]?.toUpperCase() ?? (fallbackLabel ?? t('我'));
    return fallbackLabel ?? t('我');
  });
  const fontSizePx = $derived(Math.max(10, Math.round(size * 0.42)));
</script>

<span
  class="bf-acct-av"
  class:is-image={parsed.kind === 'image'}
  class:is-plush={parsed.kind === 'plush'}
  data-testid="account-avatar"
  data-avatar-kind={parsed.kind === 'monogram' ? 'initial' : parsed.kind}
  style:width="{size}px"
  style:height="{size}px"
>
  {#if parsed.kind === 'image' && parsed.imageDataUrl && !imgFailed}
    <img
      src={parsed.imageDataUrl}
      alt={effectiveName || initialText}
      decoding="async"
      class="bf-acct-av-img"
      data-testid="account-avatar-img"
      onerror={() => {
        failedImageUrl = parsed.imageDataUrl ?? null;
      }}
    />
  {:else if parsed.kind === 'plush' && parsed.plush}
    <BotAvatar
      look={parsed.plush}
      name={effectiveName || 'Me'}
      {size}
      {animated}
      showProps={false}
      showStatus={false}
    />
  {:else if bareInitial}
    {initialText}
  {:else}
    <span class="bf-acct-av-initial" style:font-size="{fontSizePx}px">{initialText}</span>
  {/if}
  {#if showOnlineDot && effectiveLoggedIn}
    <span class="bf-acct-av-dot" data-testid={onlineDotTestId}></span>
  {/if}
</span>
