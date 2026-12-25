<script lang="ts">
  import './chat-conv-switcher.css';
  import { resolveBotStatusDisplay } from '../../lib/bot-status';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import type { ConversationItem } from '../../stores/chat.svelte';
  import { workspaceStore, type BotItem } from '../../stores/workspace.svelte';
  import BotAvatar from '../common/BotAvatar.svelte';
  import GroupAvatar from '../common/GroupAvatar.svelte';
  import { buildSwitcherConvRows } from './bot-perspective';

  interface Props {
    open: boolean;
    active?: boolean;
    selectedConvId?: number | null;
    selectedLabel?: string;
    anchorBot?: BotItem | null;
    recentConvs: readonly ConversationItem[];
    peerBots?: readonly BotItem[];
    onToggle: () => void;
    onSelectConv: (id: number) => void;
    onCreateDirect: () => void;
    onCreateDirectWithBot?: (peerBot: BotItem) => void;
    onCreateGroup: () => void;
    onSelectRetiredWorker?: (worker: BotItem) => void;
  }

  let {
    open,
    active = false,
    selectedConvId = null,
    selectedLabel = '',
    anchorBot = null,
    recentConvs,
    peerBots = [],
    onToggle,
    onSelectConv,
    onCreateDirect,
    onCreateDirectWithBot,
    onCreateGroup,
    onSelectRetiredWorker,
  }: Props = $props();

  let pickingDirect = $state(false);
  let retiredExpanded = $state(false);
  let retiredLoading = $state(false);
  let retiredError = $state<string | null>(null);
  let retiredWorkers = $state<BotItem[]>([]);
  let lastAnchorKey = '';
  const rows = $derived(buildSwitcherConvRows(recentConvs, anchorBot));
  const canShowRetired = $derived(Boolean(anchorBot && !anchorBot.ephemeral));

  $effect(() => {
    if (!open) {
      pickingDirect = false;
      retiredExpanded = false;
      retiredError = null;
    }
  });

  $effect(() => {
    const key = `${anchorBot?.id ?? 0}:${anchorBot?.botUid ?? ''}`;
    if (key === lastAnchorKey) return;
    lastAnchorKey = key;
    retiredExpanded = false;
    retiredLoading = false;
    retiredError = null;
    retiredWorkers = [];
  });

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
    const next = !retiredExpanded;
    retiredExpanded = next;
    if (!next) return;
    retiredLoading = true;
    retiredError = null;
    try {
      retiredWorkers = await workspaceStore.listRetiredWorkers(
        anchorBot.botUid ?? '',
        anchorBot.projId,
        false,
        anchorBot.id,
      );
    } catch (err) {
      retiredError = err instanceof Error && err.message ? err.message : t('加载历史分身失败');
    } finally {
      retiredLoading = false;
    }
  }

  function handleDirectClick(): void {
    if (onCreateDirectWithBot && peerBots.length > 0) {
      pickingDirect = !pickingDirect;
      return;
    }
    onCreateDirect();
  }
</script>

<div class="bf-sw">
  <button
    type="button"
    class="bf-conv-drop"
    class:is-active={active}
    aria-expanded={open}
    data-testid="chat-conv-switcher-btn"
    onclick={onToggle}
  >
    <span class="bf-conv-drop-lbl">
      {active && selectedLabel ? `${t('会话')}：${selectedLabel}` : t('会话')}
    </span>
    <span aria-hidden="true">▾</span>
  </button>

  {#if open}
    <div class="bf-drop-menu" role="menu" data-testid="chat-conv-switcher-menu">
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
                pickingDirect = false;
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
                    retiredExpanded = false;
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
    </div>
  {/if}
</div>

<style>
  .bf-retired-hint {
    padding: 4px 7px;
    font-size: 0.7rem;
    color: var(--color-text-muted);
  }
  .bf-retired-hint.is-err {
    color: var(--color-danger);
  }
</style>
