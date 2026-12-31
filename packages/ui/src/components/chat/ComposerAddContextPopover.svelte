<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import { isControlOnlyHost, isTouchTabletHost } from '../../app/host_platform_adapter';
  import { UiIcon } from '../common';
  import { attachPopoverDismiss } from '../common';
  import {
    attachmentsFromFileInput,
    pickHostDialogAttachments,
    pickHostDirectoryAttachment,
    type ComposerAttachmentItem,
  } from './composer_attachments';

  interface Props {
    disabled?: boolean;
    canSendAudio?: boolean;
    onAddAttachments: (atts: readonly ComposerAttachmentItem[]) => void;
    onPickAudioFile?: (file: File) => void;
    onInsertPrefix: (prefix: '@' | '/') => void;
  }

  let {
    disabled = false,
    canSendAudio = false,
    onAddAttachments,
    onPickAudioFile,
    onInsertPrefix,
  }: Props = $props();

  const uid = `ctx-${Math.random().toString(36).slice(2, 8)}`;
  const triggerId = `${uid}-trigger`;
  const menuId = `${uid}-menu`;

  let triggerEl: HTMLButtonElement | undefined = $state();
  let popEl: HTMLDivElement | undefined = $state();
  let groupEl: HTMLDivElement | undefined = $state();
  let fileInputEl: HTMLInputElement | undefined = $state();
  let cameraInputEl: HTMLInputElement | undefined = $state();
  let audioInputEl: HTMLInputElement | undefined = $state();
  let isOpen = $state(false);
  let pointerTriggered = false;
  let enterOnOpen = false;

  const hasNativeCommand =
    typeof HTMLButtonElement !== 'undefined' && 'commandForElement' in HTMLButtonElement.prototype;
  const hasNativeFocusgroup =
    typeof HTMLElement !== 'undefined' && 'focusGroup' in HTMLElement.prototype;

  function getMenuItems(): HTMLButtonElement[] {
    if (!groupEl) return [];
    return Array.from(groupEl.querySelectorAll<HTMLButtonElement>('button')).filter(
      (btn) => !btn.disabled && btn.getAttribute('aria-disabled') !== 'true',
    );
  }

  function positionPopover(): void {
    if (!triggerEl || !popEl) return;
    const rect = triggerEl.getBoundingClientRect();
    const pr = popEl.getBoundingClientRect();
    const [popW, popH, m] = [
      pr.width || popEl.offsetWidth || 212,
      pr.height || popEl.offsetHeight || 176,
      8,
    ];
    const [vw, vh] = [window.innerWidth || 1280, window.innerHeight || 800];
    const left = Math.max(m, Math.min(rect.left, vw - popW - m));
    const top = Math.max(
      m,
      rect.top - popH - 8 >= m ? rect.top - popH - 8 : Math.min(vh - popH - m, rect.bottom + 8),
    );
    popEl.style.left = `${Math.round(left)}px`;
    popEl.style.top = `${Math.round(top)}px`;
  }

  function openMenu(fromKeyboard: boolean): void {
    if (!popEl || disabled) return;
    enterOnOpen = fromKeyboard;
    if (typeof popEl.showPopover === 'function') {
      try {
        (
          popEl as HTMLElement & { showPopover: (o?: { source?: HTMLElement }) => void }
        ).showPopover({ source: triggerEl });
      } catch {
        popEl.showPopover();
      }
    } else {
      isOpen = true;
    }
    positionPopover();
  }

  function focusEl(
    el: HTMLElement,
    opts: { preventScroll?: boolean; focusVisible?: boolean },
  ): void {
    try {
      el.focus(opts as Parameters<HTMLElement['focus']>[0]);
    } catch {
      el.focus({ preventScroll: opts.preventScroll });
    }
  }

  function closeMenu(restoreFocus: boolean, fromPointer: boolean): void {
    if (restoreFocus && triggerEl) focusEl(triggerEl, { focusVisible: !fromPointer });
    if (popEl && typeof popEl.hidePopover === 'function') {
      if (popEl.matches(':popover-open')) popEl.hidePopover();
    } else isOpen = false;
  }

  function handleTriggerPointerDown(ev: PointerEvent): void {
    ev.preventDefault();
    pointerTriggered = true;
  }

  function handleTriggerClick(ev: MouseEvent): void {
    const fromKeyboard = !pointerTriggered && ev.detail === 0;
    pointerTriggered = false;
    if (hasNativeCommand) return void (enterOnOpen = fromKeyboard);
    ev.preventDefault();
    if (isOpen) closeMenu(true, !fromKeyboard);
    else openMenu(fromKeyboard);
  }

  function handleTriggerKeyDown(ev: KeyboardEvent): void {
    if (ev.key !== 'ArrowDown' && ev.key !== 'ArrowUp') return;
    ev.preventDefault();
    if (!isOpen) return openMenu(true);
    const items = getMenuItems();
    items[ev.key === 'ArrowUp' ? items.length - 1 : 0]?.focus({ preventScroll: true });
  }

  function handleToggle(ev: Event): void {
    isOpen = (ev as ToggleEvent).newState === 'open';
    if (!isOpen) return;
    positionPopover();
    if (typeof requestAnimationFrame === 'function') requestAnimationFrame(positionPopover);
    if (enterOnOpen) {
      enterOnOpen = false;
      getMenuItems()[0]?.focus({ preventScroll: true });
    } else if (triggerEl) focusEl(triggerEl, { focusVisible: false });
  }

  function handleMenuKeyDown(ev: KeyboardEvent): void {
    if (ev.key === 'Escape') {
      ev.preventDefault();
      ev.stopPropagation();
      return closeMenu(true, false);
    }
    if (ev.key === 'Tab') return closeMenu(false, false);
    if (hasNativeFocusgroup || !['ArrowDown', 'ArrowUp', 'Home', 'End'].includes(ev.key)) return;
    const items = getMenuItems();
    if (items.length === 0) return;
    const cur = items.indexOf(document.activeElement as HTMLButtonElement);
    const next =
      ev.key === 'Home'
        ? 0
        : ev.key === 'End'
          ? items.length - 1
          : cur < 0
            ? 0
            : (cur + (ev.key === 'ArrowUp' ? -1 : 1) + items.length) % items.length;
    ev.preventDefault();
    ev.stopImmediatePropagation();
    items[next]?.focus({ preventScroll: true });
  }

  function handleItemPointerMove(ev: PointerEvent): void {
    focusEl(ev.currentTarget as HTMLButtonElement, { focusVisible: false, preventScroll: true });
  }

  async function pickFiles(): Promise<void> {
    const picked = await pickHostDialogAttachments();
    if (picked === null) fileInputEl?.click();
    else if (picked.length > 0) onAddAttachments(picked);
  }

  async function pickFolder(): Promise<void> {
    const dirAtt = await pickHostDirectoryAttachment();
    if (dirAtt) onAddAttachments([dirAtt]);
  }

  const showCameraAction = $derived(
    isControlOnlyHost() ||
      isTouchTabletHost() ||
      (typeof window !== 'undefined' && Boolean(window.matchMedia?.('(pointer: coarse)').matches)),
  );

  type CtxAction = 'camera' | 'files' | 'folder' | 'audio' | 'mentions' | 'actions';
  type CtxItem = {
    id: CtxAction;
    label: string;
    icon: 'camera' | 'paperclip' | 'folder' | 'music' | 'at-sign' | 'slash-square';
    hint?: string;
  };
  const ctxItems = $derived<readonly CtxItem[]>([
    ...(showCameraAction ? [{ id: 'camera' as const, label: '拍照', icon: 'camera' as const }] : []),
    { id: 'files', label: '文件', icon: 'paperclip' },
    { id: 'folder', label: '文件夹', icon: 'folder' },
    ...(canSendAudio && onPickAudioFile
      ? [{ id: 'audio' as const, label: '音频文件', icon: 'music' as const }]
      : []),
    { id: 'mentions', label: '@ 引用', icon: 'at-sign', hint: '@' },
    { id: 'actions', label: '/ 指令', icon: 'slash-square', hint: '/' },
  ]);

  function activateItem(ev: MouseEvent, action: CtxAction): void {
    const fromPointer = ev.detail !== 0;
    const restoresTrigger = action === 'camera' || action === 'files' || action === 'folder' || action === 'audio';
    closeMenu(restoresTrigger, fromPointer);
    if (action === 'camera') cameraInputEl?.click();
    else if (action === 'files') void pickFiles();
    else if (action === 'folder') void pickFolder();
    else if (action === 'audio') audioInputEl?.click();
    else if (action === 'mentions') onInsertPrefix('@');
    else onInsertPrefix('/');
  }

  $effect(() => {
    if (!isOpen) return;
    positionPopover();
    const onReflow = (): void => positionPopover();
    window.addEventListener('resize', onReflow);
    window.addEventListener('scroll', onReflow, true);
    const detach = attachPopoverDismiss({
      id: menuId,
      getInsideElements: () => [triggerEl, popEl],
      onClose: () => closeMenu(false, true),
    });
    return () => {
      window.removeEventListener('resize', onReflow);
      window.removeEventListener('scroll', onReflow, true);
      detach();
    };
  });
