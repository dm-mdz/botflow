// @vitest-environment jsdom
import { execFileSync } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import zlib from 'node:zlib';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import type { VendorId } from '@botflow/core/protocol';
import { catalogStore, normalizeHarnessDiagItem, type HarnessDiagItem } from '../bindings/catalog.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { workspaceStore, type BotItem, type ProjectItem } from '../bindings/workspace.svelte';
import PullRefreshIndicator from '../components/common/PullRefreshIndicator.svelte';
import BotExecPermsPane from '../components/settings/settings/BotExecPermsPane.svelte';
import BotModelSubTab from '../components/settings/settings/BotModelSubTab.svelte';
import { assertTargetFilesZeroCssIssues } from './css_isolation_audit';
import { mockRpcTransport, resetTestHarness } from './test_harness';

const UI_SRC_ROOT = path.resolve(__dirname, '..');
const REPO_ROOT = path.resolve(__dirname, '../../../..');

function readUi(rel: string): string {
  return fs.readFileSync(path.join(UI_SRC_ROOT, rel), 'utf8');
}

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
    execDeviceId: 'dev-mac',
    bindEpoch: 1,
    extraDirs: [],
    ...overrides,
  };
}

function makeProject(id = 1): ProjectItem {
  return {
    id,
    projUid: `proj-${id}`,
    name: `Proj-${id}`,
    description: '',
    workspacePath: `/tmp/proj-${id}`,
    archived: false,
    managerBotId: null,
    stages: [],
    homeModulesOrder: [],
  };
}

function decodeRgbaPng(filePath: string): { w: number; h: number; rows: Uint8Array[] } {
  const raw = fs.readFileSync(filePath);
  expect(raw.subarray(0, 8).equals(Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]))).toBe(true);
  const w = raw.readUInt32BE(16);
  const h = raw.readUInt32BE(20);
  const bitDepth = raw[24];
  const colorType = raw[25];
  expect(bitDepth).toBe(8);
  expect(colorType).toBe(6);

  const idatParts: Buffer[] = [];
  let pos = 8;
  while (pos < raw.length) {
    const len = raw.readUInt32BE(pos);
    const ctype = raw.subarray(pos + 4, pos + 8).toString('ascii');
    if (ctype === 'IDAT') idatParts.push(raw.subarray(pos + 8, pos + 8 + len));
    pos += 12 + len;
  }
  const decomp = zlib.inflateSync(Buffer.concat(idatParts));
  const stride = w * 4;
  const rows: Uint8Array[] = [];
  let idx = 0;
  for (let y = 0; y < h; y += 1) {
    expect(decomp[idx]).toBe(0);
    idx += 1;
    rows.push(new Uint8Array(decomp.subarray(idx, idx + stride)));
    idx += stride;
  }
  return { w, h, rows };
}

function encodeSolidRgbaPng(w: number, h: number, r: number, g: number, b: number, a: number): Buffer {
  const crcTable = new Uint32Array(256);
  for (let i = 0; i < 256; i += 1) {
    let c = i;
    for (let k = 0; k < 8; k += 1) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
    crcTable[i] = c >>> 0;
  }
  const crc32 = (buf: Buffer): number => {
    let c = 0xffffffff;
    for (let i = 0; i < buf.length; i += 1) c = crcTable[(c ^ buf[i]!) & 0xff]! ^ (c >>> 8);
    return (c ^ 0xffffffff) >>> 0;
  };
  const chunk = (ctype: string, payload: Buffer): Buffer => {
    const typeBuf = Buffer.from(ctype, 'ascii');
    const lenBuf = Buffer.alloc(4);
    lenBuf.writeUInt32BE(payload.length, 0);
    const crcBuf = Buffer.alloc(4);
    crcBuf.writeUInt32BE(crc32(Buffer.concat([typeBuf, payload])), 0);
    return Buffer.concat([lenBuf, typeBuf, payload, crcBuf]);
  };
  const ihdr = Buffer.alloc(13);
  ihdr.writeUInt32BE(w, 0);
  ihdr.writeUInt32BE(h, 4);
  ihdr[8] = 8;
  ihdr[9] = 6;
  const scan = Buffer.alloc(h * (1 + w * 4));
  for (let y = 0; y < h; y += 1) {
    const rowOff = y * (1 + w * 4);
    scan[rowOff] = 0;
    for (let x = 0; x < w; x += 1) {
      const p = rowOff + 1 + x * 4;
      scan[p] = r;
      scan[p + 1] = g;
      scan[p + 2] = b;
      scan[p + 3] = a;
    }
  }
  return Buffer.concat([
    Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]),
    chunk('IHDR', ihdr),
    chunk('IDAT', zlib.deflateSync(scan)),
    chunk('IEND', Buffer.alloc(0)),
  ]);
}

