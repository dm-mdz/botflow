<script lang="ts">
  import './chat-header-bar.css';
  import { resolveBotStatusDisplay } from '../../lib/bot-status';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import type { ConversationItem } from '../../stores/chat.svelte';
  import { presenceStore } from '../../stores/presence.svelte';
  import type { WorkbenchTab } from '../../stores/router.svelte';
  import { streamStore } from '../../stores/stream.svelte';
  import type { BotItem, ProjectItem } from '../../stores/workspace.svelte';
  import BotAvatar from '../common/BotAvatar.svelte';
  import GroupAvatar from '../common/GroupAvatar.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import { attachPopoverDismiss } from '../common/popover-dismiss';
  import ChatConvSwitcher from './ChatConvSwitcher.svelte';
  import ChatMoreMenu from './ChatMoreMenu.svelte';
  import GroupMembersPopover from './GroupMembersPopover.svelte';
  import type { ChatPerspective } from './bot-perspective';

  interface Props {
    projId: number;
    convId: number;
    project: ProjectItem | null;
    conv: ConversationItem | null;
    primaryBot: BotItem | null;
    recentConvs: readonly ConversationItem[];
    peerBots?: readonly BotItem[];
    perspective: ChatPerspective;
    selectedSessionConvId?: number | null;
    selectedSessionLabel?: string;
    perspectiveIndicator?: string;
    showPerspectiveBar?: boolean;
    workbenchOpen: boolean;
    activeWorkbenchTab?: WorkbenchTab | null;
    searchOpen?: boolean;
    handoffSummary: boolean;
    botPaused: boolean;
    onChangePerspective: (next: 'dialog' | 'bot') => void;
    onSelectConv: (id: number) => void;
    onCreateDirect: () => void;
    onCreateDirectWithBot?: (peerBot: BotItem) => void;
    onCreateGroup: () => void;
    onToggleWorkbench: () => void;
    onToggleSearch?: () => void;
    onOpenWorkbenchTab: (tab: WorkbenchTab) => void;
    onToggleHandoff: (next: boolean) => void;
    onTriggerHandoff?: () => void;
    onLoadFullHistory: () => void;
    onTogglePauseBot: () => void;
    onCopyTranscript: () => void;
    onExportMarkdown?: () => void;
    onExportHtml?: () => void;
    onClearDraft: () => void;
    onDirectBot?: (bot: BotItem) => void;
    onSelectRetiredWorker?: (worker: BotItem) => void;
  }

  let {
    projId,
    convId,
    project,
    conv,
    primaryBot,
    recentConvs,
    peerBots = [],
    perspective,
    selectedSessionConvId = null,
    selectedSessionLabel = '',
    perspectiveIndicator = '',
    showPerspectiveBar = false,
    workbenchOpen,
    searchOpen = false,
    handoffSummary,
    botPaused,
    onChangePerspective,
    onSelectConv,
    onCreateDirect,
    onCreateDirectWithBot,
    onCreateGroup,
    onToggleWorkbench,
    onToggleSearch,
    onOpenWorkbenchTab,
    onToggleHandoff,
    onTriggerHandoff,
    onLoadFullHistory,
    onTogglePauseBot,
    onCopyTranscript,
    onExportMarkdown,
    onExportHtml,
    onClearDraft,
    onDirectBot,
    onSelectRetiredWorker,
  }: Props = $props();

  let openMenu = $state<'convs' | 'more' | 'members' | null>(null);
  let membersAnchorEl: HTMLDivElement | undefined = $state();
  let convsAnchorEl: HTMLDivElement | undefined = $state();
  let moreAnchorEl: HTMLDivElement | undefined = $state();

  const activeStream = $derived(streamStore.getHot(convId));
  const isStreaming = $derived(
    Boolean(activeStream?.active) || (primaryBot ? presenceStore.isBusy(primaryBot.id) : false),
  );
  const botStatusDisp = $derived(primaryBot ? resolveBotStatusDisplay(primaryBot) : null);
  const headerAvatarStatus = $derived(
    botStatusDisp?.status === 'idle' && isStreaming ? 'thinking' : (botStatusDisp?.status ?? null),
  );
  const isStandaloneGroup = $derived(!showPerspectiveBar && conv?.isGroup === true);
  const isMac = $derived.by(() => {
    if (typeof window !== 'undefined' && window.bfHost?.windowChromeStyle) {
      return window.bfHost.windowChromeStyle === 'mac';
    }
    return typeof navigator !== 'undefined' && /Mac/i.test(navigator.platform || navigator.userAgent);
  });

  function closeMenus(): void {
    openMenu = null;
  }

  $effect(() => {
    const active = openMenu;
    if (active === null) return;
    return attachPopoverDismiss({
      id: `chat-header-${active}`,
      getInsideElements: () => [
        active === 'members' ? membersAnchorEl : active === 'convs' ? convsAnchorEl : moreAnchorEl,
      ],
      onClose: closeMenus,
    });
  });
</script>

