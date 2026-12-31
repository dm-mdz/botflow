<script lang="ts">
  import './chat_conv_switcher.css';
  import { resolveBotStatusDisplay } from '../../lib/bot_status';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import type { ConversationItem } from '../../bindings/chat.svelte';
  import { workspaceStore, type BotItem } from '../../bindings/workspace.svelte';
  import { BotAvatar } from '../common';
  import { GroupAvatar } from '../common';
  import { UiIcon } from '../common';
  import { buildSwitcherConvRows } from './bot_perspective';

  interface Props {
    open: boolean;
    compact?: boolean;
    active?: boolean;
    perspective?: 'dialog' | 'bot';
    showThreads?: boolean;
    selectedConvId?: number | null;
    selectedLabel?: string;
    anchorBot?: BotItem | null;
    recentConvs: readonly ConversationItem[];
    peerBots?: readonly BotItem[];
    onToggle: () => void;
    onChangePerspective?: (next: 'dialog' | 'bot') => void;
    onSelectConv: (id: number) => void;
    onCreateDirect: () => void;
    onCreateDirectWithBot?: (peerBot: BotItem) => void;
    onCreateGroup: () => void;
    onSelectRetiredWorker?: (worker: BotItem) => void;
  }

  let {
    open,
    compact = false,
    active = false,
    perspective = 'dialog',
    showThreads = true,
    selectedConvId = null,
    selectedLabel = '',
    anchorBot = null,
    recentConvs,
    peerBots = [],
    onToggle,
    onChangePerspective,
    onSelectConv,
    onCreateDirect,
    onCreateDirectWithBot,
    onCreateGroup,
    onSelectRetiredWorker,
  }: Props = $props();

  const anchorKey = $derived(`${anchorBot?.id ?? 0}:${anchorBot?.botUid ?? ''}`);
  let directOpenForKey = $state<string | null>(null);
  let retiredState = $state<{
    key: string;
    expanded: boolean;
    loading: boolean;
    error: string | null;
    workers: BotItem[];
  }>({
    key: '',
    expanded: false,
    loading: false,
    error: null,
    workers: [],
  });
  const rows = $derived(buildSwitcherConvRows(recentConvs, anchorBot, selectedConvId));
  const canShowRetired = $derived(Boolean(anchorBot && !anchorBot.ephemeral));
  const pickingDirect = $derived(open && directOpenForKey === anchorKey);
  const isCurrentRetired = $derived(open && retiredState.key === anchorKey);
  const retiredExpanded = $derived(isCurrentRetired && retiredState.expanded);
  const retiredLoading = $derived(isCurrentRetired && retiredState.loading);
  const retiredError = $derived(isCurrentRetired ? retiredState.error : null);
  const retiredWorkers = $derived(isCurrentRetired ? retiredState.workers : []);

  function formatRetiredRelative(retiredMs?: number): string {
    if (!retiredMs || retiredMs <= 0) return t('已收缩');
    const diffSec = Math.max(0, Math.floor((Date.now() - retiredMs) / 1000));
    if (diffSec < 60) return t('刚刚收缩');
    if (diffSec < 3600) return t('{m}分前收缩', { m: Math.floor(diffSec / 60) });
    if (diffSec < 86_400) return t('{h}时前收缩', { h: Math.floor(diffSec / 3600) });
    return t('{d}天前收缩', { d: Math.floor(diffSec / 86_400) });
  }

  async function toggleRetired(): Promise<void> {
    if (!anchorBot || anchorBot.ephemeral) return;
    const key = anchorKey;
    const next = !retiredExpanded;
    if (!next) {
      retiredState = {
        key,
        expanded: false,
        loading: false,
        error: null,
        workers: retiredState.key === key ? retiredState.workers : [],
      };
      return;
    }
    retiredState = {
      key,
      expanded: true,
      loading: true,
      error: null,
      workers: retiredState.key === key ? retiredState.workers : [],
    };
    try {
      const workers = await workspaceStore.listRetiredWorkers(
        anchorBot.botUid ?? '',
        anchorBot.projId,
        false,
        anchorBot.id,
      );
      if (anchorKey === key) {
        retiredState = { key, expanded: true, loading: false, error: null, workers };
      }
    } catch (err) {
      if (anchorKey === key) {
        retiredState = {
          key,
          expanded: true,
          loading: false,
          error: err instanceof Error && err.message ? err.message : t('加载历史分身失败'),
          workers: retiredState.key === key ? retiredState.workers : [],
        };
      }
    }
  }

  function handleDirectClick(): void {
    if (onCreateDirectWithBot && peerBots.length > 0) {
      directOpenForKey = pickingDirect ? null : anchorKey;
      return;
    }
    onCreateDirect();
  }
