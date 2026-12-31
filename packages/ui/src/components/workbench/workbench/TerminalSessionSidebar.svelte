<script lang="ts">
  import { UiIcon } from '../../common';

  interface Props {
    sessions: ReadonlyArray<{ id: number; label: string; exited?: boolean }>;
    activeTermId: number | null;
    onSelect: (id: number) => void;
    onClose: (id: number) => void;
  }

  let { sessions, activeTermId, onSelect, onClose }: Props = $props();
</script>

<div class="bf-t-list" role="tablist" aria-label="终端列表" data-testid="term-session-list">
  {#each sessions as s (s.id)}
    <div class="bf-t-item" class:is-active={activeTermId === s.id}>
      <button
        type="button"
        role="tab"
        class="bf-t-item-sel"
        aria-selected={activeTermId === s.id}
        title={s.label}
        onclick={() => onSelect(s.id)}
        data-testid="term-session-{s.id}"
      >
        <UiIcon name="terminal" size={13} />
        <span class="bf-t-item-label">{s.label}</span>
      </button>
      <button
        type="button"
        class="bf-t-item-del"
        aria-label="关闭 {s.label}"
        title="关闭 {s.label}"
        onclick={() => onClose(s.id)}
        data-testid="term-del-{s.id}"
      >
        <UiIcon name="trash" size={12} />
      </button>
    </div>
  {/each}
</div>
