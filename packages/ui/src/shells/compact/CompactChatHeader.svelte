<script lang="ts">
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { chatStore, type ConversationItem } from '../../bindings/chat.svelte';
  import type { BotItem } from '../../bindings/workspace.svelte';
  import { ChatConvSwitcher, GroupMembersPopover, type ChatPerspective } from '../../components/chat';
  import { attachPopoverDismiss, BotAvatar, GroupAvatar, UiIcon } from '../../components/common';
  import type { PhoneChatPerspectiveId } from './compact_chat_perspective';
  import { BACK_PRIORITY, registerCompactBackHandler } from './compact_back_stack';

  interface Props {
    convId: number;
    projId: number;
    resolvedBotId: number;
    conv?: ConversationItem;
    bot?: BotItem;
    anchorBot?: BotItem | null;
    convTitle?: string;
    isStreaming: boolean;
    perspective: ChatPerspective;
    selectedSessionConvId?: number | null;
    selectedSessionLabel?: string;
    recentConvs?: readonly ConversationItem[];
    peerBots?: readonly BotItem[];
    onBack: () => void;
    onOpenBotSpace: (botId: number, projId: number) => void;
    onSelectPerspective: (next: PhoneChatPerspectiveId) => void;
    onSelectConv?: (id: number) => void;
    onCreateDirect?: () => void;
    onCreateDirectWithBot?: (peerBot: BotItem) => void;
    onCreateGroup?: () => void;
    onSelectRetiredWorker?: (worker: BotItem) => void;
    closeSignal?: number;
    onPopoverOpen?: () => void;
  }

  let {
    convId, projId, resolvedBotId, conv, bot, anchorBot = null, convTitle, isStreaming, perspective,
    selectedSessionConvId = null, selectedSessionLabel = '', recentConvs = [], peerBots = [],
    onBack, onOpenBotSpace, onSelectPerspective, onSelectConv, onCreateDirect, onCreateDirectWithBot,
    onCreateGroup, onSelectRetiredWorker, closeSignal = 0, onPopoverOpen,
  }: Props = $props();

  type HeaderPopoverKind = 'convs' | 'group' | null;
  let headerPop = $state<{ scope: string; kind: Exclude<HeaderPopoverKind, null> } | null>(null);
  let dissolvingGroup = $state(false);
  let avatarBtnEl: HTMLButtonElement | undefined = $state();
  let identEl: HTMLDivElement | undefined = $state();
  let groupPopEl: HTMLDivElement | undefined = $state();
  let convsAnchorEl: HTMLDivElement | undefined = $state();

  const popScope = $derived(`${convId}:${closeSignal}`);
  const activeHeaderPop = $derived<HeaderPopoverKind>(headerPop?.scope === popScope ? headerPop.kind : null);
  const convsOpen = $derived(activeHeaderPop === 'convs');
  const groupMembersOpen = $derived(activeHeaderPop === 'group');
  const isGroupConv = $derived(Boolean(conv?.isGroup));
  const switcherAnchorBot = $derived(anchorBot ?? bot ?? null);
  const activePerspective = $derived<PhoneChatPerspectiveId>(perspective === 'bot' ? 'bot' : 'dialog');

  const closeHeaderPop = (): void => { headerPop = null; };

  function toggleHeaderPop(kind: Exclude<HeaderPopoverKind, null>): boolean {
    const opening = activeHeaderPop !== kind;
    headerPop = opening ? { scope: popScope, kind } : null;
    if (opening) onPopoverOpen?.();
    return opening;
  }

  function handleToggleConvs(): void {
    toggleHeaderPop('convs');
  }

  function handleSelectPerspective(next: PhoneChatPerspectiveId): void {
    closeHeaderPop();
    onSelectPerspective(next);
  }

  function handleIdentityTap(): void {
    if (isGroupConv) {
      toggleHeaderPop('group');
      return;
    }
    if (resolvedBotId > 0) onOpenBotSpace(resolvedBotId, projId);
  }

  async function handleDissolveGroup(): Promise<void> {
    if (!conv || !conv.isGroup || dissolvingGroup) return;
    dissolvingGroup = true;
    try {
      await chatStore.dissolveConversation(conv.id);
      closeHeaderPop();
      onBack();
    } finally {
      dissolvingGroup = false;
    }
  }

  $effect(() => {
    const kind = activeHeaderPop;
    if (kind === null) return;
    return attachPopoverDismiss({
      id: `compact-header-${kind}-${convId}`,
      getInsideElements: () => (kind === 'convs' ? [convsAnchorEl] : [avatarBtnEl, identEl, groupPopEl]),
      onClose: () => { if (activeHeaderPop === kind) closeHeaderPop(); },
    });
  });
  $effect(() =>
    registerCompactBackHandler(BACK_PRIORITY.CHAT_POPOVER, 'composer_or_header_popover', () => {
      if (activeHeaderPop === null) return false;
      closeHeaderPop();
      return true;
    }),
  );
