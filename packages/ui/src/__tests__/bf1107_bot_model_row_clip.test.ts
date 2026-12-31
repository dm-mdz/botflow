import fs from 'node:fs';
import path from 'node:path';
import { render, screen } from '@testing-library/svelte';
import { beforeEach, describe, expect, it, vi } from 'vitest';
import { prefsStore } from '../bindings/prefs.svelte';
import { normalizeBot } from '../bindings/workspace_normalizers';
import BotModelRow from '../components/settings/settings/BotModelRow.svelte';
import { assertTargetFilesZeroCssIssues } from './css_isolation_audit';
import { resetTestHarness } from './test_harness';

const UI_SRC_ROOT = path.resolve(__dirname, '..');

function readUi(rel: string): string {
  return fs.readFileSync(path.join(UI_SRC_ROOT, rel), 'utf8');
}

describe('Cat 1 P1 (BF-1107): BotModelRow & bot_model_table.css right-clip & <=760px cascade fix', () => {
  beforeEach(() => {
    resetTestHarness();
    prefsStore.setLang('zh-CN');
  });

  it('eliminates +19px BrandLogo+select right-clip in portrait/<=760px and orders @media (max-width: 860px) before @media (max-width: 760px)', () => {
    const rowSvelte = readUi('components/settings/settings/BotModelRow.svelte');
    const bmCss = readUi('components/settings/settings/bot_model_table.css');

    // Canonical owner: .bf-bm-sel-wrap rules moved from BotModelRow.svelte <style> into bot_model_table.css
    expect(rowSvelte).not.toContain('<style>');
    expect(bmCss).toMatch(/\.bf-bm-sel-wrap\s*\{[^}]*display:\s*flex;[^}]*min-width:\s*0;[^}]*max-width:\s*100%;/s);
    expect(bmCss).toMatch(/\.bf-bm-sel-wrap\.is-model\s*\{[^}]*flex:\s*1 1 0;[^}]*min-width:\s*0;/s);
    // Desktop model select drops rigid min-width:118px so Codex 3-select combo never clips right edge
    expect(bmCss).toMatch(/\.bf-bm-model-sel\s*\{[^}]*flex:\s*1 1 0;[^}]*width:\s*0;[^}]*min-width:\s*0;[^}]*max-width:\s*100%;/s);

    // Portrait subpage / phone_portrait: wrapped selects use flex:1 1 0 + width:0 (not width:100% + flex:0 0 auto!)
    expect(bmCss).toMatch(/\.ph-subpage-body\s+\.bf-bm-sel-wrap\s*>\s*\.bf-bm-cell-sel[\s\S]*?\{[^}]*flex:\s*1 1 0;[^}]*width:\s*0;[^}]*min-width:\s*0;[^}]*max-width:\s*100%;/s);

    // Cascade order: @media (max-width: 860px) MUST precede @media (max-width: 760px), and both sit AFTER base select rules
    const idxVendorBase = bmCss.indexOf('.bf-bm-vendor-sel {');
    const idx860 = bmCss.indexOf('@media (max-width: 860px)');
    const idx760 = bmCss.indexOf('@media (max-width: 760px)');
    expect(idxVendorBase).toBeGreaterThan(-1);
    expect(idx860).toBeGreaterThan(idxVendorBase);
    expect(idx760).toBeGreaterThan(idx860);

    const media760 = bmCss.slice(idx760);
    expect(media760).toMatch(/\.bf-bm-sel-wrap\s*>\s*\.bf-bm-cell-sel[\s\S]*?\{[^}]*flex:\s*1 1 0;[^}]*width:\s*0;[^}]*min-width:\s*0;[^}]*max-width:\s*100%;/s);

    const iso = assertTargetFilesZeroCssIssues(UI_SRC_ROOT, [
      'components/settings/settings/BotModelRow.svelte',
      'components/settings/settings/bot_model_table.css',
    ]);
    expect(iso.collisionsInvolvingTargets).toEqual([]);
    expect(iso.globalInCssInTargets).toEqual([]);
    expect(iso.orphansInTargets).toEqual([]);
  });

  it('mounts Codex 3-select BotModelRow with .bf-bm-sel-wrap around vendor & model selects cleanly', () => {
    const bot = normalizeBot({
      id: 77,
      bot_uid: 'bot-uid-1107-codex',
      proj_id: 1,
      name: 'Codex Worker',
      role: '研发',
      vendor: 'codex',
      model: 'gpt-5.4-high',
      perm_mode: 'auto',
      is_manager: false,
    });
    const view = render(BotModelRow, {
      bot,
      meta: {
        id: 'codex',
        name: 'Codex',
        defaultModel: 'gpt-5.4-high',
        models: ['gpt-5.4-high'],
        modelLabels: { 'gpt-5.4-high': 'GPT-5.4 (High)' },
        supportsReasoningTier: true,
        reasoningTiers: ['medium', 'high'],
        defaultReasoningTier: 'high',
      } as never,
      baseModels: [{
        baseId: 'gpt-5.4',
        label: 'GPT-5.4',
        defaultModelId: 'gpt-5.4-high',
        tiers: ['medium', 'high'],
        tierToModelId: { medium: 'gpt-5.4-medium', high: 'gpt-5.4-high' },
        isSiblingMapped: true,
        modelIds: ['gpt-5.4-medium', 'gpt-5.4-high'],
      }],
      vendorOptions: [{ id: 'codex', name: 'Codex' }, { id: 'agy', name: 'Antigravity' }] as never,
      harnessNodes: [],
      switching: false,
      devLabel: (id: string) => id,
      onUpdateBot: vi.fn(),
      onUpdatePerm: vi.fn(),
      onUpdateExecDevice: vi.fn(),
    });

    const vendorSel = screen.getByTestId('bot-model-vendor-77');
    const modelSel = screen.getByTestId('bot-model-name-77');
    const stierSel = screen.getByTestId('bot-model-service-tier-77');
    expect(vendorSel.closest('.bf-bm-sel-wrap')).toBeTruthy();
    expect(modelSel.closest('.bf-bm-sel-wrap.is-model')).toBeTruthy();
    expect(stierSel).toBeTruthy();
    view.unmount();
  });
});
