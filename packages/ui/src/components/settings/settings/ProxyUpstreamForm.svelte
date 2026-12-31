<script lang="ts">
  import { untrack } from 'svelte';
  import '../../../styles/modal_form.css';
  import './proxy_pool.css';
  import type { VendorId } from '@botflow/core/protocol';
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { resolveModelFamilyBrand } from '../../../lib/model_brand';
  import {
    acctUsageStore,
    type ProxyAuthMode,
    type ProxyProtocol,
    type ProxyUpstreamItem,
  } from '../../../bindings/acct_usage.svelte';
  import { isLanOrLocalUrl } from '../../../bindings/acct_usage_helpers';
  import { BrandLogo, ModalShell, clearOnDestroy } from '../../common';
  import {
    PROXY_PROTOCOL_OPTIONS,
    PROXY_VENDOR_OPTIONS,
    applySuggestedModelToMapJson,
    buildFormPatchFromTemplate,
    buildInitialProxyFormValues,
    buildProxyTemplateGroups,
    formatProxyTestSummary,
    getProxyTemplateById,
    validateProxyUpstreamFields,
  } from './proxy_template_helpers';

  interface Props {
    open: boolean;
    editing: ProxyUpstreamItem | null;
    defaultVendor: VendorId;
    onClose: () => void;
    onSaved?: () => void;
  }

  let { open, editing, defaultVendor, onClose, onSaved }: Props = $props();

  const templateGroups = buildProxyTemplateGroups();

  let templateId = $state('');
  let vendor = $state<VendorId>('claude');
  let protocol = $state<'anthropic_compat' | 'openai_compat' | 'gemini_compat'>('openai_compat');
  let name = $state('');
  let baseUrl = $state('');
  let authMode = $state<ProxyAuthMode>('bearer');
  let priority = $state(100);
  let weight = $state(100);
  let enabled = $state(true);
  let allowSelfSigned = $state(false);
  let cbFailThreshold = $state(3);
  let cbCooldownMs = $state(30000);
  let modelMapText = $state('{}');
  let lastAutoName = '';
  let apiKeyEl: HTMLInputElement | undefined = $state();
  let busy = $state(false);
  let testing = $state(false);
  let testStatus = $state<{ ok: boolean; text: string } | null>(null);
  let errorMsg = $state<string | null>(null);

  const isLanUrl = $derived(isLanOrLocalUrl(baseUrl));
  const activeTemplate = $derived(getProxyTemplateById(templateId));

  function wipeKeyEl(): void {
    if (apiKeyEl) apiKeyEl.value = '';
  }

  $effect(() => {
    if (!open) return;
    untrack(() => {
      const init = buildInitialProxyFormValues(editing, defaultVendor);
      templateId = init.templateId;
      vendor = init.vendor;
      protocol = init.protocol;
      name = init.name;
      lastAutoName = '';
      baseUrl = init.baseUrl;
      authMode = init.authMode;
      priority = init.priority;
      weight = init.weight;
      enabled = init.enabled;
      allowSelfSigned = init.allowSelfSigned;
      cbFailThreshold = init.cbFailThreshold;
      cbCooldownMs = init.cbCooldownMs;
      modelMapText = init.modelMapText;
      busy = false;
      testing = false;
      testStatus = null;
      errorMsg = null;
    });
    wipeKeyEl();
  });

  function handleTemplateChange(ev: Event): void {
    const nextId = (ev.currentTarget as HTMLSelectElement).value;
    templateId = nextId;
    const tpl = getProxyTemplateById(nextId);
    if (!tpl) return;
    const keepName = name.trim() && name !== lastAutoName ? name : '';
    const patch = buildFormPatchFromTemplate(tpl, keepName, defaultVendor);
    protocol = patch.protocol;
    vendor = patch.vendor;
    name = patch.name;
    lastAutoName = keepName ? '' : patch.name;
    baseUrl = patch.baseUrl;
    authMode = patch.authMode;
    modelMapText = patch.modelMapText;
    allowSelfSigned = patch.allowSelfSigned;
    testStatus = null;
    errorMsg = null;
  }

  function handleApplySuggestedModel(modelId: string): void {
    modelMapText = applySuggestedModelToMapJson(modelMapText, modelId);
  }

  async function handleTestConnection(): Promise<void> {
    if (testing) return;
    // Mandatory FE-AUD-14 / EL-29: read & immediately wipe DOM credential BEFORE validation or RPC.
    const rawKey = apiKeyEl?.value ?? '';
    wipeKeyEl();
    if (!/^https?:\/\/\S+$/i.test(baseUrl.trim())) {
      testStatus = { ok: false, text: t('Base URL 必须以 http:// 或 https:// 开头') };
      return;
    }
    testing = true;
    testStatus = null;
    try {
      const res = await acctUsageStore.testProxyUpstream({
        ...(editing ? { id: editing.id } : {}),
        baseUrl: baseUrl.trim(),
        vendor,
        protocol: protocol as ProxyProtocol,
        ...(templateId ? { templateId } : {}),
        authMode,
        allowSelfSigned: isLanUrl && allowSelfSigned,
        ...(rawKey.trim() ? { apiKey: rawKey.trim() } : {}),
      });
      testStatus = formatProxyTestSummary(res, t);
    } catch (err) {
      testStatus = {
        ok: false,
        text: `${t('连通性失败')} · ${err instanceof Error ? err.message : ''}`.trim(),
      };
    } finally {
      testing = false;
    }
  }

  function handleClose(): void {
    wipeKeyEl();
    onClose();
  }

  async function handleSubmit(ev: SubmitEvent): Promise<void> {
    ev.preventDefault();
    if (busy) return;
    // Mandatory FE-AUD-14 / EL-29: read & immediately wipe DOM credential BEFORE validation or RPC.
    const rawKey = apiKeyEl?.value ?? '';
    wipeKeyEl();
    errorMsg = null;
    const { map, error } = validateProxyUpstreamFields(
      { name, baseUrl, priority, weight, cbFailThreshold, cbCooldownMs, modelMapText },
      t,
    );
    if (!map) {
      errorMsg = error;
      return;
    }

    busy = true;
    try {
      await acctUsageStore.upsertProxyUpstream({
        ...(editing ? { id: editing.id } : {}),
        vendor,
        protocol: protocol as ProxyProtocol,
        ...(templateId ? { templateId } : {}),
        name,
        baseUrl,
        authMode,
        priority,
        weight,
        enabled,
        allowSelfSigned: isLanUrl && allowSelfSigned,
        modelMap: map,
        cbFailThreshold,
        cbCooldownMs,
        ...(rawKey.trim() ? { apiKey: rawKey.trim() } : {}),
      });
      onSaved?.();
      handleClose();
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : t('保存代理上游失败');
    } finally {
      busy = false;
    }
  }
