<script lang="ts">
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import type { ConversationItem } from '../../../bindings/chat.svelte';
  import { GroupAvatar } from '../../../components/common';
  import { UiIcon } from '../../../components/common';
  import { formatConvTitle } from './sidebar_tree_model';

  interface Props {
    projId: number;
    convs: readonly ConversationItem[];
    activeConvId: number | null;
    onSelectConv: (projId: number, conv: ConversationItem) => void;
    onOpenGroupConvMenu: (ev: MouseEvent, projId: number, conv: ConversationItem) => void;
  }

  let { projId, convs, activeConvId, onSelectConv, onOpenGroupConvMenu }: Props = $props();
</script>

<div class="bf-tree-collab-head" data-testid="sidebar-collab-head-{projId}">
  <span>{t('协作会话')}</span>
  <span class="bf-tree-cnt">{convs.length}</span>
</div>
{#each convs as conv (conv.id)}
  <button
    type="button"
    class="bf-bot-row bf-tree-conv-btn"
    class:is-active={activeConvId === conv.id}
    data-testid="sidebar-group-conv-{conv.id}"
    onclick={() => onSelectConv(projId, conv)}
    oncontextmenu={(ev) => onOpenGroupConvMenu(ev, projId, conv)}
  >
    {#if conv.memberBotIds.length > 0}
      <GroupAvatar botIds={conv.memberBotIds} size={20} />
    {:else}
      <span class="bf-tree-conv-ico" aria-hidden="true">
        <UiIcon name="users" size={13} />
      </span>
    {/if}
    <span class="bf-bot-name">{formatConvTitle(conv)}</span>
    {#if (conv.unreadCount ?? 0) > 0}<span class="bf-unread-dot"></span>{/if}
    <span class="bf-bot-status">
      {isEn() ? `${conv.memberBotIds.length} bots` : `${conv.memberBotIds.length} 人`}
    </span>
  </button>
{/each}
