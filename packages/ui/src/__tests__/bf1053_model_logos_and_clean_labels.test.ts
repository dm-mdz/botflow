import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import type { VendorId } from '@botflow/core/protocol';
import { normalizeHarnessBrand, resolveModelFamilyBrand, type BrandId } from '../lib/model_brand';
import {
  formatModelDisplayLabel,
  prettifyModelIdFallback,
  resolveCleanModelLabel,
  stripTechnicalModelIdSuffixes,
} from '../lib/model_display';
import { catalogStore, normalizeHarnessDiagItem, type HarnessDiagItem } from '../bindings/catalog.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { workspaceStore, type BotItem, type ProjectItem } from '../bindings/workspace.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import ComposerModelPopover from '../components/chat/ComposerModelPopover.svelte';
import ComposerTelemetryPill from '../components/chat/ComposerTelemetryPill.svelte';
import { buildLiveVendorCatalog } from '../components/chat/composer_selection';
import { BrandLogo } from '../components/common';
import BotModalModelFields from '../components/modals/BotModalModelFields.svelte';
import BotModelSubTab from '../components/settings/settings/BotModelSubTab.svelte';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import { formatPhoneModelChip } from '../shells/compact/compact_chat_perspective';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function makeDiag(vendor: VendorId): HarnessDiagItem {
  return normalizeHarnessDiagItem({
    vendor,
    cli: vendor,
    path: `/usr/local/bin/${vendor}`,
    status: 'ok',
    logged_in: true,
    installed: true,
    version: '1.0.0',
  });
}

function makeBot(id: number, overrides: Partial<BotItem> = {}): BotItem {
  return {
    id,
    projId: 1,
    groupId: null,
    name: `Bot-${id}`,
    role: '研发',
    vendor: 'agy',
    model: 'claude-opus-4-6-20260301-high',
    reasoningTier: 'high',
    permMode: 'default',
    isManager: false,
    sortOrder: 0,
    hidden: false,
    pinned: false,
    handoffSummary: '',
    execDeviceId: '',
    bindEpoch: 1,
    extraDirs: [],
    ...overrides,
  };
}

function makeProject(id = 1): ProjectItem {
  return {
    projUid: `proj-${id}`,
    name: `Proj-${id}`,
    description: '',
    workspacePath: `/tmp/proj-${id}`,
    archived: false,
    managerBotId: null,
    stages: [],
    homeModulesOrder: [],
    id,
  };
}

