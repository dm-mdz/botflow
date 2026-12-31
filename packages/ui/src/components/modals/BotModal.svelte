<script lang="ts">
  import '../../styles/modal_form.css';
  import './bot_plush.css';
  import { untrack } from 'svelte';
  import type { VendorId } from '@botflow/core/protocol';
  import { buildLiveVendorCatalogForDevice, catalogStore } from '../../bindings/catalog.svelte';
  import { routerStore } from '../../bindings/router.svelte';
  import { workspaceStore, type BotItem } from '../../bindings/workspace.svelte';
  import {
    normalizeModelTierSelection,
    resolveModelTierOptions,
    type CodexServiceTier,
  } from '../chat';
  import { ModalShell } from '../common';
  import type { PlushLook } from '../common';
  import BotModalAdvancedSection from './BotModalAdvancedSection.svelte';
  import BotModalAvatarPreview from './BotModalAvatarPreview.svelte';
  import BotModalFooter from './BotModalFooter.svelte';
  import BotModalModelFields from './BotModalModelFields.svelte';
  import BotPlushTabs from './BotPlushTabs.svelte';
  import {
    buildBotModalInitDraft,
    deleteBotSafe,
    fetchBotWorkDir,
    resolveBotWorkDirTarget,
    saveBotWithPlush,
    saveBotWorkDir,
  } from './bot_modal_actions';
  import { defaultPlushLookFor } from '../common';

  interface Props {
    open?: boolean;
    mode?: 'create' | 'edit';
    projId?: number;
    bot?: BotItem | null;
    onClose?: () => void;
    onSaved?: (botId: number) => void;
    onDeleted?: (botId: number) => void;
  }

  let { open, mode, projId, bot, onClose, onSaved, onDeleted }: Props = $props();

  const isOpen = $derived(open ?? routerStore.botModalMode !== null);
  const effectiveMode = $derived<'create' | 'edit'>(mode ?? routerStore.botModalMode ?? 'create');
  const editingBot = $derived<BotItem | null>(
    bot !== undefined
      ? bot
      : effectiveMode === 'edit' && routerStore.botModalTargetId
        ? (workspaceStore.getBot(routerStore.botModalTargetId) ?? null)
        : null,
  );
  const initialProjId = $derived(
    projId ?? (routerStore.projId || workspaceStore.projects[0]?.id || 1),
  );

  let name = $state('');
  let role = $state('');
  let targetProjId = $state<number>(1);
  let groupId = $state('');
  let vendor = $state<VendorId>('agy');
  let model = $state('');
  let reasoningTier = $state('medium');
  let permMode = $state('default');
  let serviceTier = $state<CodexServiceTier>('');
  let rolePrompt = $state('');
  let pinned = $state(false);
  let botWorkDir = $state('');
  let initialBotWorkDir = '';
  let botWorkDirExists = $state<boolean | null>(null);
  let extraDirs = $state<string[]>([]);
  let draftLook = $state<PlushLook>(defaultPlushLookFor('Bot', 'agy'));
  let busy = $state(false);
  let confirmDelete = $state(false);
  let errorMsg = $state<string | null>(null);
  let lastInitKey = '';
  let rolePromptTouched = false;
  let catalogRetryCount = $state(0);

  const projects = $derived(workspaceStore.projects);
  const modalExecDeviceId = $derived(effectiveMode === 'edit' ? (editingBot?.execDeviceId ?? '') : '');
  const vendors = $derived(buildLiveVendorCatalogForDevice(modalExecDeviceId));
  const effectiveProjId = $derived(targetProjId || initialProjId);
  const projectGroups = $derived(workspaceStore.groupsByProject(effectiveProjId));
  const currentVendorMeta = $derived(vendors.find((v) => v.id === vendor) ?? null);
  const liveModels = $derived(currentVendorMeta?.models ?? []);
  const hasLiveModels = $derived(liveModels.length > 0);
  const resolvedTier = $derived(
    resolveModelTierOptions({ vendor, model, tier: reasoningTier, meta: currentVendorMeta }),
  );
  const tierLocked = $derived(
    resolvedTier.embeddedTier && Object.keys(resolvedTier.siblingTierModelMap).length <= 1,
  );
  const supportsExtraDirs = $derived(catalogStore.supportsExtraDirs(vendor));
  const vendorPermModes = $derived(currentVendorMeta?.permModes ?? []);
  const botDirTarget = $derived(resolveBotWorkDirTarget(effectiveMode === 'edit' ? editingBot : null));

  function closeModal(): void {
    if (onClose) onClose();
    else { routerStore.botModalMode = null; routerStore.botModalTargetId = null; }
  }

  $effect(() => {
    if (!isOpen) {
      lastInitKey = '';
      untrack(() => { catalogRetryCount = 0; });
      return;
    }
    const isEdit = effectiveMode === 'edit' && editingBot !== null;
    const initKey = `${effectiveMode}:${editingBot?.id ?? 0}:${initialProjId}`;
    if (initKey === lastInitKey) return;
    lastInitKey = initKey;

    untrack(() => {
      const d = buildBotModalInitDraft(isEdit, editingBot, initialProjId);
      [name, role, targetProjId, groupId, vendor, model, reasoningTier] = [
        d.name, d.role, d.targetProjId, d.groupId, d.vendor, d.model, d.reasoningTier,
      ];
      [permMode, serviceTier, rolePrompt, pinned, extraDirs, draftLook] = [
        d.permMode, d.serviceTier, d.rolePrompt, d.pinned, d.extraDirs, d.draftLook,
      ];
      [confirmDelete, errorMsg] = [false, null];
      botWorkDir = '';
      initialBotWorkDir = '';
      botWorkDirExists = null;
      rolePromptTouched = false;
      catalogRetryCount = 0;
      if (isEdit && editingBot) {
        const expectedKey = initKey;
        void fetchBotWorkDir(editingBot)
          .then((res) => {
            if (lastInitKey !== expectedKey) return;
            botWorkDir = res.localWorkDir;
            initialBotWorkDir = res.localWorkDir;
            botWorkDirExists = res.localWorkDir ? res.pathExists : null;
          })
          .catch(() => undefined);
      }
      // QA-W1-09 & BF-658-FE: Refresh catalog scoped to bot exec device when cold-start or remote bucket missing.
      if (
        (catalogStore.lastRefreshedAt === 0 ||
          !catalogStore.hasLiveModels(d.vendor, modalExecDeviceId) ||
          (modalExecDeviceId && !catalogStore.getDeviceBucket(modalExecDeviceId))) &&
        !catalogStore.loading
      ) {
        void catalogStore.refreshCatalog(false, modalExecDeviceId || undefined).catch(() => undefined);
      }
      const expectedInitKey = initKey;
      if (d.targetProjId > 0) {
        void workspaceStore.loadRoles(d.targetProjId).then((loaded) => {
          if (lastInitKey !== expectedInitKey || rolePromptTouched) return;
          if (isEdit && editingBot?.roleId && !rolePrompt) {
            const found = loaded.find((r) => r.id === editingBot.roleId);
            if (found) rolePrompt = found.rolePrompt;
          }
        }).catch(() => undefined);
      }
    });
  });

  // QA-W1-09: If the modal stays open while cold-start CLI probing finishes asynchronously,
  // gently retry catalog fetch up to 3 times and reactively populate defaultModel/tier once live.
  $effect(() => {
    if (!isOpen || hasLiveModels || catalogStore.loading || catalogRetryCount >= 3) return;
    void catalogStore.lastRefreshedAt;
    const timer = setTimeout(() => {
      catalogRetryCount += 1;
      void catalogStore.refreshCatalog(false, modalExecDeviceId || undefined).catch(() => undefined);
    }, 2000);
    return () => clearTimeout(timer);
  });

  $effect(() => {
    if (!isOpen || effectiveMode !== 'create' || !currentVendorMeta) return;
    if (!model && currentVendorMeta.defaultModel) {
      const norm = normalizeModelTierSelection({
        vendor,
        model: currentVendorMeta.defaultModel,
        tier: reasoningTier || currentVendorMeta.defaultTier,
        meta: currentVendorMeta,
      });
      untrack(() => { model = norm.model; });
      untrack(() => { reasoningTier = norm.tier; });
    }
  });

  function applyModelTier(
    nextVendor: VendorId,
    nextModel: string,
    nextTier: string,
    changed: 'vendor' | 'model' | 'tier',
  ): void {
    const meta = vendors.find((v) => v.id === nextVendor) ?? null;
    const norm = normalizeModelTierSelection({
      vendor: nextVendor, model: nextModel, tier: nextTier, changed, meta,
    });
    model = norm.model;
    reasoningTier = norm.tier;
  }

  function handleVendorChange(next: VendorId): void {
    vendor = next;
    catalogRetryCount = 0;
    if (next !== 'codex') serviceTier = '';
    const meta = vendors.find((v) => v.id === next);
    if (meta) {
      applyModelTier(next, meta.defaultModel, meta.defaultTier, 'vendor');
      permMode = catalogStore.resolvePreservedPermMode(
        next, effectiveMode === 'edit' ? permMode : undefined,
      );
    }
    if (!catalogStore.hasLiveModels(next, modalExecDeviceId) && !catalogStore.loading) {
      void catalogStore.refreshCatalog(false, modalExecDeviceId || undefined).catch(() => undefined);
    }
  }

  async function handleSubmit(ev: SubmitEvent): Promise<void> {
    ev.preventDefault();
    if (busy) return;
    if (!name.trim()) return void (errorMsg = '请输入 Bot 名称');
    [busy, errorMsg] = [true, null];
    try {
      const savedId = await saveBotWithPlush({
        mode: effectiveMode, projId: effectiveProjId, bot: editingBot,
        name, role, groupId, projectGroups, vendor,
        model: resolvedTier.modelId || model, reasoningTier: resolvedTier.effectiveTier,
        fallbackModel: currentVendorMeta?.defaultModel ?? '', permMode,
        serviceTier: vendor === 'codex' ? serviceTier : '',
        rolePrompt, pinned, look: draftLook, extraDirs, supportsExtraDirs,
      });
      const trimmedDir = botWorkDir.trim();
      if (savedId && (trimmedDir !== initialBotWorkDir.trim() || (effectiveMode === 'create' && trimmedDir))) {
        await saveBotWorkDir(editingBot, savedId, trimmedDir).catch(() => undefined);
      }
      if (savedId) onSaved?.(savedId);
      closeModal();
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : '保存 Bot 失败';
    } finally {
      busy = false;
    }
  }

  async function handleDelete(): Promise<void> {
    if (busy || !editingBot) return;
    [busy, errorMsg] = [true, null];
    try {
      await deleteBotSafe(editingBot);
      onDeleted?.(editingBot.id);
      closeModal();
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : '删除 Bot 失败';
    } finally {
      busy = false;
    }
  }
