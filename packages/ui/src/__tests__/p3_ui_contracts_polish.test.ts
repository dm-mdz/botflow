import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import {
  Brain, Cpu, Eye, FileArchive, FileCode, FileSpreadsheet, Film, Flame, HardDrive,
  Laptop, Layers, Monitor, Music, Pencil, Presentation, Server, ShieldAlert,
  ShieldCheck, Smartphone, Sparkles, Tablet, Zap,
} from 'lucide';
import { afterEach, describe, expect, it, vi } from 'vitest';
import type { VendorId } from '@botflow/core/protocol';
import { ROLE_TIER } from '@botflow/core/protocol';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { formatCronSummary } from '../lib/cron_format';
import { resolveDeviceIcon } from '../lib/device_icon';
import { formatPermModeDescription, formatPermModeLabel } from '../lib/model_display';
import { aggregateBaseModels, findBaseModelForId, resolveModelIdForTier, stripModelTierSuffix } from '../lib/model_tiers';
import { isVendorActiveForSelection, resolveVendorConnectionState } from '../lib/vendor_connection';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { catalogStore, normalizeHarnessDiagItem, type HarnessDiagItem } from '../bindings/catalog.svelte';
import { clusterStore, normalizeClusterNode } from '../bindings/cluster.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { workspaceStore, type BotItem, type ProjectItem } from '../bindings/workspace.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import ComposerModelPopover from '../components/chat/ComposerModelPopover.svelte';
import ComposerPermPopover from '../components/chat/ComposerPermPopover.svelte';
import ComposerTelemetryPill from '../components/chat/ComposerTelemetryPill.svelte';
import MessageBubble from '../components/chat/MessageBubble.svelte';
import { attachmentKindIcon } from '../components/chat/composer_attachments';
import { buildLiveVendorCatalog, normalizeModelTierSelection, resolveModelTierOptions } from '../components/chat/composer_selection';
import { formatProcessHeaderLabel } from '../components/chat/turn_process_model';
import BotAvatar from '../components/common/BotAvatar.svelte';
import SegmentedBar from '../components/common/SegmentedBar.svelte';
import TitleBar from '../components/common/TitleBar.svelte';
import UiIcon from '../components/common/UiIcon.svelte';
import { ICON_NODES, type IconName } from '../components/common/icon_paths';
import { PLUSH_EYES } from '../components/common/plush_catalog';
import { resolveEyeExpression } from '../components/common/plush_motion';
import { ROLE_PLUSH_PRESETS, parsePlushLookJson } from '../components/common/plush_presets';
import { fileIconForItem } from '../components/workbench/files/file_explorer_model';
import HomeProjectCard from '../shells/wide/home/HomeProjectCard.svelte';
import BotModal from '../components/modals/BotModal.svelte';
import GroupModal from '../components/modals/GroupModal.svelte';
import BotExecPermsPane from '../components/settings/settings/BotExecPermsPane.svelte';
import BotModelSubTab from '../components/settings/settings/BotModelSubTab.svelte';
import SettingsModal from '../components/settings/settings/SettingsModal.svelte';
import QuotaPopover from '../shells/wide/sidebar/QuotaPopover.svelte';
import SidebarHiddenDrawer from '../shells/wide/sidebar/SidebarHiddenDrawer.svelte';
import { QUOTA_REFRESH_MIN_SPIN_MS, clearQuotaSwrCache, groupQuotaBuckets, resolvePrimaryQuotaBadge } from '../lib/quota_fetch_helper';
import { formatResetTime, normalizeQuotaWindowLabel, parseQuotaResponse } from '../lib/quota_pool_mapper';
import BotDynamicTab from '../components/workbench/workbench/BotDynamicTab.svelte';
import WorkbenchPane from '../components/workbench/workbench/WorkbenchPane.svelte';
import { mockHostBridge, mockRpcTransport } from './test_harness';

function makeDiag(vendor: VendorId, status: 'ok' | 'unauthenticated' | 'missing', version = ''): HarnessDiagItem {
  return normalizeHarnessDiagItem({
    vendor, cli: vendor, path: status === 'missing' ? '' : `/usr/local/bin/${vendor}`,
    status, logged_in: status === 'ok', installed: status !== 'missing', version,
  });
}

