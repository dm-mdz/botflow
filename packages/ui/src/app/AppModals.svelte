<script lang="ts">
  import { interactionRegistry } from '../lib/interaction_registry';
  import { REGISTERED_SHORTCUTS } from '../lib/shortcuts';
  import { formatVoiceHotkeyLabel } from '../lib/voice_hotkey';
  import { prefsStore } from '../bindings/prefs.svelte';
  import { routerStore } from '../bindings/router.svelte';
  import { todosStore, type TodoId, type TodoItem } from '../bindings/todos.svelte';
  import { ensureBuiltinInteractions } from '../components/chat';
  import { ContextMenu } from '../components/common';
  import { LocalMediaGallery } from '../components/common';
  import { ModalShell } from '../components/common';
  import { UiIcon } from '../components/common';
  import { AccountAvatarEditorModal } from '../components/modals';
  import { AccountLoginModal } from '../components/modals';
  import { BotModal } from '../components/modals';
  import { GroupModal } from '../components/modals';
  import { ProjectCopyModal } from '../components/modals';
  import { ProjectModal } from '../components/modals';
  import { ProjectStructureModal } from '../components/modals';
  import { SecureStoreModal } from '../components/modals';
  import { SettingsModal } from '../components/settings';
  import NotificationDrawer from '../shells/wide/sidebar/NotificationDrawer.svelte';

  interface Props {
    notifOpen: boolean;
    lightboxLayout?: 'desktop' | 'compact';
    onCloseNotif: () => void;
    onJumpTodo: (todo: TodoItem) => void;
    onAnswerTodo: (todoId: TodoId, answer: string) => void | Promise<void>;
    onOpenApprovals?: () => void;
  }

  let { notifOpen, lightboxLayout, onCloseNotif, onJumpTodo, onAnswerTodo, onOpenApprovals }: Props = $props();

  const autoPromptedInteractionIds = new Set<string>();

  $effect(() => {
    ensureBuiltinInteractions();
    const items = todosStore.items;
    for (const item of items) {
      const req = interactionRegistry.normalizeTodo(item);
      const reg = interactionRegistry.resolve(req.kind);
      if (!reg?.autoOpenModal) continue;
      if (autoPromptedInteractionIds.has(req.id)) continue;
      autoPromptedInteractionIds.add(req.id);
      if (routerStore.secureStoreTodoId === null) {
        reg.onAutoOpenModal?.(req);
      }
      break;
    }
  });

  const isMac =
    typeof navigator !== 'undefined' && /Mac/i.test(navigator.platform || navigator.userAgent);

  const routerCtxItems = $derived(
    (routerStore.contextMenu?.items ?? []).map((it) => ({
      id: it.id,
      label: it.label,
      danger: it.danger,
      disabled: it.disabled,
      hint: it.shortcut,
      onClick: it.onSelect,
    })),
  );
</script>

<NotificationDrawer
  open={notifOpen}
  onClose={onCloseNotif}
  {onJumpTodo}
  {onAnswerTodo}
  onOpenApprovals={onOpenApprovals ??
    (() => {
      onCloseNotif();
      routerStore.openApprovalsCenter();
    })}
/>
<LocalMediaGallery layout={lightboxLayout} />
<SettingsModal />
<SecureStoreModal />
<ProjectModal />
<ProjectCopyModal
  onCopied={(newId) => {
    if (newId > 0) {
      routerStore.projId = newId;
      routerStore.homeScopeAll = false;
    }
  }}
/>
<ProjectStructureModal
  onImported={(newId) => {
    if (newId > 0) {
      routerStore.projId = newId;
      routerStore.homeScopeAll = false;
    }
  }}
/>
<BotModal />
<GroupModal />
<AccountLoginModal />
<AccountAvatarEditorModal />

<ContextMenu
  open={routerStore.contextMenu !== null}
  x={routerStore.contextMenu?.x ?? 0}
  y={routerStore.contextMenu?.y ?? 0}
  items={routerCtxItems}
  overlayId="router-ctx"
  onClose={() => (routerStore.contextMenu = null)}
/>

<ModalShell
  open={routerStore.shortcutsHelpOpen}
  title="键盘快捷键清单"
  overlayId="shortcuts-help"
  size="md"
  onClose={() => (routerStore.shortcutsHelpOpen = false)}
>
  <div class="bf-sc-box" data-testid="shortcuts-help-modal">
    <header class="bf-sc-head">
      <h3><UiIcon name="keyboard" size={16} /> 快捷键清单</h3>
      <button
        type="button"
        class="bf-sc-x"
        aria-label="关闭快捷键清单"
        onclick={() => (routerStore.shortcutsHelpOpen = false)}
      >
        <UiIcon name="x" size={15} />
      </button>
    </header>
    <div class="bf-sc-list">
      {#each REGISTERED_SHORTCUTS as def (def.id)}
        <div class="bf-sc-row">
          <span>{def.description}</span>
          <kbd class="bf-sc-kbd">
            {def.id === 'voice.toggle'
              ? formatVoiceHotkeyLabel(prefsStore.voiceHotkey, isMac)
              : isMac
                ? def.macLabel
                : def.winLinuxLabel}
          </kbd>
        </div>
      {/each}
    </div>
  </div>
</ModalShell>

<style>
  .bf-sc-box {
    display: flex;
    flex-direction: column;
    gap: 12px;
    padding: 16px;
  }
  .bf-sc-head {
    display: flex;
    align-items: center;
    justify-content: space-between;
  }
  .bf-sc-head h3 {
    margin: 0;
    display: flex;
    align-items: center;
    gap: 8px;
    font-size: 0.96rem;
  }
  .bf-sc-x {
    border: none;
    background: transparent;
    color: var(--color-text-muted);
    cursor: pointer;
    padding: 4px;
    border-radius: var(--radius-sm);
  }
  .bf-sc-list {
    display: flex;
    flex-direction: column;
    gap: 6px;
  }
  .bf-sc-row {
    display: flex;
    justify-content: space-between;
    align-items: center;
    padding: 6px 8px;
    border-radius: var(--radius-sm);
    background: var(--color-surface-elevated);
    font-size: 0.82rem;
  }
  .bf-sc-kbd {
    font-family: var(--font-mono);
    font-size: 0.74rem;
    padding: 2px 6px;
    border-radius: 4px;
    background: var(--color-bg-canvas);
    border: 1px solid var(--color-border-strong);
    color: var(--color-text-secondary);
  }
</style>