<header class="bf-ch-wrap">
  <div class="bf-ch-head">
    <div class="bf-ch-grp bf-ch-main-grp">
      {#if isStandaloneGroup && conv}
        <div class="bf-ch-anchor" bind:this={membersAnchorEl}>
          <button
            type="button"
            class="bf-ch-grp-btn"
            title={t('查看群成员列表')}
            aria-label={t('查看群成员列表')}
            aria-expanded={openMenu === 'members'}
            data-testid="chat-group-members-btn"
            onclick={() => (openMenu = openMenu === 'members' ? null : 'members')}
          >
            <GroupAvatar botIds={conv.memberBotIds} size={26} />
          </button>
          <GroupMembersPopover
            open={openMenu === 'members'}
            {conv}
            onClose={closeMenus}
            onDirectChat={onDirectBot}
          />
        </div>
      {:else}
        <button
          type="button"
          class="bf-ch-grp-btn"
          class:is-active={workbenchOpen}
          title={workbenchOpen ? t('收起 Bot 私有空间') : t('展开 Bot 私有空间')}
          aria-label={workbenchOpen ? t('收起 Bot 私有空间') : t('展开 Bot 私有空间')}
          aria-pressed={workbenchOpen}
          data-testid="chat-header-avatar-btn"
          onclick={onToggleWorkbench}
        >
          <BotAvatar
            botId={primaryBot?.id}
            name={primaryBot?.name ?? conv?.title ?? 'Bot'}
            vendor={primaryBot?.vendor}
            status={headerAvatarStatus}
            showStatus={true}
            size={26}
            interactive={false}
          />
        </button>
      {/if}
      <h2
        class="bf-ch-name"
        title={project?.name ?? t('项目 #{id}', { id: projId })}
        data-testid="chat-header-title"
      >
        {showPerspectiveBar
          ? (primaryBot?.name ?? conv?.title ?? t('会话 #{id}', { id: convId }))
          : (conv?.title ?? primaryBot?.name ?? t('会话 #{id}', { id: convId }))}
      </h2>

      {#if showPerspectiveBar}
        <span class="bf-ch-div" aria-hidden="true"></span>
        <div class="bf-ch-persp-inline" data-testid="chat-perspective-bar">
          <div
            class="bf-ch-seg"
            role="tablist"
            aria-label={t('视图视角')}
            data-testid="chat-perspective-seg"
          >
            <button
              type="button"
              role="tab"
              class="bf-ch-seg-b"
              class:is-active={perspective === 'dialog'}
              aria-selected={perspective === 'dialog'}
              data-testid="chat-perspective-dialog"
              onclick={() => onChangePerspective('dialog')}
            >
              {isEn() ? 'Dialog' : '对话视角'}
            </button>
            <button
              type="button"
              role="tab"
              class="bf-ch-seg-b"
              class:is-active={perspective === 'bot'}
              aria-selected={perspective === 'bot'}
              data-testid="chat-perspective-bot"
              onclick={() => onChangePerspective('bot')}
            >
              {isEn() ? 'Bot View' : 'Bot 视角'}
            </button>
          </div>

          <div class="bf-ch-anchor" bind:this={convsAnchorEl}>
            <ChatConvSwitcher
              open={openMenu === 'convs'}
              active={perspective === 'session'}
              selectedConvId={selectedSessionConvId}
              selectedLabel={selectedSessionLabel}
              anchorBot={primaryBot}
              {recentConvs}
              {peerBots}
              onToggle={() => (openMenu = openMenu === 'convs' ? null : 'convs')}
              onSelectConv={(id) => (closeMenus(), onSelectConv(id))}
              onCreateDirect={() => (closeMenus(), onCreateDirect())}
              onCreateDirectWithBot={onCreateDirectWithBot
                ? (peerBot) => (closeMenus(), onCreateDirectWithBot(peerBot))
                : undefined}
              onCreateGroup={() => (closeMenus(), onCreateGroup())}
              onSelectRetiredWorker={onSelectRetiredWorker
                ? (worker) => (closeMenus(), onSelectRetiredWorker(worker))
                : undefined}
            />
          </div>

          {#if perspectiveIndicator}
            <span class="bf-ch-persp-ind" data-testid="chat-perspective-indicator">
              {perspectiveIndicator}
            </span>
          {/if}
        </div>
      {/if}
    </div>

    <div class="bf-ch-grp bf-ch-right-grp" role="toolbar" aria-label={t('对话与工作区操作')}>
      {#if onToggleSearch}
        <button
          type="button"
          class="bf-ch-btn bf-ch-ib"
          class:is-active={searchOpen}
          title={isMac ? t('搜索会话消息 (⌘F)') : t('搜索会话消息 (Ctrl+F)')}
          aria-label={t('搜索会话消息')}
          aria-pressed={searchOpen}
          data-testid="chat-search-btn"
          onclick={onToggleSearch}
        >
          <UiIcon name="search" size={15} />
        </button>
      {/if}
      <div class="bf-ch-anchor" bind:this={moreAnchorEl}>
        <button
          type="button"
          class="bf-ch-btn bf-ch-ib"
          class:is-active={openMenu === 'more'}
          title={t('对话更多操作')}
          aria-label={t('对话更多操作')}
          aria-expanded={openMenu === 'more'}
          data-testid="chat-more-btn"
          onclick={() => (openMenu = openMenu === 'more' ? null : 'more')}
        >
          <UiIcon name="more-vertical" size={16} />
        </button>
        <ChatMoreMenu
          open={openMenu === 'more'}
          {handoffSummary}
          {botPaused}
          onToggleHandoff={(v) => (onToggleHandoff(v), closeMenus())}
          onTriggerHandoff={onTriggerHandoff ? () => (closeMenus(), onTriggerHandoff()) : undefined}
          onLoadFullHistory={() => (closeMenus(), onLoadFullHistory())}
          onAttachTerminal={() => (closeMenus(), onOpenWorkbenchTab('terminal'))}
          onTogglePauseBot={() => (closeMenus(), onTogglePauseBot())}
          onCopyTranscript={() => (closeMenus(), onCopyTranscript())}
          onExportMarkdown={onExportMarkdown ? () => (closeMenus(), onExportMarkdown()) : undefined}
          onExportHtml={onExportHtml ? () => (closeMenus(), onExportHtml()) : undefined}
          onClearDraft={() => (closeMenus(), onClearDraft())}
        />
      </div>
    </div>
  </div>
</header>