</script>

<header class="ph-chat-header" data-testid="phone-chat-header">
  <div class="ph-chat-header-top">
    <button type="button" class="ph-circle-btn" aria-label={t('返回')} data-testid="phone-chat-back-btn" onclick={onBack}>
      <UiIcon name="chevron-left" size={18} />
    </button>
    <button bind:this={avatarBtnEl} type="button" class="ph-chat-avatar-btn" aria-label={isGroupConv ? (isEn() ? 'Group Members' : '群聊成员') : t('打开 Bot 工作空间')} data-testid="phone-chat-botspace-trigger" onclick={handleIdentityTap}>
      {#if isGroupConv && conv}
        <GroupAvatar botIds={conv.memberBotIds} size={50} />
      {:else}
        <BotAvatar botId={bot?.id} avatarJson={bot?.avatarJson} name={bot?.name ?? convTitle ?? 'Bot'} size={54} showStatus={true} showProps={isStreaming} animated={isStreaming} />
      {/if}
    </button>
    <div class="ph-chat-header-right">
      <div bind:this={convsAnchorEl} class="ph-convs-host">
        <ChatConvSwitcher
          compact={true} open={convsOpen} active={perspective === 'session'} perspective={activePerspective}
          showThreads={Boolean(switcherAnchorBot && onSelectConv)}
          selectedConvId={perspective === 'session' ? selectedSessionConvId : convId}
          selectedLabel={selectedSessionLabel}
          anchorBot={switcherAnchorBot} {recentConvs} {peerBots}
          onToggle={handleToggleConvs}
          onChangePerspective={handleSelectPerspective}
          onSelectConv={(id) => { closeHeaderPop(); onSelectConv?.(id); }}
          onCreateDirect={() => { closeHeaderPop(); onCreateDirect?.(); }}
          onCreateDirectWithBot={onCreateDirectWithBot ? (p) => { closeHeaderPop(); onCreateDirectWithBot(p); } : undefined}
          onCreateGroup={() => { closeHeaderPop(); onCreateGroup?.(); }}
          onSelectRetiredWorker={onSelectRetiredWorker ? (w) => { closeHeaderPop(); onSelectRetiredWorker(w); } : undefined}
        />
      </div>
    </div>
  </div>

  <div class="ph-chat-ident-stack" bind:this={identEl}>
    <button type="button" class="ph-chat-name-btn" data-testid={isGroupConv ? 'phone-chat-group-members-btn' : 'phone-chat-name-btn'} onclick={handleIdentityTap}>
      <span>{isGroupConv ? (convTitle ?? t('对话')) : (bot?.name ?? convTitle ?? t('对话'))}</span>
      <UiIcon name="chevron-right" size={14} />
    </button>
  </div>

  {#if groupMembersOpen && isGroupConv && conv}
    <div bind:this={groupPopEl} class="ph-exec-pop" role="dialog" aria-label={isEn() ? 'Group Members' : '群聊成员'} data-testid="phone-chat-group-members-sheet">
      <GroupMembersPopover open={true} {conv} onClose={closeHeaderPop} />
      <button type="button" class="ph-group-dissolve-btn" disabled={dissolvingGroup} data-testid="phone-group-dissolve-btn" onclick={() => void handleDissolveGroup()}>
        {dissolvingGroup ? t('处理中…') : (isEn() ? 'Dissolve Group' : '解散群聊')}
      </button>
    </div>
  {/if}
</header>