</script>

<ModalShell
  {open}
  title={editing ? t('编辑聚合代理上游') : t('新增聚合代理上游')}
  overlayId="proxy-upstream-form"
  onClose={handleClose}
>
  <form class="bf-mf-form" data-testid="proxy-upstream-form" onsubmit={handleSubmit}>
    <header class="bf-mf-head">
      <h3>{editing ? t('编辑聚合代理上游') : t('新增聚合代理上游')}</h3>
      <button type="button" class="bf-mf-x" aria-label={t('关闭')} onclick={handleClose}>×</button>
    </header>

    <div class="bf-mf-body">
      <label class="bf-mf-field">
        <span>{t('服务商预设模板')}</span>
        <select class="bf-mf-in" data-testid="proxy-up-template-select" value={templateId} onchange={handleTemplateChange}>
          <option value="">{t('自定义 / 不使用预设')}</option>
          {#each templateGroups as grp (grp.group)}
            <optgroup label={isEn() ? grp.labelEn : grp.labelZh}>
              {#each grp.items as tpl (tpl.id)}
                <option value={tpl.id}>{tpl.label}</option>
              {/each}
            </optgroup>
          {/each}
        </select>
      </label>

      {#if activeTemplate}
        <div class="bf-pp-tpl-card" data-testid="proxy-up-template-info">
          {#if activeTemplate.key_hint}
            <div class="bf-pp-tpl-hint" data-testid="proxy-up-template-keyhint">
              <span class="bf-pp-tpl-lbl">{t('密钥提示')}:</span> {activeTemplate.key_hint}
            </div>
          {/if}
          {#if activeTemplate.alt_base_urls.length > 0}
            <div class="bf-pp-tpl-row" data-testid="proxy-up-alt-urls">
              <span class="bf-pp-tpl-lbl">{t('备用地址')}:</span>
              {#if activeTemplate.base_url}
                <button type="button" class="bf-pp-tpl-chip" class:is-active={baseUrl.trim() === activeTemplate.base_url} data-testid="proxy-up-default-url-btn" onclick={() => (baseUrl = activeTemplate.base_url)}>
                  {activeTemplate.base_url}
                </button>
              {/if}
              {#each activeTemplate.alt_base_urls as altUrl, idx (altUrl)}
                <button type="button" class="bf-pp-tpl-chip" class:is-active={baseUrl.trim() === altUrl} data-testid="proxy-up-alt-url-{idx}" onclick={() => (baseUrl = altUrl)}>
                  {altUrl}
                </button>
              {/each}
            </div>
          {/if}
          {#if activeTemplate.suggested_models.length > 0}
            <div class="bf-pp-tpl-row" data-testid="proxy-up-suggested-models">
              <span class="bf-pp-tpl-lbl">{t('推荐模型')}:</span>
              {#each activeTemplate.suggested_models as m (m.id)}
                <button type="button" class="bf-pp-tpl-chip" data-testid="proxy-up-suggested-model-{m.id}" onclick={() => handleApplySuggestedModel(m.id)}>
                  <BrandLogo brand={resolveModelFamilyBrand(m.id, m.name, vendor)} size={12} />
                  <span>{m.name} ({m.id})</span>
                </button>
              {/each}
            </div>
          {/if}
        </div>
      {/if}

      <div class="bf-mf-grid">
        <label class="bf-mf-field">
          <span class="bf-pp-lbl-brand"><BrandLogo brand={vendor} size={13} /><span>{t('目标厂商')}</span></span>
          <select class="bf-mf-in" data-testid="proxy-up-vendor-select" bind:value={vendor}>
            {#each PROXY_VENDOR_OPTIONS as opt (opt.id)}
              <option value={opt.id}>{opt.label}</option>
            {/each}
          </select>
        </label>
        <label class="bf-mf-field">
          <span>{t('兼容协议')}</span>
          <select class="bf-mf-in" data-testid="proxy-up-protocol-select" bind:value={protocol}>
            {#each PROXY_PROTOCOL_OPTIONS as p (p.id)}
              <option value={p.id}>{isEn() ? p.labelEn : p.labelZh}</option>
            {/each}
          </select>
        </label>
      </div>

      <div class="bf-mf-grid">
        <label class="bf-mf-field">
          <span>{t('上游名称')}</span>
          <input
            type="text"
            class="bf-mf-in"
            data-testid="proxy-up-name-input"
            placeholder={t('例如：主力中转 A')}
            bind:value={name}
          />
        </label>
        <label class="bf-mf-field">
          <span>{t('认证方式')}</span>
          <select class="bf-mf-in" data-testid="proxy-up-auth-select" bind:value={authMode}>
            <option value="bearer">Bearer Token</option>
            <option value="x-api-key">x-api-key</option>
            <option value="query">{t('Query 参数')}</option>
          </select>
        </label>
      </div>

      <label class="bf-mf-field">
        <span>Base URL</span>
        <input
          type="url"
          class="bf-mf-in"
          data-testid="proxy-up-url-input"
          placeholder={activeTemplate?.base_url_placeholder || 'https://api.example.com'}
          bind:value={baseUrl}
        />
      </label>

      <label class="bf-mf-field">
        <span>{t('API Key（可选，留空保留现有密钥，加密保存）')}</span>
        <input
          bind:this={apiKeyEl}
          use:clearOnDestroy
          type="password"
          class="bf-mf-in"
          data-testid="proxy-up-apikey-input"
          placeholder={editing?.hasSecret ? t('已配置密钥（留空保持不变）') : t('输入 API Key')}
          autocomplete="new-password"
          spellcheck={false}
          autocapitalize="off"
          autocorrect="off"
        />
      </label>

      <div class="bf-mf-grid">
        <label class="bf-mf-field">
          <span>{t('优先级 (1–1000，越小越优先)')}</span>
          <input type="number" min="1" max="1000" class="bf-mf-in" data-testid="proxy-up-priority-input" bind:value={priority} />
        </label>
        <label class="bf-mf-field">
          <span>{t('权重 (1–1000)')}</span>
          <input type="number" min="1" max="1000" class="bf-mf-in" data-testid="proxy-up-weight-input" bind:value={weight} />
        </label>
        <label class="bf-mf-field">
          <span>{t('熔断失败次数 (1–20)')}</span>
          <input type="number" min="1" max="20" class="bf-mf-in" data-testid="proxy-up-cbfails-input" bind:value={cbFailThreshold} />
        </label>
        <label class="bf-mf-field">
          <span>{t('熔断冷却 (ms)')}</span>
          <input type="number" min="1000" max="600000" class="bf-mf-in" data-testid="proxy-up-cbcool-input" bind:value={cbCooldownMs} />
        </label>
      </div>

      <label class="bf-mf-field">
        <span>{t('模型别名映射（JSON 对象，例如 {example}）', { example: '{"claude-sonnet":"sonnet-4"}' })}</span>
        <textarea rows="3" class="bf-mf-in bf-pp-mono" data-testid="proxy-up-modelmap-input" bind:value={modelMapText}></textarea>
      </label>

      <label class="bf-mf-chk">
        <input type="checkbox" data-testid="proxy-up-enabled-checkbox" bind:checked={enabled} />
        <span>{t('启用此上游参与调度')}</span>
      </label>

      {#if isLanUrl}
        <label class="bf-mf-chk bf-pp-lan-warn" data-testid="proxy-up-self-signed-row">
          <input type="checkbox" data-testid="proxy-up-self-signed-checkbox" bind:checked={allowSelfSigned} />
          <span>{t('允许自签证书（仅局域网）')}</span>
        </label>
      {/if}

      {#if testStatus}
        <p class={testStatus.ok ? 'bf-st-fb' : 'bf-mf-err'} role="status" data-testid="proxy-up-test-result">
          {testStatus.text}
        </p>
      {/if}
      {#if errorMsg}
        <p class="bf-mf-err" role="alert" data-testid="proxy-up-form-error">{errorMsg}</p>
      {/if}
    </div>

    <footer class="bf-mf-foot">
      <button type="button" class="bf-mf-sec" data-testid="proxy-up-form-test-btn" disabled={testing || busy} onclick={() => void handleTestConnection()}>
        {testing ? t('连通性测试中…') : t('测试连通性')}
      </button>
      <div class="bf-mf-right">
        <button type="button" class="bf-mf-sec" disabled={busy} onclick={handleClose}>{t('取消')}</button>
        <button type="submit" class="bf-mf-pri" data-testid="proxy-up-submit-btn" disabled={busy}>
          {busy ? t('提交中…') : t('保存上游')}
        </button>
      </div>
    </footer>
  </form>
</ModalShell>

<style>
  .bf-pp-lbl-brand, .bf-pp-tpl-chip { display: inline-flex; align-items: center; gap: 5px; }
</style>
