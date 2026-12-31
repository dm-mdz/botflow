<script lang="ts">
  import { t } from '../../../lib/i18n/index.svelte';
  import type { EnvConflictRow } from './network_helpers';

  interface Props {
    conflicts: readonly EnvConflictRow[];
    envErr: string | null;
    loaded: boolean;
  }

  let { conflicts, envErr, loaded }: Props = $props();
</script>

<details class="bf-st-card bf-st-fold" data-testid="harness-env-section" open={conflicts.length > 0 || Boolean(envErr)}>
  <summary class="bf-st-fold-sum" data-testid="harness-env-summary">
    <span class="bf-st-card-title">{t('环境变量冲突检查')}</span>
    <span class="bf-st-fold-right">
      {#if envErr}
        <span class="bf-pp-badge is-err">{t('环境检测失败')}</span>
      {:else if conflicts.length > 0}
        <span class="bf-pp-badge is-warn">{t('环境检测发现 {count} 项变量冲突', { count: conflicts.length })}</span>
      {:else if loaded}
        <span class="bf-pp-badge is-ok">{t('正常')}</span>
      {/if}
      <span class="bf-st-fold-caret" aria-hidden="true"></span>
    </span>
  </summary>
  <div class="bf-st-fold-body">
    {#if envErr}
      <p class="bf-st-err" role="alert" data-testid="harness-env-error">{envErr}</p>
    {:else if conflicts.length > 0}
      <div class="bf-pp-list" role="alert" data-testid="harness-env-conflicts">
        {#each conflicts as c (c.name + c.source)}
          <div class="bf-pp-item">
            <span class="bf-st-card-title">{c.name}</span>
            <span class="bf-st-sub">{t('来源：{source}', { source: c.source || t('进程环境') })}</span>
            {#if c.suggestion}
              <span class="bf-st-sub">{t('建议：{suggestion}', { suggestion: c.suggestion })}</span>
            {/if}
          </div>
        {/each}
      </div>
    {:else if loaded}
      <p class="bf-st-sub" data-testid="harness-env-clean">{t('未检测到冲突环境变量。')}</p>
    {/if}
  </div>
</details>
