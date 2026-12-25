<script lang="ts">
  import '../modals/modal-form.css';
  import type { VendorId } from '../../gen/vendors.gen';
  import { t } from '../../lib/i18n/index.svelte';
  import {
    acctUsageStore,
    type ProxyAuthMode,
    type ProxyUpstreamItem,
  } from '../../stores/acct_usage.svelte';
  import { isLanOrLocalUrl } from '../../stores/acct_usage_helpers';
  import ModalShell from '../common/ModalShell.svelte';
  import { clearOnDestroy } from '../common/dom-actions';
  import { parseModelMapJson } from './provider-helpers';

  interface Props {
    open: boolean;
    editing: ProxyUpstreamItem | null;
    defaultVendor: VendorId;
    onClose: () => void;
    onSaved?: () => void;
  }

  let { open, editing, defaultVendor, onClose, onSaved }: Props = $props();

  let vendor = $state<VendorId>('claude');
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
  let apiKeyEl: HTMLInputElement | undefined = $state();
  let busy = $state(false);
  let testing = $state(false);
  let testStatus = $state<{ ok: boolean; text: string } | null>(null);
  let errorMsg = $state<string | null>(null);

  const isLanUrl = $derived(isLanOrLocalUrl(baseUrl));

  function wipeKeyEl(): void {
    if (apiKeyEl) apiKeyEl.value = '';
  }

  $effect(() => {
    if (!open) return;
    vendor = editing?.vendor ?? defaultVendor;
    name = editing?.name ?? '';
    baseUrl = editing?.baseUrl ?? '';
    authMode = editing?.authMode ?? 'bearer';
    priority = editing?.priority ?? 100;
    weight = editing?.weight ?? 100;
    enabled = editing?.enabled ?? true;
    allowSelfSigned = Boolean(editing?.allowSelfSigned && isLanOrLocalUrl(editing?.baseUrl ?? ''));
    cbFailThreshold = editing?.cbFailThreshold ?? 3;
    cbCooldownMs = editing?.cbCooldownMs ?? 30000;
    modelMapText = editing ? editing.modelMapRaw || '{}' : '{}';
    busy = false;
    testing = false;
    testStatus = null;
    errorMsg = null;
    wipeKeyEl();
  });

  async function handleTestConnection(): Promise<void> {
    if (testing) return;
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
        allowSelfSigned: isLanUrl && allowSelfSigned,
      });
      const parts = [
        res.reachable ? t('连通性正常') : t('连通性失败'),
        res.httpStatus ? `HTTP ${res.httpStatus}` : '',
        res.latencyMs !== undefined ? `${res.latencyMs}ms` : '',
        res.tlsVersion ?? '',
        !res.reachable && res.error ? res.error : '',
      ].filter(Boolean);
      testStatus = { ok: res.reachable, text: parts.join(' · ') };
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

  function validateForm(): Record<string, string> | null {
    const fail = (msg: string): null => {
      errorMsg = msg;
      return null;
    };
    if (!name.trim()) return fail(t('请输入上游名称'));
    if (!/^https?:\/\/\S+$/i.test(baseUrl.trim()))
      return fail(t('Base URL 必须以 http:// 或 https:// 开头'));
    if (!Number.isInteger(priority) || priority < 1 || priority > 1000)
      return fail(t('优先级必须在 1 到 1000 之间'));
    if (!Number.isInteger(weight) || weight < 1 || weight > 1000)
      return fail(t('权重必须在 1 到 1000 之间'));
    if (!Number.isInteger(cbFailThreshold) || cbFailThreshold < 1 || cbFailThreshold > 20)
      return fail(t('熔断失败阈值必须在 1 到 20 之间'));
    if (!Number.isInteger(cbCooldownMs) || cbCooldownMs < 1000 || cbCooldownMs > 600000)
      return fail(t('熔断冷却时间必须在 1000 到 600000 毫秒之间'));
    const parsed = parseModelMapJson(modelMapText);
    if (parsed.error) return fail(t(parsed.error));
    return parsed.map;
  }

  async function handleSubmit(ev: SubmitEvent): Promise<void> {
    ev.preventDefault();
    if (busy) return;
    // Mandatory FE-AUD-14 / EL-29: read & immediately wipe DOM credential BEFORE validation or RPC.
    const rawKey = apiKeyEl?.value ?? '';
    wipeKeyEl();
    errorMsg = null;
    const modelMap = validateForm();
    if (!modelMap) return;

    busy = true;
    try {
      await acctUsageStore.upsertProxyUpstream({
        ...(editing ? { id: editing.id } : {}),
        vendor,
        name,
        baseUrl,
        authMode,
        priority,
        weight,
        enabled,
        allowSelfSigned: isLanUrl && allowSelfSigned,
        modelMap,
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
      <div class="bf-mf-grid">
        <label class="bf-mf-field">
          <span>{t('目标厂商')}</span>
          <select class="bf-mf-in" data-testid="proxy-up-vendor-select" bind:value={vendor}>
            <option value="claude">Claude</option>
            <option value="codex">Codex</option>
            <option value="deepseek">DeepSeek</option>
            <option value="gemini">Gemini</option>
            <option value="agy">AGY</option>
            <option value="opencode">OpenCode</option>
          </select>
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
        <span>Base URL</span>
        <input
          type="url"
          class="bf-mf-in"
          data-testid="proxy-up-url-input"
          placeholder="https://api.example.com"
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
          <input
            type="number"
            min="1"
            max="1000"
            class="bf-mf-in"
            data-testid="proxy-up-priority-input"
            bind:value={priority}
          />
        </label>
        <label class="bf-mf-field">
          <span>{t('权重 (1–1000)')}</span>
          <input
            type="number"
            min="1"
            max="1000"
            class="bf-mf-in"
            data-testid="proxy-up-weight-input"
            bind:value={weight}
          />
        </label>
        <label class="bf-mf-field">
          <span>{t('熔断失败次数 (1–20)')}</span>
          <input
            type="number"
            min="1"
            max="20"
            class="bf-mf-in"
            data-testid="proxy-up-cbfails-input"
            bind:value={cbFailThreshold}
          />
        </label>
        <label class="bf-mf-field">
          <span>{t('熔断冷却 (ms)')}</span>
          <input
            type="number"
            min="1000"
            max="600000"
            class="bf-mf-in"
            data-testid="proxy-up-cbcool-input"
            bind:value={cbCooldownMs}
          />
        </label>
      </div>

      <label class="bf-mf-field">
        <span>
          {t('模型别名映射（JSON 对象，例如 {example}）', {
            example: '{"claude-sonnet":"sonnet-4"}',
          })}
        </span>
        <textarea
          rows="3"
          class="bf-mf-in bf-mf-mono"
          data-testid="proxy-up-modelmap-input"
          bind:value={modelMapText}
        ></textarea>
      </label>

      <label class="bf-mf-chk">
        <input type="checkbox" data-testid="proxy-up-enabled-checkbox" bind:checked={enabled} />
        <span>{t('启用此上游参与调度')}</span>
      </label>

      {#if isLanUrl}
        <label class="bf-mf-chk bf-lan-warn" data-testid="proxy-up-self-signed-row">
          <input
            type="checkbox"
            data-testid="proxy-up-self-signed-checkbox"
            bind:checked={allowSelfSigned}
          />
          <span>{t('允许自签证书（仅局域网）')}</span>
        </label>
      {/if}

      {#if testStatus}
        <p
          class={testStatus.ok ? 'bf-st-fb' : 'bf-mf-err'}
          role="status"
          data-testid="proxy-up-test-result"
        >
          {testStatus.text}
        </p>
      {/if}

      {#if errorMsg}
        <p class="bf-mf-err" role="alert" data-testid="proxy-up-form-error">{errorMsg}</p>
      {/if}
    </div>

    <footer class="bf-mf-foot">
      <button
        type="button"
        class="bf-mf-sec"
        data-testid="proxy-up-form-test-btn"
        disabled={testing || busy}
        onclick={() => void handleTestConnection()}
      >
        {testing ? t('连通性测试中…') : t('测试连通性')}
      </button>
      <div class="bf-mf-right">
        <button type="button" class="bf-mf-sec" disabled={busy} onclick={handleClose}>
          {t('取消')}
        </button>
        <button type="submit" class="bf-mf-pri" data-testid="proxy-up-submit-btn" disabled={busy}>
          {busy ? t('提交中…') : t('保存上游')}
        </button>
      </div>
    </footer>
  </form>
</ModalShell>

<style>
  .bf-mf-mono {
    font-family: var(--font-mono);
    font-size: 0.75rem;
  }
  .bf-lan-warn {
    padding: 6px 8px;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-warning);
    background: var(--color-warning-subtle);
    color: var(--color-warning);
  }
</style>