</script>

<div class="bf-sw" class:is-compact={compact}>
  <button
    type="button"
    class="bf-conv-drop"
    class:is-compact={compact}
    class:is-icon-only={compact && Boolean(onChangePerspective)}
    class:is-active={active}
    class:is-bot-view={compact && Boolean(onChangePerspective) && perspective === 'bot'}
    aria-expanded={open}
    aria-label={compact && onChangePerspective
      ? (perspective === 'bot' ? `${t('视图视角')}：${t('Bot 视角')}` : `${t('会话')} / ${t('视图视角')}`)
      : undefined}
    title={compact && onChangePerspective
      ? (perspective === 'bot' ? (isEn() ? 'Bot View · Switch view & threads' : 'Bot 视角 · 切换视角与会话') : (isEn() ? 'Dialog · Switch view & threads' : '对话视角 · 切换视角与会话'))
      : undefined}
    data-testid="chat-conv-switcher-btn"
    onclick={onToggle}
  >
    {#if compact && onChangePerspective}
      <UiIcon name={perspective === 'bot' ? 'bot' : 'layers'} size={17} />
    {:else}
      <span class="bf-conv-drop-lbl">
        {active && selectedLabel ? `${t('会话')}：${selectedLabel}` : t('会话')}
      </span>
      <span aria-hidden="true">▾</span>
    {/if}
  </button>

  {#if open}
    <div class="bf-drop-menu" class:is-compact={compact} role="menu" data-testid="chat-conv-switcher-menu">
      {#if compact && onChangePerspective}
        <div class="bf-sw-persp" role="group" aria-label={t('视图视角')} data-testid="phone-chat-perspective-menu">
          <span class="bf-sw-persp-lbl">{t('视图视角')}</span>
          <div class="bf-sw-persp-seg">
            <button
              type="button"
              role="menuitemradio"
              aria-checked={perspective === 'dialog'}
              class="bf-sw-persp-btn"
              class:is-active={perspective === 'dialog'}
              data-testid="phone-perspective-opt-dialog"
              onclick={() => onChangePerspective('dialog')}
            >{isEn() ? 'Dialog' : '对话视角'}</button>
            <button
              type="button"
              role="menuitemradio"
              aria-checked={perspective === 'bot'}
              class="bf-sw-persp-btn"
              class:is-active={perspective === 'bot'}
              data-testid="phone-perspective-opt-bot"
              onclick={() => onChangePerspective('bot')}
            >{isEn() ? 'Bot View' : 'Bot 视角'}</button>
          </div>
        </div>
        {#if showThreads}
          <div class="bf-drop-div" role="separator"></div>
        {/if}
      {/if}
      {#if showThreads}
      <div class="bf-drop-head">
        <span>{isEn() ? 'Recent Threads' : '最近会话'}</span>
        {#if anchorBot}
          <span class="bf-drop-anchor">{anchorBot.name}</span>
        {/if}
      </div>
      <div class="bf-drop-list">
        {#each rows as row (row.conv.id)}
          <button
            type="button"
            role="menuitem"
            class="bf-drop-row"
            class:is-cur={active && row.conv.id === selectedConvId}
            data-testid="chat-conv-item-{row.conv.id}"
            onclick={() => onSelectConv(row.conv.id)}
          >
            {#if row.avatarKind === 'group'}
              <GroupAvatar botIds={row.conv.memberBotIds} size={20} />
            {:else if row.avatarKind === 'bot'}
              <BotAvatar
                botId={row.peerBot?.id}
                name={row.displayName}
                vendor={row.peerBot?.vendor}
                status={row.peerBot ? resolveBotStatusDisplay(row.peerBot).status : null}
                showStatus={Boolean(row.peerBot)}
                size={20}
              />
            {:else}
              <span class="bf-sw-me">{t('我')}</span>
            {/if}
            <div class="bf-drop-meta">
              <div class="bf-drop-top">
                <span class="bf-drop-title">{row.displayName}</span>
                {#if row.dateLabel}
                  <span class="bf-drop-date">{row.dateLabel}</span>
                {/if}
              </div>
              <span class="bf-drop-prev">{row.previewText}</span>
            </div>
          </button>
        {/each}
      </div>
      <div class="bf-drop-div" role="separator"></div>
      <button
        type="button"
        role="menuitem"
        class="bf-drop-item is-accent"
        data-testid="chat-conv-new-direct"
        onclick={handleDirectClick}
      >
        <span>{isEn() ? '+ New Direct Chat' : '+ 发起单聊'}</span>
        {#if onCreateDirectWithBot && peerBots.length > 0}
          <span class="bf-drop-kind">{pickingDirect ? '▴' : '▾'}</span>
        {/if}
      </button>
      {#if pickingDirect && onCreateDirectWithBot}
        <div class="bf-peer-list" data-testid="chat-direct-peer-list">
          {#each peerBots as peer (peer.id)}
            <button
              type="button"
              role="menuitem"
              class="bf-drop-item bf-peer-item"
              data-testid="chat-direct-peer-{peer.id}"
              onclick={() => {
                directOpenForKey = null;
                onCreateDirectWithBot(peer);
              }}
            >
              <span class="bf-drop-title">{peer.name}</span>
              <span class="bf-drop-kind">{isEn() ? 'DM' : '单聊'}</span>
            </button>
          {/each}
        </div>
      {/if}
      <button
        type="button"
        role="menuitem"
        class="bf-drop-item is-accent"
        data-testid="chat-conv-new-group"
        onclick={onCreateGroup}
      >
        {isEn() ? '+ New Group Chat' : '+ 新建群聊'}
      </button>
      {#if canShowRetired}
        <div class="bf-drop-div" role="separator"></div>
        <button
          type="button"
          role="menuitem"
          class="bf-drop-item"
          aria-expanded={retiredExpanded}
          data-testid="chat-conv-retired-toggle"
          onclick={() => void toggleRetired()}
        >
          <span>{t('历史分身（已收缩）')}</span>
          <span class="bf-drop-kind">{retiredExpanded ? '▴' : '▾'}</span>
        </button>
        {#if retiredExpanded}
          <div class="bf-peer-list" data-testid="chat-conv-retired-list">
            {#if retiredLoading}
              <div class="bf-retired-hint">{t('正在加载…')}</div>
            {:else if retiredError}
              <div class="bf-retired-hint is-err">{retiredError}</div>
            {:else if retiredWorkers.length === 0}
              <div class="bf-retired-hint">{t('暂无已收缩的历史分身')}</div>
            {:else}
              {#each retiredWorkers as worker (worker.id)}
                <button
                  type="button"
                  role="menuitem"
                  class="bf-drop-item bf-peer-item"
                  data-testid="chat-conv-retired-item-{worker.id}"
                  onclick={() => {
                    retiredState = { ...retiredState, expanded: false };
                    onSelectRetiredWorker?.(worker);
                  }}
                >
                  <span class="bf-drop-title">{worker.name}</span>
                  <span class="bf-drop-kind">{formatRetiredRelative(worker.retiredMs)}</span>
                </button>
              {/each}
            {/if}
          </div>
        {/if}
      {/if}
      {/if}
    </div>
  {/if}
</div>

<style>
  .bf-conv-drop.is-compact.is-icon-only {
    width: 34px;
    height: 34px;
    min-width: 34px;
    padding: 0;
    border-radius: 999px;
    justify-content: center;
    gap: 0;
  }
  .bf-retired-hint {
    padding: 4px 7px;
    font-size: 0.7rem;
    color: var(--color-text-muted);
  }
  .bf-retired-hint.is-err {
    color: var(--color-danger);
  }
</style>