describe('Phase 3 Polish: Mac Tray Eye Cutout, PullRefreshIndicator, Portrait BotModelSubTab', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    prefsStore.setLang('zh-CN');
    mockRpcTransport(async () => ({ ok: true, result: { ok: true } }));
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('Task 1: build_mac.sh trayTemplate generator cuts out both dark eyes cleanly and avoids false cutouts on bright icons (negative boundary)', () => {
    const buildSh = fs.readFileSync(path.join(REPO_ROOT, 'packaging/mac/build_mac.sh'), 'utf8');
    const match = buildSh.match(/python3 - "\$\{TRAY_ICON_SRC\}"[^\n]*<<'PY'\n([\s\S]*?)\nPY/);
    expect(match?.[1]).toBeTruthy();
    const pyCode = match![1]!;

    const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'bf-tray-cutout-'));
    try {
      const out1x = path.join(tmpDir, 'trayTemplate.png');
      const out2x = path.join(tmpDir, 'trayTemplate@2x.png');
      const appIcon = path.join(REPO_ROOT, 'packages/ui/src/assets/app-icon.png');
      execFileSync('python3', ['-c', pyCode, appIcon, out1x, out2x], { stdio: 'pipe' });

      const hasMacSips = process.platform === 'darwin' && fs.existsSync('/usr/bin/sips');
      for (const [filePath, expSize] of [
        [out1x, 22],
        [out2x, 44],
      ] as const) {
        const { w, h, rows } = decodeRgbaPng(filePath);
        if (hasMacSips) {
          expect(w).toBe(expSize);
          expect(h).toBe(expSize);
        } else {
          expect(w).toBeGreaterThanOrEqual(expSize);
          expect(h).toBe(w);
        }
        let nonBlackRgb = 0;
        let leftEyeCutout = 0;
        let rightEyeCutout = 0;
        let opaqueBody = 0;
        for (let y = 0; y < h; y += 1) {
          const row = rows[y]!;
          for (let x = 0; x < w; x += 1) {
            const r = row[x * 4]!;
            const g = row[x * 4 + 1]!;
            const b = row[x * 4 + 2]!;
            const a = row[x * 4 + 3]!;
            if (r !== 0 || g !== 0 || b !== 0) nonBlackRgb += 1;
            if (a > 200) opaqueBody += 1;
            if (y >= Math.floor(h * 0.45) && y <= Math.floor(h * 0.6)) {
              if (x >= Math.floor(w * 0.36) && x < w / 2 && a === 0) leftEyeCutout += 1;
              if (x >= w / 2 && x <= Math.floor(w * 0.64) && a === 0) rightEyeCutout += 1;
            }
          }
        }
        expect(nonBlackRgb).toBe(0);
        expect(opaqueBody).toBeGreaterThan(w * h * 0.35);
        expect(leftEyeCutout).toBeGreaterThanOrEqual(2);
        expect(rightEyeCutout).toBeGreaterThanOrEqual(2);
        expect(Math.abs(leftEyeCutout - rightEyeCutout)).toBeLessThanOrEqual(hasMacSips ? 0 : 2);
      }

      // Negative/boundary test: solid bright orange PNG (luma > 104) MUST NOT get falsely cut out
      const brightSrc = path.join(tmpDir, 'bright_solid.png');
      const bright1x = path.join(tmpDir, 'bright_1x.png');
      const bright2x = path.join(tmpDir, 'bright_2x.png');
      fs.writeFileSync(brightSrc, encodeSolidRgbaPng(44, 44, 245, 130, 32, 255));
      execFileSync('python3', ['-c', pyCode, brightSrc, bright1x, bright2x], { stdio: 'pipe' });
      const brightDecoded = decodeRgbaPng(bright2x);
      let falseZeroAlpha = 0;
      for (const row of brightDecoded.rows) {
        for (let x = 0; x < brightDecoded.w; x += 1) {
          if (row[x * 4 + 3]! < 250) falseZeroAlpha += 1;
        }
      }
      expect(falseZeroAlpha).toBe(0);
    } finally {
      fs.rmSync(tmpDir, { recursive: true, force: true });
    }
  });

  it('Task 2: PullRefreshIndicator uses bottom-anchored borderless translucent pill, 18px ring, smooth micro-label fade >=18px, 0 hardcoded colors, and handles negative pullPx safely', async () => {
    const view = render(PullRefreshIndicator, {
      props: { phase: 'pulling', pullPx: 12, testId: 'ptr-polish' },
    });
    const wrap = screen.getByTestId('ptr-polish');
    const lbl = wrap.querySelector('.bf-ptr-lbl') as HTMLElement;
    const svg = screen.getByTestId('ptr-polish-ring');
    expect(svg.getAttribute('width')).toBe('18');
    expect(svg.getAttribute('height')).toBe('18');
    // Below 18px pull: label stays faded out so narrow gap never looks cramped/sliced
    expect(Number(lbl.style.opacity)).toBe(0);

    // At >=18px pull: micro-label fades in smoothly
    await view.rerender({ phase: 'pulling', pullPx: 30, testId: 'ptr-polish' });
    await tick();
    expect(Number(lbl.style.opacity)).toBeGreaterThan(0.5);
    expect(Number(lbl.style.opacity)).toBeLessThanOrEqual(1);

    // Negative boundary: negative pullPx clamps safely to 0px height & 0 progress with no crash
    await view.rerender({ phase: 'idle', pullPx: -15, testId: 'ptr-polish' });
    await tick();
    expect(wrap.style.height).toBe('0px');
    expect(wrap.getAttribute('data-progress')).toBe('0');
    expect(wrap.querySelector('.bf-ptr-pill')).toBeNull();
    view.unmount();

    const src = readUi('components/common/PullRefreshIndicator.svelte');
    expect(src).toContain('align-items: flex-end;');
    expect(src).toContain('padding-bottom: 6px;');
    expect(src).toContain('border: none;');
    expect(src).toContain('box-shadow: none;');
    expect(src).not.toMatch(/backdrop-filter\s*:/);
    expect(src).not.toMatch(/#[0-9a-fA-F]{3,8}\b|rgba?\s*\(/);
  });

  it('Task 3: Portrait BotModelSubTab declutters vendor strip, toolbar, 2-col Bot cards, and pill-chip visibility section with 0 desktop regression or CSS issues', async () => {
    catalogStore.harnessDiag = { agy: makeDiag('agy'), codex: makeDiag('codex'), claude: makeDiag('claude') };
    catalogStore.liveModelsByVendor = {
      agy: [
        { id: 'claude-opus-4-6-20260301', display_name: 'Claude Opus 4.6' },
        { id: 'gemini-2.5-pro-preview-06-05', display_name: 'Gemini 2.5 Pro' },
      ],
      codex: [{ id: 'gpt-5.4-high', display_name: 'GPT-5.4' }],
      claude: [{ id: 'claude-sonnet-4-5', display_name: 'Claude Sonnet 4.5' }],
    };
    clusterStore.nodes = [
      {
        deviceId: 'dev-mac',
        name: 'Mac Mini',
        osLabel: 'macOS',
        online: true,
        isPrimary: true,
        isLocal: true,
        rttMs: 1,
        deviceFormFactor: 'desktop',
        roleTier: 2,
        harnessCaps: {},
        remoteControlAllowed: true,
      } as never,
    ];
    workspaceStore.projects = [makeProject(1)];
    workspaceStore.bots = [
      makeBot(901, { name: 'Director', role: '总监', vendor: 'agy', model: 'claude-opus-4-6-20260301-high' }),
      makeBot(902, { name: 'CodexDev', role: '研发', vendor: 'codex', model: 'gpt-5.4-high' }),
    ];

    const subTab = render(BotModelSubTab, { projId: 1 });
    await tick();

    // BF-1196: dead non-interactive harness strip removed; brand icons live inside interactive visibility vendor tabs
    expect(screen.queryByTestId('bot-model-harness-strip')).toBeNull();
    for (const v of ['agy', 'codex', 'claude'] as const) {
      expect(screen.getByTestId(`model-vis-vendor-${v}`).querySelector(`svg[data-brand="${v}"]`)).toBeTruthy();
    }

    // Semantic card hooks present for 2-col portrait grid (without disturbing DOM label order)
    const row901 = screen.getByTestId('bot-model-row-901');
    expect(row901.querySelector('.bf-bm-fld-vendor')).toBeTruthy();
    expect(row901.querySelector('.bf-bm-fld-model')).toBeTruthy();
    expect(row901.querySelector('.bf-bm-tier-cell')).toBeTruthy();
    expect(row901.querySelector('.bf-bm-perm-cell')).toBeTruthy();
    expect(row901.querySelector('.bf-bm-dev-cell')).toBeTruthy();

    const row902 = screen.getByTestId('bot-model-row-902');
    expect(row902.querySelector('.bf-bm-fld-stier')).toBeTruthy();
    expect(screen.getByTestId('model-visibility-section').querySelector('.bf-bm-vis-actions')).toBeTruthy();
    subTab.unmount();

    // BF-1196 + BF-1198 + BF-1201: project selector AND batch/import buttons live directly inside collapsible project accordion header (0 separate top toolbar row, 0 duplicate project name, 0 nested <button>)
    const permsPane = render(BotExecPermsPane, { projId: 1 });
    await tick();
    expect(permsPane.container.textContent).not.toContain('Bot 模型与权限');
    expect(permsPane.container.textContent).not.toContain('配置 Bot 模型、执行权限与可见列表');
    expect(screen.getByTestId('permissions-tab-bots')).toBeTruthy();
    expect(screen.getByTestId('accounts-tab-proxy')).toBeTruthy();
    expect(screen.getByTestId('accounts-tab-harness')).toBeTruthy();

    const projHeader = screen.getByTestId('bot-model-proj-header');
    const projSection = screen.getByTestId('bot-model-proj-section-1');
    const toggleBtn = screen.getByTestId('bot-model-proj-toggle');
    const projSel = screen.getByTestId('bot-rules-proj-select');
    const batchBtn = screen.getByTestId('bot-model-batch-toggle');
    const moreBtn = screen.getByTestId('bot-model-more-btn');

    // Controls live INSIDE the collapsible header; 0 separate .bf-bm-top / .bf-bep-bar; 0 duplicate text 'Proj-1' outside <select>
    expect(projHeader.tagName).toBe('DIV');
    expect(projHeader.contains(toggleBtn)).toBe(true);
    expect(projHeader.contains(projSel)).toBe(true);
    expect(projHeader.contains(batchBtn)).toBe(true);
    expect(projHeader.contains(moreBtn)).toBe(true);
    expect(permsPane.container.querySelector('.bf-bm-top')).toBeNull();
    expect(permsPane.container.querySelector('.bf-bep-bar')).toBeNull();
    // Valid HTML/a11y: no <button> or <select> nested inside another <button>
    expect(toggleBtn.contains(projSel)).toBe(false);
    expect(toggleBtn.contains(batchBtn)).toBe(false);
    expect(projSel.closest('button')).toBeNull();
    expect(batchBtn.parentElement?.closest('button')).toBeNull();

    // Negative/boundary interaction: clicking <select> or [批量修改] MUST NOT collapse the accordion
    expect(projSection.getAttribute('data-open')).toBe('true');
    await fireEvent.click(projSel);
    await tick();
    expect(projSection.getAttribute('data-open')).toBe('true');
    await fireEvent.click(batchBtn);
    await tick();
    expect(projSection.getAttribute('data-open')).toBe('true');
    // Clicking explicit toggle button or header blank space cleanly collapses & re-expands
    await fireEvent.click(toggleBtn);
    await tick();
    expect(projSection.getAttribute('data-open')).toBe('false');
    expect(screen.queryByTestId('bot-model-proj-body-1')).toBeNull();
    await fireEvent.click(projHeader);
    await tick();
    expect(projSection.getAttribute('data-open')).toBe('true');
    expect(screen.getByTestId('bot-model-proj-body-1')).toBeTruthy();

    // BF-1201 QC fix: switching project preserves exact DOM identity & focus of both <select> and batch-scope-select (no remount)
    workspaceStore.projects = [makeProject(1), makeProject(2)];
    workspaceStore.bots = [
      makeBot(901, { projId: 1, name: 'Director', role: '总监', vendor: 'agy', model: 'claude-opus-4-6-20260301-high' }),
      makeBot(902, { projId: 2, name: 'CodexDev', role: '研发', vendor: 'codex', model: 'gpt-5.4-high' }),
    ];
    await tick();
    const scopeSelBefore = screen.getByTestId('batch-scope-select');
    await fireEvent.change(projSel, { target: { value: '2' } });
    await tick();
    expect(screen.getByTestId('bot-rules-proj-select')).toBe(projSel);
    expect(screen.getByTestId('batch-scope-select')).toBe(scopeSelBefore);

    expect(screen.queryByTestId('bot-model-harness-strip')).toBeNull();
    permsPane.unmount();

    (window as unknown as { bfHost?: unknown }).bfHost = { isControlOnly: true, hostPlatform: 'ios' };
    const mobilePerms = render(BotExecPermsPane, { projId: 1, initialSubTab: 'proxy' });
    await tick();
    expect(screen.queryByTestId('permissions-tab-bots')).toBeNull();
    expect(screen.queryByTestId('accounts-tab-proxy')).toBeNull();
    expect(screen.queryByTestId('accounts-tab-harness')).toBeNull();
    expect(screen.getByTestId('bot-model-subtab')).toBeTruthy();
    mobilePerms.unmount();
    delete (window as unknown as { bfHost?: unknown }).bfHost;

    // Negative/boundary test: empty workspace renders clean empty state without throwing
    workspaceStore.bots = [];
    const emptyTab = render(BotModelSubTab, { projId: 1 });
    await tick();
    expect(emptyTab.container.querySelector('.bf-st-empty')).toBeTruthy();
    emptyTab.unmount();

    // CSS contract verification: portrait 2-col cards, scrollable visibility vendor tabs, 36px touch controls, desktop 5-col intact
    const bmCss = readUi('components/settings/settings/bot_model_table.css');
    const visSrc = readUi('components/settings/settings/BotModelVisibilitySection.svelte');
    const subSrc = readUi('components/settings/settings/BotModelSubTab.svelte');

    // Desktop 5-col table remains intact; dead harness strip & standalone top toolbar CSS uprooted
    expect(bmCss).toContain('grid-template-columns: minmax(84px, 108px) minmax(254px, 1fr) 68px 88px minmax(104px, 132px);');
    expect(bmCss).not.toContain('.bf-bm-harness-strip');
    expect(bmCss).not.toContain('.bf-bm-harness-chip');
    expect(bmCss).not.toMatch(/\.bf-bm-top\s*\{/);
    expect(subSrc).not.toContain('bot-model-harness-strip');
    expect(bmCss).toMatch(/\.ph-subpage-body\s+\.bf-bm-proj-head[\s\S]*?border-radius:\s*var\(--radius-md\);/);
    expect(bmCss).toMatch(/\.ph-subpage-body\s+\.bf-bm-grid\.bf-bm-row[\s\S]*?grid-template-columns:\s*repeat\(2,\s*minmax\(0,\s*1fr\)\);/);
    expect(bmCss).toMatch(/\.ph-subpage-body\s+\.bf-bm-cell-sel[\s\S]*?height:\s*36px;/);
    expect(visSrc).toContain('flex-wrap: wrap;');
    expect(visSrc).toContain('border-radius: var(--radius-pill);');
    expect(visSrc).toContain('<BrandLogo brand={v.id} size={13} />');

    // No hardcoded colors, no backdrop-filter, no <style> collision in BotModelSubTab
    expect(subSrc).not.toContain('<style>');
    expect(bmCss).not.toMatch(/#[0-9a-fA-F]{3,8}\b|rgba?\s*\(|backdrop-filter\s*:/);
    expect(visSrc).not.toMatch(/#[0-9a-fA-F]{3,8}\b|rgba?\s*\(|backdrop-filter\s*:/);

    const iso = assertTargetFilesZeroCssIssues(UI_SRC_ROOT, [
      'components/settings/settings/BotExecPermsPane.svelte',
      'components/settings/settings/BotModelSubTab.svelte',
      'components/settings/settings/BotModelProjectSection.svelte',
      'components/settings/settings/BotModelToolbar.svelte',
      'components/settings/settings/BotModelRow.svelte',
      'components/settings/settings/BotModelVisibilitySection.svelte',
      'components/settings/settings/bot_model_table.css',
    ]);
    expect(iso.collisionsInvolvingTargets).toEqual([]);
    expect(iso.globalInCssInTargets).toEqual([]);
    expect(iso.orphansInTargets).toEqual([]);
  });
});