function makeBot(overrides: Partial<BotItem> & { id: number }): BotItem {
  return {
    projId: 1, groupId: null, name: `Bot-${overrides.id}`, role: '开发', vendor: 'agy',
    model: 'gemini-4-neon-high', reasoningTier: 'high', permMode: 'default',
    isManager: false, sortOrder: 0, hidden: false, pinned: false, handoffSummary: '',
    execDeviceId: 'dev-local', bindEpoch: 1, extraDirs: [], ...overrides,
  };
}

function makeProject(overrides: Partial<ProjectItem> & { id: number }): ProjectItem {
  return {
    projUid: `proj-${overrides.id}`, name: `Project ${overrides.id}`, description: '',
    workspacePath: `/tmp/proj-${overrides.id}`, archived: false, managerBotId: null,
    stages: [
      { id: 's1', title: '设计', status: 'done' },
      { id: 's2', title: '研发', status: 'doing' },
      { id: 's3', title: '测试', status: 'todo' },
    ],
    homeModulesOrder: [], ...overrides,
  };
}

describe('P3 UI Polish: Lucide Icons, Avatar Status, TitleBar, Quota, Model/Perm & Telemetry Contracts', () => {
  afterEach(() => {
    vi.useRealTimers();
    clearQuotaSwrCache();
    mockHostBridge(null);
    mockRpcTransport(null);
  });

  it('maps core Lucide icons, attachment/file/device form factors accurately & removes ACP copy', () => {
    expect(ICON_NODES.brain).toBe(Brain);
    expect(ICON_NODES.cpu).toBe(Cpu);
    expect(ICON_NODES.server).toBe(Server);
    expect(ICON_NODES.layers).toBe(Layers);
    expect(ICON_NODES.flame).toBe(Flame);
    expect(ICON_NODES.shield).toBe(ShieldCheck);
    expect(ICON_NODES['shield-alert']).toBe(ShieldAlert);
    expect(ICON_NODES.sparkles).toBe(Sparkles);
    expect(ICON_NODES.eye).toBe(Eye);
    expect(ICON_NODES.pencil).toBe(Pencil);
    expect(ICON_NODES.zap).toBe(Zap);
    expect([ICON_NODES.film, ICON_NODES.music, ICON_NODES['file-spreadsheet'], ICON_NODES['file-archive'], ICON_NODES['file-code'], ICON_NODES.presentation, ICON_NODES['hard-drive'], ICON_NODES.laptop, ICON_NODES.monitor, ICON_NODES.smartphone, ICON_NODES.tablet]).toEqual([
      Film, Music, FileSpreadsheet, FileArchive, FileCode, Presentation, HardDrive, Laptop, Monitor, Smartphone, Tablet,
    ]);

    const names: IconName[] = ['brain', 'cpu', 'server', 'layers', 'flame', 'shield', 'shield-alert', 'sparkles', 'eye', 'pencil', 'zap'];
    for (const name of names) {
      const view = render(UiIcon, { name, size: 18 });
      const svg = view.container.querySelector('svg');
      expect(svg?.getAttribute('data-icon')).toBe(name);
      expect(svg?.querySelectorAll('text')).toHaveLength(0);
      expect(svg?.querySelectorAll('path, circle, rect, line, polyline, polygon').length).toBeGreaterThan(0);
      view.unmount();
    }

    expect(attachmentKindIcon('video', 'video/mp4', 'demo.mp4')).toBe('film');
    expect(attachmentKindIcon('audio', 'audio/mpeg', 'voice.mp3')).toBe('music');
    expect(attachmentKindIcon('file', 'text/csv', 'report.csv')).toBe('file-spreadsheet');
    expect(attachmentKindIcon('file', '', 'deck.pptx')).toBe('presentation');
    expect(attachmentKindIcon('file', 'application/zip', 'bundle.tar.gz')).toBe('file-archive');
    expect(attachmentKindIcon('file', '', 'app.svelte')).toBe('file-code');
    expect(attachmentKindIcon('image', 'image/png', 'shot.png')).toBe('image');
    expect(attachmentKindIcon('file', 'application/pdf', 'spec.pdf')).toBe('file-text');
    expect(fileIconForItem({ id: 1, proj_id: 1, created_ms: 1, file_path: '/tmp/clip.mp4', mime_type: 'video/mp4', size_bytes: 10 })).toBe('film');
    expect(fileIconForItem({ id: 2, proj_id: 1, created_ms: 1, file_path: '/tmp/data.xlsx', mime_type: '', size_bytes: 10 })).toBe('file-spreadsheet');
    expect(fileIconForItem({ id: 3, proj_id: 1, created_ms: 1, file_path: '/tmp/pkg.7z', mime_type: '', size_bytes: 10 })).toBe('file-archive');

    const localMini = normalizeClusterNode({ device_id: 'dev_local', name: 'dev_local', hostname: 'Mac-Mini.local', os: 'macOS', online: true }, 'dev_local', 'dev_local');
    expect(localMini.name).toBe('本机电脑');
    expect(resolveDeviceIcon(localMini)).toBe('hard-drive');
    expect(resolveDeviceIcon({ name: 'iPhone 16 Pro', osLabel: 'iOS', deviceFormFactor: 'phone' })).toBe('smartphone');
    expect(resolveDeviceIcon({ name: 'iPad Pro', osLabel: 'iPadOS', deviceFormFactor: 'tablet' })).toBe('tablet');
    expect(resolveDeviceIcon({ name: 'MacBook-Pro', osLabel: 'macOS' })).toBe('laptop');
    expect(resolveDeviceIcon({ name: 'Lab-Box', osLabel: 'Ubuntu Linux' })).toBe('server');
    expect(resolveDeviceIcon({ name: 'Win11-Workstation', osLabel: 'Windows' })).toBe('monitor');

    expect(formatProcessHeaderLabel({ isStreaming: true, isPreOutputPhase: true, phase: 'session', phaseLabel: '', toolCount: 0, displayMs: 0 })).toBe('正在连接引擎…');
    expect(formatProcessHeaderLabel({ isStreaming: true, isPreOutputPhase: true, phase: '', phaseLabel: '', toolCount: 0, displayMs: 0 })).toBe('引擎已连接，等待回复…');
  });

  it('enforces BotAvatar status-dot consistency, 0 live canvases on idle/waiting, and symmetric TitleBar chrome across mac/win/linux', async () => {
    const bot = makeBot({ id: 801, name: '小云朵开发' });
    workspaceStore.bots = [bot];
    catalogStore.harnessDiag = { agy: makeDiag('agy', 'ok', '1.6.0') };
    presenceStore.ingestTopicBot({ bot_id: 801, presence_seq: 1, state: 'WAITING_APPROVAL', can_stop: false });

    const hd = render(SidebarHiddenDrawer, { hiddenBots: [bot] });
    await fireEvent.click(screen.getByText(/已隐藏 1 个 Bot/));
    expect(hd.container.querySelector('[data-testid="bot-status-dot"]')?.getAttribute('data-status')).toBe('waiting');
    hd.unmount();

    const gm = render(GroupModal, { open: true, projId: 1, initialTab: 'chat' });
    expect(gm.container.querySelector('[data-testid="bot-status-dot"]')?.getAttribute('data-status')).toBe('waiting');
    gm.unmount();

    const mb = render(MessageBubble, { msg: { key: 'static-msg', id: 901, convId: 1, convSeq: 1, senderRole: 'assistant', senderBotId: 801, senderName: '小云朵开发', content: '历史消息', status: 'SENT', createdAtMs: Date.now() } });
    expect(mb.container.querySelector('[data-testid="bot-status-dot"]')).toBeNull();
    mb.unmount();

    routerStore.botModalMode = 'create';
    const bm = render(BotModal);
    expect(bm.container.querySelector('[data-testid="bot-status-dot"]')).toBeNull();
    bm.unmount();
    routerStore.botModalMode = null;

    const rIdle = render(BotAvatar, { botId: 801, name: '空闲Bot', vendor: 'agy', badge: 'idle', animated: true, showStatus: false });
    expect(rIdle.container.querySelectorAll('canvas')).toHaveLength(0);
    expect(rIdle.container.querySelector('[data-testid="bot-status-dot"]')).toBeNull();
    rIdle.unmount();

    let toggled = 0;
    mockHostBridge({ windowChromeStyle: 'mac' });
    const vMac = render(TitleBar, { sidebarOpen: true, workbenchOpen: true, showWorkbenchToggle: true, onToggleWorkbench: () => (toggled += 1) });
    expect(screen.getByTestId('titlebar-nav-left').classList.contains('is-mac-inset')).toBe(true);
    expect(screen.queryByTestId('window-controls')).toBeNull();
    await fireEvent.click(screen.getByTestId('toggle-workbench-btn'));
    expect(toggled).toBe(1);
    vMac.unmount();

    mockHostBridge({ windowChromeStyle: 'linux' });
    const vLinux = render(TitleBar, { sidebarOpen: true, workbenchOpen: false, showWorkbenchToggle: true });
    expect(screen.getByTestId('titlebar-nav-left').classList.contains('is-mac-inset')).toBe(false);
    expect(screen.queryByTestId('window-controls')).toBeNull();
    vLinux.unmount();

    mockHostBridge({ windowChromeStyle: 'win' });
    const vWin = render(TitleBar, { sidebarOpen: true, workbenchOpen: true, showWorkbenchToggle: true });
    expect(screen.getByTestId('titlebar-win-sep')).toBeTruthy();
    expect(screen.getByTestId('window-controls')).toBeTruthy();
    vWin.unmount();

    mockHostBridge({ windowChromeStyle: 'mac' });
    const vHome = render(TitleBar, { showWorkbenchToggle: false });
    expect(screen.queryByTestId('toggle-workbench-btn')).toBeNull();
    vHome.unmount();
  });

  it('enforces QuotaPopover current-pool minimum, >=720ms refresh spin, 5-segment bars, reset formatting & single HomeProjectCard stage bar', async () => {
    const groups = groupQuotaBuckets([
      { key: 'g1', groupLabel: 'Gemini Models', windowLabel: '7d', pct: 67, barLow: false, barDanger: false, resetText: '', compactResetText: '' },
      { key: 'g2', groupLabel: 'Gemini Models', windowLabel: '5h', pct: 95, barLow: false, barDanger: false, resetText: '', compactResetText: '' },
      { key: 'c1', groupLabel: 'Claude and GPT models', windowLabel: '7d', pct: 26, barLow: false, barDanger: false, resetText: '', compactResetText: '' },
    ], 'gemini-4-neon-high');
    expect(resolvePrimaryQuotaBadge(groups, '26%')).toEqual({ badgeText: '67%', pct: 67, tone: 'normal' });

    const futureMs = Date.now() + 17_400_000;
    expect(parseQuotaResponse('agy', { vendor: 'agy', valid: true, buckets: [{ group: 'Gemini', remaining_ratio: 0.8, window: '5h', reset_ms: futureMs }] })?.buckets).toHaveLength(1);
    expect([normalizeQuotaWindowLabel('weekly'), normalizeQuotaWindowLabel('7_day'), normalizeQuotaWindowLabel('5_hour')]).toEqual(['7d', '7d', '5h']);
    expect(formatResetTime(futureMs, { windowLabel: '5h', pct: 80 })).toContain('后重置');
    expect(formatResetTime(null, { windowLabel: '5h', pct: 100 })).toBe('满额');
    expect(formatResetTime(Date.now() - 60_000, { windowLabel: '7d', pct: 60 })).toBe('即将重置');
    expect(formatResetTime(Date.now() + (3 * 24 + 4) * 3600_000, { windowLabel: '7d', pct: 60, compact: true })).toBe('3天4h');
    expect(formatResetTime(Date.now() + (3 * 24 + 4) * 3600_000, { windowLabel: '7d', pct: 60 })).toBe('3天4小时后重置');

    vi.useFakeTimers();
    workspaceStore.bots = [makeBot({ id: 810, name: 'Gemini 架构师' })];
    routerStore.selectedBotId = 810;
    catalogStore.harnessDiag = { agy: makeDiag('agy', 'ok', '1.6.0'), claude: makeDiag('claude', 'unauthenticated') };
    acctUsageStore.providers = [];
    acctUsageStore.quotaByProvider = {};

    let quotaCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.diag.harness') return { ok: true, result: { harnesses: [{ vendor: 'agy', cli: 'agy', path: '/usr/local/bin/agy', status: 'ok', logged_in: true, version: '1.6.0' }] } };
      if (req.method === 'acct.quota.probe' || req.method === 'acct.quota.get') {
        quotaCalls += 1;
        const gem7d = req.method === 'acct.quota.probe' ? 0.74 : 0.67;
        return { ok: true, result: { vendor: 'agy', valid: true, data_source: 'exact', buckets: [{ group: 'Gemini Models', window: '7d', remaining_ratio: gem7d }, { group: 'Gemini Models', window: '5h', remaining_ratio: 0.95 }] } };
      }
      return { ok: true, result: { items: [] } };
    });

    const qp = render(QuotaPopover, { open: true, onClose: () => {} });
    await vi.advanceTimersByTimeAsync(20);
    await tick();
    expect(qp.container.textContent).not.toContain('Claude Code');
    expect(screen.getByTestId('quota-pool-current').textContent).toContain('67%');
    expect(qp.container.querySelectorAll('[data-testid="segmented-bar"]').length).toBeGreaterThanOrEqual(1);

    const refBtn = screen.getByTestId('quota-refresh-btn');
    await fireEvent.click(refBtn);
    await tick();
    const ico = refBtn.querySelector('.bf-pop-ref-ico');
    expect(ico?.classList.contains('is-spinning')).toBe(true);
    await vi.advanceTimersByTimeAsync(QUOTA_REFRESH_MIN_SPIN_MS - 100);
    await tick();
    expect(ico?.classList.contains('is-spinning')).toBe(true);
    await vi.advanceTimersByTimeAsync(150);
    await tick();
    expect(ico?.classList.contains('is-spinning')).toBe(false);
    expect(screen.getByTestId('quota-pool-current').textContent).toContain('74%');
    expect(quotaCalls).toBe(2);
    qp.unmount();

    const sb = render(SegmentedBar, { percent: 60, segments: 5 });
    expect(sb.container.querySelectorAll('.bf-seg-cell')).toHaveLength(5);
    sb.unmount();

    const hpc = render(HomeProjectCard, { proj: makeProject({ id: 9, name: '进度项目' }), onOpenProject: () => {}, onOpenBotConv: () => {} });
    expect(hpc.container.querySelectorAll('[data-testid="segmented-stage-bar"]')).toHaveLength(1);
    expect(hpc.container.querySelectorAll('.bf-seg-stage')).toHaveLength(3);
    expect(hpc.container.querySelector('.htb-stage-ribbon')).toBeNull();
    hpc.unmount();
  });

  it('normalizes plush eyes, Codex/DeepSeek/Agy base+tier separation, BotModelSubTab unauth filtering & 5 zero-collision perm icons', async () => {
    expect(PLUSH_EYES.map((e) => e.id)).toEqual(['sparkle', 'smile']);
    for (const preset of Object.values(ROLE_PLUSH_PRESETS)) expect(['sparkle', 'smile']).toContain(preset.eyes);
    expect(parsePlushLookJson(JSON.stringify({ shape: 'cloud', color: '#4D8DFF', eyes: 'classic' }))?.eyes).toBe('sparkle');
    expect(parsePlushLookJson(JSON.stringify({ shape: 'cloud', color: '#4D8DFF', eyes: 'round' }))?.eyes).toBe('sparkle');
    expect(resolveEyeExpression('idle', 'smile')).toBe('smile');

    const dsBases = aggregateBaseModels({ vendorId: 'deepseek', models: ['deepseek-chat', 'deepseek-reasoner'] });
    expect(resolveModelIdForTier(findBaseModelForId(dsBases, 'deepseek-chat'), 'reasoner', 'deepseek-chat').modelId).toBe('deepseek-reasoner');
    expect(stripModelTierSuffix('GPT-5.4 [xhigh]')).toBe('GPT-5.4');

    const unauthCtx = { harnessDiag: { claude: makeDiag('claude', 'unauthenticated') }, providers: [], quotaByProvider: {} };
    expect(resolveVendorConnectionState('claude', unauthCtx).status).toBe('unauthenticated');
    expect(isVendorActiveForSelection('claude', unauthCtx)).toBe(false);

    workspaceStore.projects = [makeProject({ id: 1, name: '核心引擎' })];
    workspaceStore.bots = [
      makeBot({ id: 10, projId: 1, name: '架构师', vendor: 'agy', model: 'gemini-4-neon-high', reasoningTier: 'high' }),
      makeBot({ id: 11, projId: 1, name: 'Codex 研发', vendor: 'codex', model: 'gpt-6.2-sol', reasoningTier: 'medium' }),
    ];
    catalogStore.harnessDiag = { agy: makeDiag('agy', 'ok'), codex: makeDiag('codex', 'ok'), claude: makeDiag('claude', 'unauthenticated') };
    catalogStore.liveModelsByVendor = {
      agy: [{ id: 'gemini-4-neon-low', display_name: 'Gemini 4 Neon (Low)' }, { id: 'gemini-4-neon-high', display_name: 'Gemini 4 Neon (High)' }],
      codex: [{ id: 'gpt-6.2-sol', display_name: 'GPT-6.2-Sol' }],
    };

    const bm = render(BotModelSubTab, { projId: null });
    const vendorVals = Array.from((screen.getByTestId('bot-model-vendor-10') as HTMLSelectElement).options).map((o) => o.value);
    expect(vendorVals).toContain('agy');
    expect(vendorVals).not.toContain('claude');
    expect(Array.from((screen.getByTestId('bot-model-name-10') as HTMLSelectElement).options).map((o) => o.textContent)).toEqual(['Gemini 4 Neon']);
    expect(screen.getByTestId('bot-model-service-tier-11')).toBeTruthy();
    bm.unmount();

    expect(formatPermModeLabel('Suggest', 'suggest')).toBe('审批确认');
    expect(formatPermModeLabel('Accept Edits', 'acceptEdits')).toBe('自动编辑');
    expect(formatPermModeLabel('Plan', 'plan')).toBe('只读规划');
    expect(formatPermModeDescription('透传 --dangerously-skip-permissions 启动全自动模式', 'turbo')).toBe('全自动执行文件修改与命令，无需逐次确认（仅限受信项目）');

    let changed: { vendor: string; model: string; tier: string; serviceTier?: string } | null = null;
    const cb = render(ComposerBar, { convId: 820, initialVendor: 'codex', initialModel: 'gpt-6.2-sol', initialTier: 'medium', onVendorChange: (p: { vendor: string; model: string; tier: string; serviceTier?: string }) => { changed = p; } });
    await fireEvent.click(screen.getByTestId('composer-model-trigger'));
    expect(screen.queryByTestId('composer-vendor-group-claude')).toBeNull();
    await fireEvent.click(screen.getByTestId('composer-tier-btn-xhigh'));
    expect(changed).toMatchObject({ vendor: 'codex', model: 'gpt-6.2-sol', tier: 'xhigh' });
    await fireEvent.click(screen.getByTestId('composer-service-tier-fast'));
    expect(changed).toMatchObject({ vendor: 'codex', model: 'gpt-6.2-sol', serviceTier: 'fast' });
    expect(screen.getByTestId('composer-fast-badge')).toBeTruthy();
    cb.unmount();

    const pp = render(ComposerPermPopover, {
      open: true, vendorLabel: 'Claude', selectedMode: 'bypassPermissions',
      modes: [
        { id: 'plan', name: 'Plan', description: '', skip_perms: false },
        { id: 'default', name: 'Default', description: '', skip_perms: false },
        { id: 'acceptEdits', name: 'Accept Edits', description: '', skip_perms: false },
        { id: 'auto', name: 'Auto', description: '', skip_perms: false },
        { id: 'bypassPermissions', name: 'Bypass', description: '', skip_perms: true },
      ],
      onToggle: () => {}, onSelect: () => {},
    });
    const icons = ['plan', 'default', 'acceptEdits', 'auto', 'bypassPermissions'].map((id) => screen.getByTestId(`perm-mode-${id}`).getAttribute('data-icon'));
    expect(icons).toEqual(['eye', 'shield', 'pencil', 'sparkles', 'shield-alert']);
    pp.unmount();
  });

  it('validates TelemetryPill /compact, MessageBubble copy/quote/450ms long-press, Cron summary, Accounts labels & Workbench offline device card', async () => {
    let compacted = false;
    streamStore.ingestTurnMetric({ conv_id: 909, turn_id: 7, bot_id: 1, used_tokens: 42_000, context_window: 200_000, output_tps: 78.4, cache_hit_rate: 0.85, ttft_ms: 320, elapsed_ms: 4200, input_tokens: 30_000, output_tokens: 1_200, cached_input_tokens: 25_500, cost_usd: 0.0123 });
    const tp = render(ComposerTelemetryPill, { convId: 909, vendor: 'claude', model: 'claude-sonnet-4-5', onCompact: () => { compacted = true; } });
    await fireEvent.click(screen.getByTestId('composer-telemetry-pill'));
    const pop = screen.getByTestId('composer-telemetry-popover');
    expect(pop.textContent).toContain('42K / 200K');
    expect(pop.textContent).toContain('78.4 tok/s');
    await fireEvent.click(screen.getByTestId('composer-compact-btn'));
    expect(compacted).toBe(true);
    tp.unmount();

    const dyn = render(BotDynamicTab, { projId: 1, botId: 10 });
    expect(dyn.container.textContent).toContain('定时任务');
    expect(dyn.container.textContent).toContain('暂无定时任务');
    dyn.unmount();

    vi.useFakeTimers();
    const prevClipboardDesc = Object.getOwnPropertyDescriptor(navigator, 'clipboard');
    Object.defineProperty(navigator, 'clipboard', {
      configurable: true,
      value: { writeText: vi.fn().mockResolvedValue(undefined) },
    });
    let quotedId: number | null = null;
    const mb = render(MessageBubble, { msg: { key: 'msg-501', id: 501, convId: 1, convSeq: 2, senderRole: 'assistant', senderName: '助手', content: '回复正文', status: 'SENT', createdAtMs: Date.now(), streaming: false }, onReply: (m: { id: number }) => { quotedId = m.id; } });
    try {
      await fireEvent.click(screen.getByTestId('msg-quick-copy-501'));
      await Promise.resolve();
      await tick();
      expect(screen.getByTestId('msg-quick-copy-501').textContent).toContain('已复制');
      await fireEvent.click(screen.getByTestId('msg-quick-reply-501'));
      expect(quotedId).toBe(501);
      await fireEvent.pointerDown(mb.container.querySelector('article') as HTMLElement, { button: 0, clientX: 40, clientY: 50 });
      vi.advanceTimersByTime(460);
      await waitFor(() => expect(screen.getByRole('menu')).toBeTruthy());
    } finally {
      mb.unmount();
      if (prevClipboardDesc) Object.defineProperty(navigator, 'clipboard', prevClipboardDesc);
      else delete (navigator as unknown as { clipboard?: unknown }).clipboard;
      vi.useRealTimers();
    }

    expect(formatCronSummary('0 9 * * 1-5')).toBe('工作日 09:00');
    expect(formatCronSummary('*/15 * * * *')).toBe('每 15 分钟');

    routerStore.settingsOpen = true;
    const sm = render(SettingsModal);
    expect(screen.queryByTestId('settings-nav-accounts')).toBeNull();
    expect(screen.getByTestId('settings-nav-permissions')).toBeTruthy();
    sm.unmount();
    routerStore.settingsOpen = false;

    const rPerms = render(BotExecPermsPane, { projId: 1 });
    expect(screen.getByTestId('accounts-tab-proxy').textContent?.trim()).toBe('API 中转池');
    expect(rPerms.container.textContent).not.toContain('更多平台');
    rPerms.unmount();

    workspaceStore.projects = [makeProject({ id: 1 })];
    workspaceStore.bots = [makeBot({ id: 501, execDeviceId: 'dev-off' })];
    clusterStore.nodes = [
      { deviceId: 'dev-off', name: 'MacStudio', osLabel: 'macOS', deviceFormFactor: 'desktop', roleTier: ROLE_TIER.WORKSTATION, isLocal: false, isPrimary: false, online: false, rttMs: 0, headless: false, remoteControlAllowed: true, harnessCaps: {} },
    ];
    mockRpcTransport(async () => ({ ok: true, result: { items: [], devices: [] } }));
    routerStore.projId = 1; routerStore.selectedBotId = 501; routerStore.workbenchTab = 'devices';
    const rWb = render(WorkbenchPane);
    expect(screen.queryByTestId('wb-pill-devices')).toBeNull();
    expect(screen.getByTestId('device-square-card-dev-off').classList.contains('is-offline')).toBe(true);
    expect((screen.getByTestId('device-connect-btn-dev-off') as HTMLButtonElement).disabled).toBe(true);
    rWb.unmount();
  });

  it('handles model tier resolution, TOPIC_BOT merge/role_updated, system theme matchMedia, and closed model popover a11y', async () => {
    catalogStore.liveModelsByVendor = {
      agy: [
        { id: 'gemini-4-neon', display_name: 'Gemini 4 Neon' },
        { id: 'gemini-4-neon-high', display_name: 'Gemini 4 Neon (High)' },
        { id: 'gemini-4-neon-medium', display_name: 'Gemini 4 Neon (Medium)' },
      ],
    };
    const agyMeta = buildLiveVendorCatalog().find((v) => v.id === 'agy')!;
    expect(resolveModelTierOptions({ vendor: 'agy', model: 'gemini-4-neon', tier: 'xhigh', meta: agyMeta })).toMatchObject({ embeddedTier: false, effectiveTier: 'xhigh' });
    expect(normalizeModelTierSelection({ vendor: 'agy', model: 'gemini-4-neon-high', tier: 'medium', changed: 'tier', meta: agyMeta })).toEqual({ model: 'gemini-4-neon-medium', tier: 'medium' });

    const rPop = render(ComposerModelPopover, { open: false, catalog: [agyMeta], currentVendor: agyMeta, selectedVendor: 'agy', selectedModel: 'gemini-4-neon', selectedTier: 'xhigh', onPickModel: vi.fn() });
    expect(screen.queryByRole('dialog')).toBeNull();
    rPop.unmount();

    workspaceStore.init();
    workspaceStore.projects = [makeProject({ id: 1 })];
    workspaceStore.bots = [makeBot({ id: 501, model: 'gemini-4-neon', reasoningTier: 'medium' })];
    await pushRouter.handleMessage({ topic: TOPICS.TOPIC_BOT, seq: 1, payload: { bot_id: 501, name: '已同步Bot', model: 'gemini-4-neon-high', effort: 'xhigh', perm_mode: 'auto', pinned: true } });
    expect(workspaceStore.getBot(501)).toMatchObject({ name: '已同步Bot', model: 'gemini-4-neon-high', reasoningTier: 'xhigh', permMode: 'auto', pinned: true });
    await pushRouter.handleMessage({ topic: TOPICS.TOPIC_BOT, seq: 2, payload: { event: 'role_updated', role: { id: 77, proj_id: 1, name: '架构师', role_prompt: '严格遵循正本' } } });
    expect(workspaceStore.getRole(77)?.rolePrompt).toBe('严格遵循正本');

    let changeHandler: ((ev: MediaQueryListEvent) => void) | null = null;
    const origMatchMedia = window.matchMedia;
    window.matchMedia = vi.fn().mockImplementation(() => ({
      matches: false, media: '(prefers-color-scheme: dark)',
      addEventListener: (_ev: string, fn: (e: MediaQueryListEvent) => void) => { changeHandler = fn; },
      removeEventListener: vi.fn(),
    })) as unknown as typeof window.matchMedia;
    try {
      prefsStore.set('theme', 'system');
      expect(prefsStore.resolvedTheme).toBe('light');
      changeHandler!({ matches: true } as MediaQueryListEvent);
      expect(prefsStore.resolvedTheme).toBe('dark');
    } finally {
      window.matchMedia = origMatchMedia;
      prefsStore.set('theme', 'light');
    }
  });
});
