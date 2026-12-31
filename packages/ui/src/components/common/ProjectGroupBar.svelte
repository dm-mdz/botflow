<script lang="ts">
  import './project_group_bar.css';
  import type { Snippet } from 'svelte';
  import { t } from '../../lib/i18n/index.svelte';
  import type { ProjectGroupItem, ProjectGroupLeadEntry } from '../../bindings/project_groups.svelte';
  import type { BotItem, ProjectItem } from '../../bindings/workspace.svelte';
  import BotAvatar from './BotAvatar.svelte';
  import UiIcon from './UiIcon.svelte';

  interface Props {
    group: ProjectGroupItem;
    entries: readonly ProjectGroupLeadEntry[];
    onToggle: (groupId: string) => void;
    onClickLeadBot: (proj: ProjectItem, bot?: BotItem | null) => void;
    draggable?: boolean;
    isDragging?: boolean;
    dropMode?: 'before' | 'after' | 'into' | null;
    dragDeltaY?: number;
    children: Snippet;
  }

  let {
    group,
    entries,
    onToggle,
    onClickLeadBot,
    draggable = false,
    isDragging = false,
    dropMode = null,
    dragDeltaY = 0,
    children,
  }: Props = $props();

  function handleBarKeydown(ev: KeyboardEvent): void {
    if (ev.target !== ev.currentTarget) return;
    if (ev.key === 'Enter' || ev.key === ' ') {
      ev.preventDefault();
      onToggle(group.id);
    }
  }
</script>

<section class="bf-pg-wrap" data-testid="project-group-section-{group.id}">
  <div
    class="bf-pg-bar"
    class:is-expanded={!group.collapsed}
    class:is-draggable={draggable}
    class:is-dragging={isDragging}
    class:is-drop-before={dropMode === 'before'}
    class:is-drop-after={dropMode === 'after'}
    class:is-drop-into={dropMode === 'into'}
    style:transform={isDragging ? `translate3d(0, ${dragDeltaY}px, 0) scale(1.02)` : undefined}
    role="button"
    tabindex="0"
    aria-expanded={!group.collapsed}
    aria-label={t('项目分组 {name}', { name: group.name })}
    data-testid="project-group-bar-{group.id}"
    data-board-drag-kind={draggable ? 'group' : undefined}
    data-board-drag-id={draggable ? group.id : undefined}
    onclick={() => onToggle(group.id)}
    onkeydown={handleBarKeydown}
  >
    <div class="bf-pg-avatars" data-testid="project-group-avatars-{group.id}">
      {#if entries.length === 0}
        <span class="bf-pg-empty-hint">{t('暂无项目')}</span>
      {:else}
        {#each entries as entry (entry.proj.id)}
          <button
            type="button"
            class="bf-pg-avatar-btn"
            aria-label={entry.leadBot?.name ?? entry.proj.name}
            title={entry.leadBot ? `${entry.proj.name} · ${entry.leadBot.name}` : entry.proj.name}
            data-testid="project-group-avatar-{group.id}-{entry.proj.id}"
            onclick={(ev) => {
              ev.stopPropagation();
              onClickLeadBot(entry.proj, entry.leadBot);
            }}
          >
            <BotAvatar
              botId={entry.leadBot?.id}
              avatarJson={entry.leadBot?.avatarJson}
              name={entry.leadBot?.name ?? entry.proj.name}
              size={32}
              showStatus={true}
              showProps={entry.busy}
              animated={entry.busy}
            />
          </button>
        {/each}
      {/if}
    </div>

    <span class="bf-pg-tag" title={group.name} data-testid="project-group-tag-{group.id}">
      {group.name}
    </span>

    <span class="bf-pg-chev" aria-hidden="true" data-testid="project-group-chevron-{group.id}">
      <UiIcon name="chevron-right" size={15} />
    </span>
  </div>

  {#if !group.collapsed}
    <div class="bf-pg-body" data-testid="project-group-body-{group.id}">
      {@render children()}
    </div>
  {/if}
</section>