</script>

<input
  bind:this={cameraInputEl}
  type="file"
  accept="image/*"
  capture="environment"
  aria-label={t('拍照')}
  data-testid="composer-camera-file-input"
  class="bf-cp-hidden"
  onchange={(ev) => {
    const added = attachmentsFromFileInput(ev);
    if (added.length > 0) onAddAttachments(added);
  }}
/>
<input
  bind:this={fileInputEl}
  type="file"
  multiple
  class="bf-cp-hidden"
  onchange={(ev) => {
    const added = attachmentsFromFileInput(ev);
    if (added.length > 0) onAddAttachments(added);
  }}
/>
{#if canSendAudio && onPickAudioFile}
  <input
    bind:this={audioInputEl}
    type="file"
    accept="audio/*"
    aria-label={t('选择音频文件')}
    data-testid="composer-audio-file-input"
    class="bf-cp-hidden"
    onchange={(ev) => {
      const input = ev.currentTarget as HTMLInputElement;
      const file = input.files?.[0];
      input.value = '';
      if (file) onPickAudioFile?.(file);
    }}
  />
{/if}

<button
  bind:this={triggerEl}
  id={triggerId}
  type="button"
  class="bf-cp-ghost bf-cp-icon-btn"
  class:is-open={isOpen}
  title={t('添加上下文（文件、文件夹、@ 引用、/ 指令）')}
  aria-label={t('添加上下文')}
  aria-haspopup="menu"
  aria-expanded={isOpen}
  data-testid="composer-attach-btn"
  {disabled}
  {...{ commandfor: menuId, command: 'toggle-popover' } as Record<string, string>}
  onpointerdown={handleTriggerPointerDown}
  onclick={handleTriggerClick}
  onkeydown={handleTriggerKeyDown}
>
  <UiIcon name="plus" size={16} />
</button>
<div
  bind:this={popEl}
  id={menuId}
  popover="auto"
  class="bf-ctx-pop"
  class:is-fallback-open={isOpen}
  data-testid="composer-context-menu"
  ontoggle={handleToggle}
>
  <div class="bf-ctx-title" aria-hidden="true">{t('添加上下文')}</div>
  <div
    bind:this={groupEl}
    class="bf-ctx-group"
    role={hasNativeFocusgroup ? undefined : 'menu'}
    aria-labelledby={triggerId}
    {...{ focusgroup: 'menu nomemory' } as Record<string, string>}
    onkeydown={handleMenuKeyDown}
  >
    {#each ctxItems as item (item.id)}
      <button
        type="button"
        class="bf-ctx-item"
        role={hasNativeFocusgroup ? undefined : 'menuitem'}
        data-testid="ctx-action-{item.id}"
        onpointermove={handleItemPointerMove}
        onclick={(ev) => activateItem(ev, item.id)}
      >
        <span class="bf-ctx-ico" aria-hidden="true">
          {#if item.icon === 'camera'}
            <svg width="15" height="15" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M14.5 4h-5L7 7H4a2 2 0 0 0-2 2v9a2 2 0 0 0 2 2h16a2 2 0 0 0 2-2V9a2 2 0 0 0-2-2h-3l-2.5-3z" /><circle cx="12" cy="13" r="3" /></svg>
          {:else}
            <UiIcon name={item.icon} size={15} />
          {/if}
        </span>
        <span class="bf-ctx-lbl">{t(item.label)}</span>
        {#if item.hint}
          <span class="bf-ctx-hint" aria-hidden="true">{item.hint}</span>
        {/if}
      </button>
    {/each}
  </div>
</div>