describe('BF-1053: Two-Layer Harness & Model-Family Logos + Clean Model Display Names Across All Platforms', () => {
  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
    resetTestHarness();
    mockRpcTransport(null);
    prefsStore.setLang('zh-CN');
    catalogStore.harnessDiag = {};
    catalogStore.liveModelsByVendor = {};
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    chatStore.conversations = [];
  });

  it('resolves model-family brand first regardless of outer harness and renders crisp inline BrandLogo SVGs for all 8 brands', () => {
    // Antigravity harness running Gemini or Claude families
    expect(resolveModelFamilyBrand('gemini-2.5-pro-preview-06-05', 'Gemini 2.5 Pro', 'agy')).toBe('gemini');
    expect(resolveModelFamilyBrand('gemma-3-27b', undefined, 'agy')).toBe('gemini');
    expect(resolveModelFamilyBrand('imagen-3', undefined, 'agy')).toBe('gemini');
    expect(resolveModelFamilyBrand('veo-2', undefined, 'agy')).toBe('gemini');
    expect(resolveModelFamilyBrand('claude-opus-4-6-20260301-high', 'Claude Opus 4.6', 'agy')).toBe('claude');
    expect(resolveModelFamilyBrand('claude-sonnet-4-5', undefined, 'opencode')).toBe('claude');
    expect(resolveModelFamilyBrand('haiku-4-5', undefined, 'agy')).toBe('claude');

    // OpenAI / Codex families including o1/o3/o4
    expect(resolveModelFamilyBrand('gpt-5.4-codex', 'GPT-5.4', 'codex')).toBe('codex');
    expect(resolveModelFamilyBrand('o1-preview', undefined, 'agy')).toBe('codex');
    expect(resolveModelFamilyBrand('o3-mini', undefined, 'codex')).toBe('codex');
    expect(resolveModelFamilyBrand('o4-mini-high', undefined, 'codex')).toBe('codex');

    // DeepSeek / Qwen / Kimi / Moonshot & harness fallback
    expect(resolveModelFamilyBrand('deepseek-reasoner', 'DeepSeek', 'deepseek')).toBe('deepseek');
    expect(resolveModelFamilyBrand('qwen3.8-max', 'Qwen3.8 Max', 'qwen')).toBe('qwen');
    expect(resolveModelFamilyBrand('kimi-k3.1-pro', 'Kimi K3.1 Pro', 'kimi')).toBe('kimi');
    expect(resolveModelFamilyBrand('moonshot-v1-128k', undefined, 'opencode')).toBe('kimi');
    expect(resolveModelFamilyBrand('opencode/big-pickle', 'OpenCode Big Pickle', 'opencode')).toBe('opencode');
    expect(resolveModelFamilyBrand('custom-unmapped-model', undefined, 'agy')).toBe('agy');
    expect(normalizeHarnessBrand('antigravity')).toBe('agy');

    const allBrands: readonly BrandId[] = ['agy', 'codex', 'claude', 'gemini', 'opencode', 'deepseek', 'qwen', 'kimi'];
    for (const brand of allBrands) {
      const view = render(BrandLogo, { brand, size: 14 });
      const svg = view.container.querySelector('svg');
      expect(svg).toBeTruthy();
      expect(svg?.getAttribute('data-brand')).toBe(brand);
      expect(svg?.getAttribute('aria-hidden')).toBe('true');
      expect(svg?.querySelectorAll('text')).toHaveLength(0);
      expect(svg?.querySelectorAll('image')).toHaveLength(0);
      expect(svg?.querySelectorAll('path, circle, rect, line, polygon').length).toBeGreaterThan(0);
      view.unmount();
    }
  });

  it('strips trailing technical harness suffixes and resolves exact catalog menu labels across lookup helpers', () => {
    expect(stripTechnicalModelIdSuffixes('gemini-2.5-pro-preview-06-05')).toBe('gemini-2.5-pro');
    expect(stripTechnicalModelIdSuffixes('claude-opus-4-6-20260301-high')).toBe('claude-opus-4-6');
    expect(stripTechnicalModelIdSuffixes('claude-opus-4-6-thinking')).toBe('claude-opus-4-6');
    expect(stripTechnicalModelIdSuffixes('gemini-2.5-flash-exp-04-17:free')).toBe('gemini-2.5-flash');
    expect(stripTechnicalModelIdSuffixes('qwen3.8-max', 'qwen')).toBe('qwen3.8-max');

    expect(prettifyModelIdFallback('gemini-2.5-pro-preview-06-05')).toBe('Gemini 2.5 Pro');
    expect(prettifyModelIdFallback('claude-opus-4-6-20260301-high')).toBe('Claude Opus 4.6');
    expect(prettifyModelIdFallback('qwen3.8-max')).toBe('Qwen3.8 Max');
    expect(prettifyModelIdFallback('opencode/big-pickle')).toBe('OpenCode / Big Pickle');

    const catalogLabels = {
      'gemini-2.5-pro': 'Gemini 2.5 Pro',
      'claude-opus-4-6': 'Claude Opus 4.6',
      'gpt-5.4': 'GPT-5.4',
    };
    expect(formatModelDisplayLabel('gemini-2.5-pro-preview-06-05', catalogLabels, 'agy')).toBe('Gemini 2.5 Pro');
    expect(formatModelDisplayLabel('claude-opus-4-6-20260301-high', catalogLabels, 'agy')).toBe('Claude Opus 4.6');
    expect(
      resolveCleanModelLabel({
        modelId: 'claude-opus-4-6-20260301-high',
        vendorId: 'agy',
        modelLabels: catalogLabels,
      }),
    ).toBe('Claude Opus 4.6');
    expect(
      resolveCleanModelLabel({
        modelId: 'gemini-2.5-pro-preview-06-05',
        vendorId: 'agy',
      }),
    ).toBe('Gemini 2.5 Pro');
  });

  it('renders harness logos on ComposerModelPopover group headers and per-model-family logos on every model row', async () => {
    catalogStore.harnessDiag = { agy: makeDiag('agy'), codex: makeDiag('codex') };
    catalogStore.liveModelsByVendor = {
      agy: [
        { id: 'gemini-2.5-pro-preview-06-05', display_name: 'Gemini 2.5 Pro' },
        { id: 'claude-opus-4-6-20260301-high', display_name: 'Claude Opus 4.6 (High)' },
      ],
      codex: [{ id: 'gpt-5.4', display_name: 'GPT-5.4' }],
    };
    const catalog = buildLiveVendorCatalog();
    const agyMeta = catalog.find((v) => v.id === 'agy')!;

    const view = render(ComposerModelPopover, {
      open: true,
      catalog,
      currentVendor: agyMeta,
      selectedVendor: 'agy',
      selectedModel: 'claude-opus-4-6-20260301-high',
      selectedTier: 'high',
      onPickModel: vi.fn(),
    });

    // Harness logos on group headers
    const agyHeader = screen.getByTestId('composer-vendor-toggle-agy');
    expect(agyHeader.querySelector('svg[data-brand="agy"]')).toBeTruthy();
    const codexHeader = screen.getByTestId('composer-vendor-toggle-codex');
    expect(codexHeader.querySelector('svg[data-brand="codex"]')).toBeTruthy();

    // Per-model-family logos inside Antigravity group (Gemini -> gemini, Claude Opus -> claude)
    const gemItem = screen.getByTestId('composer-model-item-agy-gemini-2.5-pro-preview-06-05');
    expect(gemItem.querySelector('svg[data-brand="gemini"]')).toBeTruthy();
    expect(gemItem.querySelector('.bf-cmp-item-name')?.textContent?.trim()).toBe('Gemini 2.5 Pro');

    const claudeItem = screen.getByTestId('composer-model-item-agy-claude-opus-4-6-20260301');
    expect(claudeItem.querySelector('svg[data-brand="claude"]')).toBeTruthy();
    expect(claudeItem.querySelector('.bf-cmp-item-name')?.textContent?.trim()).toBe('Claude Opus 4.6');

    // Expand Codex group -> GPT row renders codex brand
    await fireEvent.click(codexHeader);
    const gptItem = screen.getByTestId('composer-model-item-codex-gpt-5.4');
    expect(gptItem.querySelector('svg[data-brand="codex"]')).toBeTruthy();
    expect(gptItem.querySelector('.bf-cmp-item-name')?.textContent?.trim()).toBe('GPT-5.4');

    view.unmount();
  });

  it('displays clean menu label + per-model-family logo on Desktop trigger, TelemetryPill, and Portrait CompactChatView pill', async () => {
    catalogStore.harnessDiag = { agy: makeDiag('agy'), codex: makeDiag('codex') };
    catalogStore.liveModelsByVendor = {
      agy: [
        { id: 'gemini-2.5-pro', display_name: 'Gemini 2.5 Pro' },
        { id: 'claude-opus-4-6', display_name: 'Claude Opus 4.6' },
      ],
      codex: [{ id: 'gpt-5.4', display_name: 'GPT-5.4' }],
    };

    const bot = makeBot(701, {
      vendor: 'agy',
      model: 'claude-opus-4-6-20260301-high',
      reasoningTier: 'high',
    });
    workspaceStore.projects = [makeProject(1)];
    workspaceStore.bots = [bot];
    chatStore.conversations = [
      { id: 901, projId: 1, title: 'Chat', isGroup: false, dissolved: false, memberBotIds: [701] },
    ];

    // 1. Desktop ComposerBar trigger pill
    const desktop = render(ComposerBar, {
      convId: 901,
      botId: 701,
      initialVendor: 'agy',
      initialModel: 'claude-opus-4-6-20260301-high',
      initialTier: 'high',
    });
    const trigger = screen.getByTestId('composer-model-trigger');
    expect(trigger.querySelector('svg[data-brand="claude"]')).toBeTruthy();
    expect(trigger.querySelector('.bf-cp-model-txt')?.textContent?.trim()).toBe('Claude Opus 4.6');
    expect(trigger.textContent).not.toContain('20260301');
    desktop.unmount();

    // 2. ComposerTelemetryPill clean model title
    const tel = render(ComposerTelemetryPill, {
      convId: 901,
      vendor: 'agy',
      model: 'gemini-2.5-pro-preview-06-05',
    });
    const ctxHead = tel.container.querySelector('.bf-tel-ctx-head');
    expect(ctxHead?.getAttribute('title')).toBeNull();
    expect(ctxHead?.getAttribute('aria-label')).toBe('Gemini 2.5 Pro');
    tel.unmount();

    // 3. Portrait phone formatPhoneModelChip & CompactChatView pill
    const agyMeta = buildLiveVendorCatalog().find((v) => v.id === 'agy')!;
    expect(
      formatPhoneModelChip(
        { vendor: 'agy', model: 'gemini-2.5-pro-preview-06-05' },
        agyMeta,
      ),
    ).toBe('Gemini 2.5 Pro');
    expect(
      formatPhoneModelChip(
        { vendor: 'agy', model: 'claude-opus-4-6-20260301-high', reasoningTier: 'high' },
        agyMeta,
      ),
    ).toBe('Claude Opus 4.6 · 高');

    const portrait = render(CompactChatView, {
      convId: 901,
      projId: 1,
      botId: 701,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
    });
    await tick();
    const phonePill = screen.getByTestId('phone-composer-model-pill');
    expect(phonePill.querySelector('svg[data-brand="claude"]')).toBeTruthy();
    expect(phonePill.textContent).toContain('Claude Opus 4.6');
    expect(phonePill.textContent).not.toContain('20260301');
    expect(phonePill.textContent).not.toContain('claude-opus-4-6');
    portrait.unmount();
  });

  it('renders harness + model-family logos and clean menu labels in BotModelSubTab/BotModelRow and BotModalModelFields', async () => {
    catalogStore.harnessDiag = { agy: makeDiag('agy'), codex: makeDiag('codex') };
    catalogStore.liveModelsByVendor = {
      agy: [
        { id: 'gemini-2.5-pro-preview-06-05', display_name: 'Gemini 2.5 Pro' },
        { id: 'claude-opus-4-6-20260301', display_name: 'Claude Opus 4.6' },
      ],
      codex: [{ id: 'gpt-5.4', display_name: 'GPT-5.4' }],
    };
    workspaceStore.projects = [makeProject(1)];
    workspaceStore.bots = [
      makeBot(801, {
        vendor: 'agy',
        model: 'claude-opus-4-6-20260301-high',
        reasoningTier: 'high',
      }),
    ];

    // 1. Settings BotModelSubTab + BotModelRow + interactive BotModelVisibilitySection vendor tabs (BF-1196)
    const subTab = render(BotModelSubTab, { projId: 1 });
    await tick();
    expect(screen.queryByTestId('bot-model-harness-strip')).toBeNull();
    expect(screen.getByTestId('model-vis-vendor-agy').querySelector('svg[data-brand="agy"]')).toBeTruthy();
    expect(screen.getByTestId('model-vis-vendor-codex').querySelector('svg[data-brand="codex"]')).toBeTruthy();

    const row = screen.getByTestId('bot-model-row-801');
    expect(row.querySelector('svg[data-brand="agy"]')).toBeTruthy();
    expect(row.querySelector('svg[data-brand="claude"]')).toBeTruthy();
    const rowModelSel = screen.getByTestId('bot-model-name-801') as HTMLSelectElement;
    const rowLabels = Array.from(rowModelSel.options).map((o) => o.textContent?.trim());
    expect(rowLabels).toContain('Claude Opus 4.6');
    expect(rowLabels).toContain('Gemini 2.5 Pro');
    expect(rowLabels.join('|')).not.toContain('preview-06-05');
    expect(rowLabels.join('|')).not.toContain('20260301');
    subTab.unmount();

    // 2. BotModalModelFields
    const vendors = buildLiveVendorCatalog();
    const agyMeta = vendors.find((v) => v.id === 'agy')!;
    const fields = render(BotModalModelFields, {
      groupId: '',
      vendor: 'agy',
      model: 'claude-opus-4-6-20260301',
      serviceTier: '',
      projectGroups: [],
      vendors,
      currentVendorMeta: agyMeta,
      liveModels: agyMeta.models,
      hasLiveModels: true,
      resolvedTier: {
        baseModelId: 'claude-opus-4-6-20260301',
        modelId: 'claude-opus-4-6-20260301',
        effectiveTier: 'high',
        tiers: ['low', 'medium', 'high'],
        embeddedTier: false,
        siblingTierModelMap: {},
      },
      tierLocked: false,
      onVendorChange: vi.fn(),
      onModelChange: vi.fn(),
      onTierChange: vi.fn(),
    });
    expect(fields.container.querySelector('svg[data-brand="agy"]')).toBeTruthy();
    expect(fields.container.querySelector('svg[data-brand="claude"]')).toBeTruthy();
    const modalSel = screen.getByTestId('bot-model-input') as HTMLSelectElement;
    const modalLabels = Array.from(modalSel.options).map((o) => o.textContent?.trim());
    expect(modalLabels).toEqual(['Gemini 2.5 Pro', 'Claude Opus 4.6']);
    fields.unmount();
  });
});
