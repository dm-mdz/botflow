<script lang="ts">
  import { untrack } from 'svelte';
  import { t } from '../../../lib/i18n/index.svelte';
  import { callWorkspaceRpc } from '../../../bindings/actions/workspace_rpc_actions';
  import type { BotItem } from '../../../bindings/workspace.svelte';

  const BOT_MEM_MAX_CHARS = 4000;

  interface Props {
    resolvedBot: BotItem | null;
  }

  let { resolvedBot }: Props = $props();

  let memoryDraft = $state('');
  let memorySaved = $state<string | null>(null);
  let memoryError = $state<string | null>(null);
  let lastBotKey = '';

  const memCodePoints = $derived(Array.from(memoryDraft).length);
  const memOverLimit = $derived(memCodePoints > BOT_MEM_MAX_CHARS);

  $effect(() => {
    const curBot = resolvedBot;
    const key = curBot ? String(curBot.id) : 'none';
    if (key === lastBotKey) return;
    lastBotKey = key;
    untrack(() => { memorySaved = null; });
    untrack(() => { memoryError = null; });
    untrack(() => { memoryDraft = ''; });
    if (!curBot) return;
    void callWorkspaceRpc<{ content?: string }>('chat.mem.get', {
      scope: 'bot',
      bot_id: curBot.id,
    })
      .then((res) => {
        if (lastBotKey === key && typeof res?.content === 'string') {
          memoryDraft = res.content;
        }
      })
      .catch(() => undefined);
  });

  async function saveBotMemory(): Promise<void> {
    memorySaved = null;
    memoryError = null;
    if (!resolvedBot) {
      memoryError = '当前未选中 Bot';
      return;
    }
    if (memOverLimit) {
      memoryError = `私有记忆超出 ${BOT_MEM_MAX_CHARS} 字上限`;
      return;
    }
    try {
      await callWorkspaceRpc('chat.mem.set', {
        scope: 'bot',
        bot_id: resolvedBot.id,
        content: memoryDraft,
      });
      memorySaved = '已保存该 Bot 私有记忆';
    } catch (err) {
      memoryError = err instanceof Error ? err.message : '保存 Bot 私有记忆失败';
    }
  }
</script>

<section class="bf-dyn-sec" data-testid="memory-tab">
  <div class="bf-dyn-row-h">
    <h4 class="bf-dyn-h">{t('私有记忆')}</h4>
    <button
      type="button"
      class="bf-dyn-save"
      disabled={memOverLimit}
      data-testid="bot-memory-save-btn"
      onclick={() => void saveBotMemory()}>{t('保存')}</button
    >
  </div>
  <div class="bf-dyn-card">
    <textarea
      class="bf-dyn-mem-in"
      rows="3"
      placeholder={t('记录仅属于该 Bot 的专属习惯、口径或上下文记忆…')}
      data-testid="bot-memory-textarea"
      bind:value={memoryDraft}
    ></textarea>
    {#if memOverLimit}
      <div class="bf-dyn-fb is-err" role="alert">
        已超出 {BOT_MEM_MAX_CHARS} 字上限（当前 {memCodePoints} 字）
      </div>
    {:else if memoryError}
      <div class="bf-dyn-fb is-err" role="alert">{memoryError}</div>
    {:else if memorySaved}
      <div class="bf-dyn-fb" role="status">{t(memorySaved)}</div>
    {/if}
  </div>
</section>
