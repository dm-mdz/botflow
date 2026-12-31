<script lang="ts">
  import { untrack } from 'svelte';
  import './account_avatar_editor.css';
  import {
    DEFAULT_USER_PLUSH_LOOK,
    accountStore,
    parseAccountAvatar,
    serializeAccountPlushAvatar,
  } from '../../bindings/account.svelte';
  import { routerStore } from '../../bindings/router.svelte';
  import { AccountAvatar } from '../common';
  import { ModalShell } from '../common';
  import type { PlushLook } from '../common';
  import BotPlushTabs from './BotPlushTabs.svelte';
  import { compressAvatarImageFile } from './account_avatar_image';
  import { clonePlushLook } from '../common';

  type EditorTab = 'image' | 'plush';

  interface Props {
    open?: boolean;
    onClose?: () => void;
    onSaved?: (avatarJson: string) => void;
  }

  let { open, onClose, onSaved }: Props = $props();

  const isOpen = $derived(open ?? routerStore.accountAvatarModalOpen);

  function closeModal(): void {
    if (onClose) onClose();
    else routerStore.accountAvatarModalOpen = false;
  }

  let activeTab = $state<EditorTab>('plush');
  let imageDraftJson = $state('');
  let imageInfo = $state('');
  let plushDraft = $state<PlushLook>(clonePlushLook(DEFAULT_USER_PLUSH_LOOK));
  let fileInputEl: HTMLInputElement | undefined = $state();
  let busy = $state(false);
  let errorMsg = $state<string | null>(null);

  $effect(() => {
    if (!isOpen) return;
    const parsed = parseAccountAvatar(accountStore.avatarJson);
    const plushLook = parsed.plush;
    const rawAvatarJson = accountStore.avatarJson;
    untrack(() => {
      errorMsg = null;
      imageInfo = '';
      if (parsed.kind === 'plush' && plushLook) {
        activeTab = 'plush';
        plushDraft = clonePlushLook(plushLook);
        imageDraftJson = '';
      } else if (parsed.kind === 'image') {
        activeTab = 'image';
        imageDraftJson = rawAvatarJson;
        plushDraft = clonePlushLook(DEFAULT_USER_PLUSH_LOOK);
      } else {
        activeTab = 'plush';
        imageDraftJson = '';
        plushDraft = clonePlushLook(DEFAULT_USER_PLUSH_LOOK);
      }
    });
  });

  const previewAvatarJson = $derived.by(() => {
    if (activeTab === 'plush') return serializeAccountPlushAvatar(plushDraft);
    return imageDraftJson || accountStore.avatarJson;
  });

  const canSave = $derived(activeTab === 'plush' || imageDraftJson.length > 0);

  async function handleFileChange(ev: Event): Promise<void> {
    const input = ev.currentTarget as HTMLInputElement;
    const file = input.files?.[0];
    input.value = '';
    if (!file) return;
    errorMsg = null;
    busy = true;
    try {
      const res = await compressAvatarImageFile(file);
      imageDraftJson = res.avatarJson;
      imageInfo = `${res.dimension}×${res.dimension} · ${Math.max(1, Math.round(res.bytes / 1024))} KB`;
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : '图片处理失败';
    } finally {
      busy = false;
    }
  }

  async function handleSave(): Promise<void> {
    if (busy || !canSave) return;
    busy = true;
    errorMsg = null;
    try {
      const payload =
        activeTab === 'plush' ? serializeAccountPlushAvatar(plushDraft) : imageDraftJson;
      await accountStore.setAvatarJson(payload);
      onSaved?.(payload);
      closeModal();
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : '保存头像失败，请稍后重试';
    } finally {
      busy = false;
    }
  }

  async function handleResetDefault(): Promise<void> {
    if (busy) return;
    busy = true;
    errorMsg = null;
    try {
      await accountStore.setAvatarJson('{}');
      imageDraftJson = '';
      imageInfo = '';
      onSaved?.('');
      closeModal();
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : '恢复默认头像失败';
    } finally {
      busy = false;
    }
  }