</script>

<ModalShell
  open={isOpen}
  title={effectiveMode === 'create' ? '新建 Bot' : '修改 Bot'}
  overlayId="bot-modal"
  size="lg"
  onClose={closeModal}
>
  <form class="bf-bm-form" data-testid="bot-modal" onsubmit={handleSubmit}>
    <header class="bf-mf-head">
      <h3>{effectiveMode === 'create' ? '新建 Bot' : '修改 Bot'}</h3>
      <button type="button" class="bf-mf-x" aria-label="关闭" onclick={closeModal}>×</button>
    </header>

    <div class="bf-bm-split">
      <div class="bf-bm-left" data-avatar-live-preview="true">
        <BotModalAvatarPreview
          look={draftLook}
          {name}
          {vendor}
          onLookChange={(next) => (draftLook = next)}
          onError={(msg) => (errorMsg = msg)}
        />

        <label class="bf-mf-field">
          <span>Bot 名称</span>
          <input
            type="text"
            class="bf-mf-in"
            data-testid="bot-name-input"
            placeholder="例如：架构师 / 审片员"
            bind:value={name}
          />
        </label>

        {#if projects.length > 0}
          <label class="bf-mf-field">
            <span>所属项目</span>
            <select
              class="bf-mf-in"
              data-testid="bot-proj-select"
              disabled={effectiveMode === 'edit'}
              bind:value={targetProjId}
            >
              {#each projects as p (p.id)}
                <option value={p.id}>{p.name}</option>
              {/each}
            </select>
          </label>
        {/if}

        <BotModalModelFields
          bind:groupId
          {vendor}
          {model}
          bind:serviceTier
          {projectGroups}
          {vendors}
          {currentVendorMeta}
          {liveModels}
          {hasLiveModels}
          {resolvedTier}
          {tierLocked}
          onVendorChange={handleVendorChange}
          onModelChange={(m) => applyModelTier(vendor, m, reasoningTier, 'model')}
          onTierChange={(tier) => applyModelTier(vendor, model, tier, 'tier')}
        />

        <label class="bf-mf-field">
          <span>角色提示词</span>
          <textarea
            class="bf-mf-in bf-mf-ta"
            rows="2"
            data-testid="bot-prompt-input"
            placeholder="定义该 Bot 的职责与协作风格…"
            bind:value={rolePrompt}
            oninput={() => (rolePromptTouched = true)}
          ></textarea>
        </label>

        <label class="bf-mf-chk">
          <input type="checkbox" data-testid="bot-pinned-checkbox" bind:checked={pinned} />
          <span>在侧边栏置顶此 Bot</span>
        </label>

        <BotModalAdvancedSection
          bind:role
          bind:permMode
          bind:botWorkDir
          bind:botWorkDirExists
          bind:extraDirs
          {vendorPermModes}
          {supportsExtraDirs}
          isLocalDevice={botDirTarget.isLocalDevice}
        />

        {#if errorMsg}
          <p class="bf-mf-err" role="alert" data-testid="bot-modal-error">{errorMsg}</p>
        {/if}
      </div>
      <BotPlushTabs look={draftLook} onChange={(next) => (draftLook = next)} />
    </div>

    <BotModalFooter
      mode={effectiveMode}
      canDelete={effectiveMode === 'edit' && editingBot !== null && !editingBot.isManager}
      {busy}
      {confirmDelete}
      onRequestDelete={() => (confirmDelete = true)}
      onCancelDelete={() => (confirmDelete = false)}
      onConfirmDelete={() => void handleDelete()}
      onClose={closeModal}
    />
  </form>
</ModalShell>
