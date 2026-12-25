<script lang="ts">
  import './modal-form.css';
  import './bot-plush.css';
  import { untrack } from 'svelte';
  import type { VendorId } from '../../gen/vendors.gen';
  import { t } from '../../lib/i18n/index.svelte';
  import { formatModelDisplayLabel } from '../../lib/model-display';
  import { buildLiveVendorCatalogForDevice, catalogStore } from '../../stores/catalog.svelte';
  import { routerStore } from '../../stores/router.svelte';
  import { workspaceStore, type BotItem } from '../../stores/workspace.svelte';
  import {
    formatReasoningTierLabel,
    normalizeModelTierSelection,
    resolveModelTierOptions,
    type CodexServiceTier,
  } from '../chat/composer-selection';
  import BotAvatar from '../common/BotAvatar.svelte';
  import ModalShell from '../common/ModalShell.svelte';
  import type { PlushLook } from '../common/plush-presets';
  import BotModalAdvancedSection from './BotModalAdvancedSection.svelte';
  import BotModalFooter from './BotModalFooter.svelte';
  import BotPlushTabs from './BotPlushTabs.svelte';
  import {
    buildBotModalInitDraft,
    deleteBotSafe,
    fetchBotWorkDir,
    parsePlushStyleJson,
    resolveBotWorkDirTarget,
    saveBotWithPlush,
    saveBotWorkDir,
  } from './bot-modal-actions';
  import { defaultPlushLookFor } from '../common/plush-catalog';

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
  let vaultFillTerm = $state(false);
  let vaultFillBrowser = $state(false);
  let botWorkDir = $state('');
  let initialBotWorkDir = '';
  let botWorkDirExists = $state<boolean | null>(null);
  let extraDirs = $state<string[]>([]);
  let draftLook = $state<PlushLook>(defaultPlushLookFor('Bot', 'agy'));
  let busy = $state(false);
  let confirmDelete = $state(false);
  let errorMsg = $state<string | null>(null);
  let styleFileEl: HTMLInputElement | undefined = $state();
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
      catalogRetryCount = 0;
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
      vaultFillTerm = d.vaultFillTerm;
      vaultFillBrowser = d.vaultFillBrowser;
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
      model = norm.model;
      reasoningTier = norm.tier;
    }
  });

  async function handleImportStyle(ev: Event): Promise<void> {
    const input = ev.currentTarget as HTMLInputElement;
    const file = input.files?.[0];
    input.value = '';
    if (!file) return;
    const res = parsePlushStyleJson(await file.text(), draftLook);
    if (res.ok) [draftLook, errorMsg] = [res.look, null];
    else errorMsg = res.error;
  }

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
        vaultFillTerm, vaultFillBrowser,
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
      <div class="bf-bm-left">
        <div class="bf-bm-preview">
          <BotAvatar look={draftLook} name={name || 'Bot'} {vendor} size={112} showStatus={false} />
          <p class="bf-bm-hint">本体、眼睛、眼镜和装饰都在右侧调整。</p>
          <input
            bind:this={styleFileEl}
            type="file"
            accept=".json,application/json"
            class="bf-bm-hidden"
            data-testid="bot-import-style-input"
            onchange={(ev) => void handleImportStyle(ev)}
          />
          <button
            type="button"
            class="bf-bm-import-btn"
            data-testid="bot-import-style-btn"
            onclick={() => styleFileEl?.click()}
          >
            导入造型 JSON
          </button>
        </div>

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

        <div class="bf-mf-grid">
          <label class="bf-mf-field">
            <span>分组</span>
            <select class="bf-mf-in" data-testid="bot-group-select" bind:value={groupId}>
              <option value="">默认分组</option>
              {#each projectGroups as grp (grp.id)}
                <option value={String(grp.id)}>{grp.name}</option>
              {/each}
            </select>
          </label>

          <label class="bf-mf-field">
            <span>智能体厂商</span>
            <select
              class="bf-mf-in"
              data-testid="bot-vendor-select"
              value={vendor}
              onchange={(ev) => handleVendorChange(ev.currentTarget.value as VendorId)}
            >
              {#each vendors as v (v.id)}
                <option value={v.id}>
                  {v.label}{v.exeAvailable === false ? '（未安装 CLI）' : ''}
                </option>
              {/each}
            </select>
          </label>
        </div>

        <div class="bf-mf-grid">
          <label class="bf-mf-field">
            <span>模型</span>
            <select
              class="bf-mf-in"
              data-testid="bot-model-input"
              disabled={!hasLiveModels && !model}
              value={model}
              onchange={(ev) => applyModelTier(vendor, ev.currentTarget.value, reasoningTier, 'model')}
            >
              {#if !hasLiveModels && !model}
                <option value="">未知/不可用</option>
              {:else}
                {#if model && !liveModels.includes(model)}
                  <option value={model}>{formatModelDisplayLabel(model, currentVendorMeta?.modelLabels)}</option>
                {/if}
                {#each liveModels as m (m)}
                  <option value={m}>{formatModelDisplayLabel(m, currentVendorMeta?.modelLabels)}</option>
                {/each}
              {/if}
            </select>
          </label>
          <label class="bf-mf-field">
            <span>推理强度</span>
            <select
              class="bf-mf-in"
              data-testid="bot-tier-select"
              disabled={tierLocked || (resolvedTier.tiers.length === 0 && !resolvedTier.effectiveTier)}
              title={tierLocked ? '当前模型档位由模型 ID 直接控制' : resolvedTier.effectiveTier}
              value={resolvedTier.effectiveTier}
              onchange={(ev) => applyModelTier(vendor, model, ev.currentTarget.value, 'tier')}
            >
              {#each resolvedTier.tiers.length > 0 ? resolvedTier.tiers : [resolvedTier.effectiveTier] as tier (tier)}
                <option value={tier}>{formatReasoningTierLabel(tier, t)}</option>
              {/each}
            </select>
          </label>
        </div>

        {#if vendor === 'codex'}
          <label class="bf-mf-field">
            <span>Codex 响应档位</span>
            <select class="bf-mf-in" data-testid="bot-service-tier-select" bind:value={serviceTier}>
              <option value="">标准</option>
              <option value="fast">Fast</option>
              <option value="flex">Flex</option>
            </select>
          </label>
        {/if}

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
          bind:vaultFillTerm
          bind:vaultFillBrowser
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