</script>

<ModalShell open={isOpen} title="设置账号头像" overlayId="account-avatar-editor" size="lg" onClose={closeModal}>
  <div class="bf-aae-wrap" data-testid="account-avatar-editor-modal">
    <div class="bf-aae-head">
      <h3>设置账号头像</h3>
      <button type="button" class="bf-aae-close" aria-label="关闭" onclick={closeModal}>×</button>
    </div>

    <div class="bf-aae-body">
      <div class="bf-aae-preview" data-avatar-live-preview="true">
        <AccountAvatar
          avatarJson={previewAvatarJson}
          name={accountStore.accountName}
          loggedIn={accountStore.enrolled}
          size={64}
          animated={true}
        />
        <div class="bf-aae-preview-meta">
          <strong>{accountStore.accountName || '我的账号'}</strong>
          <span>
            {#if activeTab === 'plush'}
              定制毛绒形象 · 将自动同步至同账号电脑与手机端
            {:else if imageInfo}
              已裁切压缩（{imageInfo}）· 点击下方保存立即生效
            {:else}
              上传 PNG / JPG / WebP 图片，自动居中裁方并压缩至 96KB 以内
            {/if}
          </span>
        </div>
      </div>

      <div class="bf-aae-tabs" role="tablist" aria-label="头像设置方式">
        <button
          type="button"
          role="tab"
          class="bf-aae-tab"
          class:is-active={activeTab === 'image'}
          aria-selected={activeTab === 'image'}
          data-testid="account-avatar-tab-image"
          onclick={() => (activeTab = 'image')}
        >
          上传图片
        </button>
        <button
          type="button"
          role="tab"
          class="bf-aae-tab"
          class:is-active={activeTab === 'plush'}
          aria-selected={activeTab === 'plush'}
          data-testid="account-avatar-tab-plush"
          onclick={() => (activeTab = 'plush')}
        >
          定制毛绒
        </button>
      </div>

      {#if activeTab === 'image'}
        <div class="bf-aae-upload-box" data-testid="account-avatar-image-panel">
          <input
            bind:this={fileInputEl}
            type="file"
            accept="image/png,image/jpeg,image/webp"
            class="bf-aae-file-input"
            data-testid="account-avatar-file-input"
            onchange={(ev) => void handleFileChange(ev)}
          />
          <button
            type="button"
            class="bf-aae-sec"
            data-testid="account-avatar-pick-btn"
            disabled={busy}
            onclick={() => fileInputEl?.click()}
          >
            {imageDraftJson ? '重新选择图片' : '选择本地图片'}
          </button>
          <p class="bf-aae-hint">支持 PNG / JPG / WebP，自动居中裁方压缩，跨端同步显示</p>
        </div>
      {:else}
        <div class="bf-aae-plush-box" data-testid="account-avatar-plush-panel">
          <BotPlushTabs look={plushDraft} onChange={(next) => (plushDraft = next)} />
        </div>
      {/if}

      {#if errorMsg}
        <p class="bf-aae-err" role="alert" data-testid="account-avatar-error">{errorMsg}</p>
      {/if}
    </div>

    <div class="bf-aae-foot">
      <button
        type="button"
        class="bf-aae-sec"
        data-testid="account-avatar-reset-btn"
        disabled={busy}
        onclick={() => void handleResetDefault()}
      >
        恢复默认
      </button>
      <span class="bf-aae-spacer"></span>
      <button type="button" class="bf-aae-sec" disabled={busy} onclick={closeModal}>取消</button>
      <button
        type="button"
        class="bf-aae-pri"
        data-testid="account-avatar-save-btn"
        disabled={busy || !canSave}
        onclick={() => void handleSave()}
      >
        {busy ? '保存中…' : activeTab === 'plush' ? '保存毛绒头像' : '保存头像'}
      </button>
    </div>
  </div>
</ModalShell>
