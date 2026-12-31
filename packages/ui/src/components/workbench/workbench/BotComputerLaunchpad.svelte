<script lang="ts">
  import './bot_computer_launchpad.css';
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { isControlOnlyHost } from '../../../app/host_platform_adapter';
  import { clusterStore } from '../../../bindings/cluster.svelte';
  import type { BotItem } from '../../../bindings/workspace.svelte';
  import type { IconName } from '../../common';
  import { UiIcon } from '../../common';

  export type ComputerTool = 'terminal' | 'browser' | 'diff' | 'devices';

  interface Props {
    bot: BotItem | null;
    onOpenTool: (tool: ComputerTool, opts?: { initialUrl?: string }) => void;
  }

  let { bot, onOpenTool }: Props = $props();
  let query = $state('');

  const assignedCount = $derived.by(() => {
    if (!bot) return Math.max(1, clusterStore.getDesktopComputeNodes().length);
    const set = new Set<string>();
    if (bot.execDeviceId) set.add(bot.execDeviceId);
    for (const item of clusterStore.getManagedItems(bot.id)) {
      if (item.enabled) set.add(item.targetDeviceId);
    }
    return Math.max(1, set.size);
  });

  const controlOnly = $derived(isControlOnlyHost());

  const cards = $derived.by<
    ReadonlyArray<{ id: ComputerTool; title: string; sub: string; icon: IconName }>
  >(() => [
    {
      id: 'terminal',
      title: controlOnly ? (isEn() ? 'Remote Terminal' : '远端终端') : t('终端'),
      sub: controlOnly
        ? isEn()
          ? 'Remote compute node shell'
          : '远端执行电脑命令终端'
        : t('工作区命令终端'),
      icon: 'terminal',
    },
    {
      id: 'browser',
      title: controlOnly ? (isEn() ? 'Remote Browser' : '远端浏览器') : t('浏览器'),
      sub: controlOnly
        ? isEn()
          ? 'Remote computer web & takeover view'
          : '远端执行电脑网页与接管视图'
        : t('网页预览与交互'),
      icon: 'globe',
    },
    { id: 'diff', title: t('改动审查'), sub: t('代码变更与差异'), icon: 'git-diff' },
    {
      id: 'devices',
      title: t('设备'),
      sub: isEn() ? `${assignedCount} assigned` : `已分配 ${assignedCount} 台设备`,
      icon: 'server',
    },
  ]);

  const filteredCards = $derived.by(() => {
    const q = query.trim().toLowerCase();
    if (!q) return cards;
    return cards.filter(
      (c) => c.title.toLowerCase().includes(q) || c.sub.toLowerCase().includes(q),
    );
  });

  function normalizeLaunchpadUrl(raw: string): string | null {
    const trimmed = raw.trim();
    if (!trimmed || /\s/.test(trimmed)) return null;
    if (/^https?:\/\//i.test(trimmed)) return trimmed;
    if (/^(localhost|127\.0\.0\.1)(:\d+)?(\/.*)?$/i.test(trimmed)) {
      return `http://${trimmed}`;
    }
    if (/^[a-z0-9-]+(\.[a-z0-9-]+)+(:\d+)?(\/.*)?$/i.test(trimmed)) {
      return `https://${trimmed}`;
    }
    return null;
  }

  function handleKeydown(ev: KeyboardEvent): void {
    if (ev.key !== 'Enter') return;
    const raw = query.trim();
    if (!raw) return;
    const initialUrl = normalizeLaunchpadUrl(raw);
    if (initialUrl) {
      query = '';
      onOpenTool('browser', { initialUrl });
      return;
    }
    const first = filteredCards[0];
    onOpenTool(first ? first.id : 'terminal');
  }
</script>

<div class="bf-cl" data-testid="computer-launchpad">
  <div class="bf-cl-search">
    <UiIcon name="search" size={15} />
    <input
      type="search"
      class="bf-cl-input"
      placeholder={t('搜索工具、文件或输入网址…')}
      aria-label={t('搜索工具、文件或输入网址…')}
      bind:value={query}
      onkeydown={handleKeydown}
    />
  </div>

  <section class="bf-cl-sec">
    <div class="bf-cl-head">
      <h4 class="bf-cl-h">{t('工具与环境')}</h4>
    </div>
    <div class="bf-cl-grid">
      {#each filteredCards as card (card.id)}
        <button
          type="button"
          class="bf-cl-card"
          data-testid="workbench-tab-{card.id}"
          onclick={() => onOpenTool(card.id)}
        >
          <span class="bf-cl-icon"><UiIcon name={card.icon} size={18} /></span>
          <span class="bf-cl-title">{card.title}</span>
          <span class="bf-cl-sub">{card.sub}</span>
        </button>
      {/each}
    </div>
  </section>
</div>
