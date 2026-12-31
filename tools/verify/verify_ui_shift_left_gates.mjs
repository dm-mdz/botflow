#!/usr/bin/env node
/**
 * BotFlow UI Shift-Left Gates 3b + 3c + 3d (aligned 1:1 with DAO-173/174 shu-code-ui-render-gate).
 *
 * - Gate 3b (>=50-item overflow stress seed builder):
 *     Generates >=60 library files, >=55 vault credentials (incl. 64-char unbroken usernames + CJK notes),
 *     >=55 dynamic steps (incl. long CJK strings), >=55 usage rows (>=3x viewport height).
 * - Gate 3c (4-viewport headless Chromium geometry gate):
 *     Audits 1440x900, 1024x768, 820x1180, 360x800 asserting:
 *       (i)   0 horizontal overflow (scrollWidth <= clientWidth + 2)
 *       (ii)  all visible interactive controls/chips/buttons >= 24px height (explicit decorative dot whitelist)
 *       (iii) 0 sibling interactive overlaps (>2px both axes)
 *       (iv)  0 crushed 1-char-per-line CJK vertical wraps
 *     --self-test runs REAL headless Chromium against:
 *       (1) positive >=50-item seeded 4-viewport fixture (PASS, >=3x viewport height)
 *       (2) 4 synthetic negative fixtures (horizontal overflow, <24px crushed filter chip,
 *           sibling button overlap, 1-char CJK vertical wrap) proving all 4 are caught (FAIL).
 * - Gate 3d (conditional first-frame PNG self-check):
 *     --first-frame --dist-dir packages/ui/dist [--changed-files <csv>] [--png-dir <dir>]
 *     Skips with 0 Chromium launch when --changed-files does not touch splash/boot/shell/layout files.
 *     Otherwise captures 100ms, 500ms, 1200ms Light + Dark PNGs and checks non-blank luminance variance.
 */
import assert from 'node:assert/strict';
import crypto from 'node:crypto';
import fs from 'node:fs';
import http from 'node:http';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import zlib from 'node:zlib';
import { spawn } from 'node:child_process';
import { fileURLToPath, pathToFileURL } from 'node:url';

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const REPO_ROOT = path.resolve(__dirname, '../..');
const DEFAULT_DIST_DIR = path.join(REPO_ROOT, 'packages/ui/dist');
const DEFAULT_OUT_DIR =
  process.env.BOTFLOW_VERIFY_OUT_DIR || path.join(os.tmpdir(), 'botflow_ui_shift_left');

const { CdpClient, sleep, waitForCdpPageTarget } = await import(
  pathToFileURL(path.join(REPO_ROOT, 'test/e2e_golden/cdp_client.mjs')).href
);

export const FOUR_VIEWPORTS = [
  { name: 'desktop_1440x900', width: 1440, height: 900, mobile: false },
  { name: 'tablet_land_1024x768', width: 1024, height: 768, mobile: false },
  { name: 'tablet_port_820x1180', width: 820, height: 1180, mobile: true },
  { name: 'phone_360x800', width: 360, height: 800, mobile: true },
];

const FIRST_FRAME_CAPTURE_MS = [100, 500, 1200];

const FIRST_FRAME_TRIGGER_PATTERNS = [
  /(?:^|\/)index\.html$/i,
  /(?:^|\/)boot[-_](?:splash|theme)/i,
  /(?:^|\/)splash\//i,
  /(?:^|\/)shells\//i,
  /(?:^|\/)styles\//i,
  /(?:^|\/)App\.svelte$/i,
  /(?:^|\/)main\.ts$/i,
  /(?:^|\/)(?:LaunchScreen|Splash)/i,
  /(?:^|\/)viewport/i,
  /theme/i,
  /layout/i,
  /verify_ui_shift_left_gates\.mjs$/i,
];

const MIME_MAP = {
  '.html': 'text/html; charset=utf-8',
  '.js': 'application/javascript; charset=utf-8',
  '.mjs': 'application/javascript; charset=utf-8',
  '.css': 'text/css; charset=utf-8',
  '.json': 'application/json; charset=utf-8',
  '.svg': 'image/svg+xml',
  '.png': 'image/png',
  '.webp': 'image/webp',
  '.woff2': 'font/woff2',
  '.ico': 'image/x-icon',
};

function resolveChromeBinary() {
  const candidates = [
    process.env.BOTFLOW_CHROME_BIN || '',
    '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome',
    '/Applications/Chromium.app/Contents/MacOS/Chromium',
    '/usr/bin/google-chrome',
    '/usr/bin/chromium',
    '/usr/bin/chromium-browser',
  ].filter(Boolean);
  for (const bin of candidates) {
    if (fs.existsSync(bin)) return bin;
  }
  throw new Error(`Chrome/Chromium binary not found; set BOTFLOW_CHROME_BIN (checked ${candidates.join(', ')})`);
}

function sha256File(filePath) {
  return crypto.createHash('sha256').update(fs.readFileSync(filePath)).digest('hex');
}

function escapeHtml(raw) {
  return String(raw)
    .replace(/&/g, '&amp;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;');
}

function getFreePort() {
  return new Promise((resolve, reject) => {
    const srv = net.createServer();
    srv.unref();
    srv.on('error', reject);
    srv.listen(0, '127.0.0.1', () => {
      const addr = srv.address();
      if (!addr || typeof addr === 'string') {
        srv.close(() => reject(new Error('Failed to acquire ephemeral port')));
        return;
      }
      const { port } = addr;
      srv.close((err) => (err ? reject(err) : resolve(port)));
    });
  });
}

function parseArgs(argv) {
  const opts = {
    selfTest: false,
    firstFrame: false,
    distDir: DEFAULT_DIST_DIR,
    changedFiles: '',
    pngDir: '',
    outJson: '',
  };
  for (let i = 0; i < argv.length; i += 1) {
    const arg = argv[i];
    if (arg === '--self-test') {
      opts.selfTest = true;
    } else if (arg === '--first-frame') {
      opts.firstFrame = true;
    } else if (arg === '--dist-dir' && argv[i + 1]) {
      opts.distDir = path.resolve(argv[i + 1]);
      i += 1;
    } else if (arg === '--changed-files' && argv[i + 1] !== undefined) {
      opts.changedFiles = String(argv[i + 1]);
      i += 1;
    } else if (arg === '--png-dir' && argv[i + 1]) {
      opts.pngDir = path.resolve(argv[i + 1]);
      i += 1;
    } else if ((arg === '--out' || arg === '--json-out') && argv[i + 1]) {
      opts.outJson = path.resolve(argv[i + 1]);
      i += 1;
    }
  }
  if (!opts.selfTest && !opts.firstFrame) {
    opts.selfTest = true;
  }
  return opts;
}

/**
 * Gate 3b: >=50-item overflow stress seed builder (>=3x viewport height).
 */
export function buildOverflowStressSeed() {
  const library = Array.from({ length: 64 }, (_, i) => {
    const n = String(i + 1).padStart(3, '0');
    const isCjk = i % 2 === 0;
    return {
      id: `lib_${n}`,
      name: isCjk
        ? `第5车次移动端竖屏布局溢出压力验收报告_${n}.md`
        : `shift_left_overflow_stress_artifact_bundle_record_${n}.json`,
      relPath: `docs/reports/phase3/wave-c/item_${n}`,
      sizeLabel: `${(12 + (i % 40) * 3.5).toFixed(1)} KB`,
      kind: i % 3 === 0 ? '文档' : i % 3 === 1 ? '日志' : '截图',
    };
  });

  const longUser64 = 'architect_enterprise_vault_unbroken_identifier_64chars_012345678';
  const vault = Array.from({ length: 58 }, (_, i) => {
    const n = String(i + 1).padStart(3, '0');
    return {
      ref_id: `vault_ref_enterprise_sso_credential_${n}`,
      scope:
        i % 3 === 0
          ? `https://enterprise-sso-gateway-${n}.internal.example.com/oauth2/authorize`
          : `https://registry-${n}.example.org/v2/botflow`,
      username:
        i < 12
          ? `${longUser64.slice(0, 61)}${n}`
          : `operator_${n}_service_account@internal.example.com`,
      note:
        i % 2 === 0
          ? `生产环境企业单点登录主账号凭据（第 ${n} 条），支持 30 分钟免重申预授权`
          : `多端同步自动化巡检密钥备注_${n}`,
      source: i % 4 === 0 ? 'AI 录入' : '手动录入',
      updated: `12-29 ${String(10 + (i % 12)).padStart(2, '0')}:${String(i % 60).padStart(2, '0')}`,
    };
  });

  const dynamicSteps = Array.from({ length: 58 }, (_, i) => {
    const n = String(i + 1).padStart(3, '0');
    return {
      id: `dyn_${n}`,
      stage: i % 3 === 0 ? '工具调用' : i % 3 === 1 ? '执行计划' : '任务',
      status: i % 5 === 0 ? 'running' : i % 7 === 0 ? 'blocked' : 'done',
      title:
        i % 2 === 0
          ? `读取文件 · …/settings/VaultSettingsPane.svelte:${100 + i}（检查窄屏账号换行与溢出保护）`
          : `执行第 ${n} 步多视口几何与中文排版左移门禁核验 · …/verify/verify_ui_shift_left_gates.mjs`,
    };
  });

  const usageRows = Array.from({ length: 58 }, (_, i) => {
    const n = String(i + 1).padStart(2, '0');
    return {
      date: `2026-11-${String((i % 28) + 1).padStart(2, '0')} #${n}`,
      model: i % 2 === 0 ? '通用推理主力模型（高配）' : '轻量快速复核模型',
      turns: 14 + (i % 35),
      tokens: `${(12.4 + i * 1.7).toFixed(1)}K`,
      cacheHit: `${(68 + (i % 28)).toFixed(1)}%`,
      costUsd: `$${(0.042 + i * 0.008).toFixed(4)}`,
    };
  });

  return {
    library,
    vault,
    dynamicSteps,
    usageRows,
    summary: {
      libraryCount: library.length,
      vaultCount: vault.length,
      dynamicStepCount: dynamicSteps.length,
      usageRowCount: usageRows.length,
      maxVaultUsernameLen: Math.max(...vault.map((v) => v.username.length)),
    },
  };
}

export function assertOverflowSeedInvariants(seed) {
  assert.ok(seed.library.length >= 60, `Gate 3b requires >=60 library files, got ${seed.library.length}`);
  assert.ok(seed.vault.length >= 55, `Gate 3b requires >=55 vault items, got ${seed.vault.length}`);
  assert.ok(seed.dynamicSteps.length >= 55, `Gate 3b requires >=55 dynamic steps, got ${seed.dynamicSteps.length}`);
  assert.ok(seed.usageRows.length >= 55, `Gate 3b requires >=55 usage rows, got ${seed.usageRows.length}`);
  assert.ok(
    seed.vault.some((v) => v.username.length >= 64 && !/\s/.test(v.username)),
    'Gate 3b requires >=64-char unbroken vault username'
  );
  assert.ok(
    seed.vault.some((v) => /[\u4e00-\u9fff]/.test(v.note)),
    'Gate 3b requires CJK vault notes'
  );
  assert.ok(
    seed.dynamicSteps.some((s) => /[\u4e00-\u9fff]{10,}/.test(s.title)),
    'Gate 3b requires long CJK dynamic step strings'
  );
}

/**
 * Gate 3d conditional trigger check.
 */
export function shouldRunFirstFrameGate(changedFilesCsv) {
  const raw = String(changedFilesCsv || '').trim();
  if (!raw) {
    return { run: true, reason: 'no_changed_files_filter', matched: [] };
  }
  const files = raw
    .split(/[\s,]+/)
    .map((s) => s.trim())
    .filter(Boolean);
  if (files.length === 0) {
    return { run: true, reason: 'empty_changed_files_list', matched: [] };
  }
  const matched = files.filter((f) => FIRST_FRAME_TRIGGER_PATTERNS.some((re) => re.test(f)));
  if (matched.length === 0) {
    return { run: false, reason: 'no_splash_boot_shell_layout_changes', matched: [] };
  }
  return { run: true, reason: 'matched_splash_boot_shell_layout_files', matched };
}

/**
 * In-page Gate 3c geometry auditor executed inside real headless Chromium.
 */
const IN_PAGE_SHIFT_LEFT_AUDIT_EXPR = `(() => {
  const vw = window.innerWidth;
  const vh = window.innerHeight;
  const isVisible = (el) => {
    if (!el || !el.isConnected) return false;
    let cur = el;
    while (cur && cur !== document.documentElement) {
      if (cur.hasAttribute && (cur.hasAttribute('inert') || cur.getAttribute('aria-hidden') === 'true')) {
        return false;
      }
      const cs = window.getComputedStyle(cur);
      if (
        !cs ||
        cs.display === 'none' ||
        cs.visibility === 'hidden' ||
        Number(cs.opacity) === 0 ||
        cs.contentVisibility === 'hidden'
      ) {
        return false;
      }
      cur = cur.parentElement;
    }
    const r = el.getBoundingClientRect();
    if (r.width <= 0.5 || r.height <= 0.5) return false;
    return true;
  };
  const isDecorativeDot = (el) => {
    if (!el || !el.getAttribute) return false;
    if (el.getAttribute('data-decorative-dot') === 'true' || el.hasAttribute('data-tiny-decorative')) return true;
    const tag = (el.tagName || '').toLowerCase();
    if (tag === 'button' || tag === 'a' || tag === 'select' || tag === 'input') return false;
    if (el.getAttribute('role') === 'button' || el.getAttribute('role') === 'tab') return false;
    const cls = typeof el.className === 'string' ? el.className : '';
    return /\\b(?:bf-dot|bf-status-dot|bf-indicator-dot|bf-badge-dot)\\b/.test(cls);
  };
  const labelOf = (el) => {
    const tid = el.getAttribute && el.getAttribute('data-testid');
    const tag = (el.tagName || '').toLowerCase();
    const cls = typeof el.className === 'string' ? el.className.trim().split(/\\s+/).slice(0, 2).join('.') : '';
    const txt = (el.textContent || '').replace(/\\s+/g, ' ').trim().slice(0, 32);
    return (tid ? '[data-testid="' + tid + '"]' : tag + (cls ? '.' + cls : '')) + (txt ? ' "' + txt + '"' : '');
  };

  // (i) Horizontal overflow (scrollWidth <= clientWidth + 2)
  const horizontalOverflow = [];
  const docEl = document.documentElement;
  if (docEl && docEl.scrollWidth > docEl.clientWidth + 2) {
    horizontalOverflow.push({
      element: 'html',
      scrollWidth: docEl.scrollWidth,
      clientWidth: docEl.clientWidth,
      deltaPx: docEl.scrollWidth - docEl.clientWidth,
    });
  }
  const boxSel = 'section, main, aside, header, nav, form, article, div, ul, table, tr, td';
  for (const el of document.querySelectorAll(boxSel)) {
    if (!isVisible(el)) continue;
    if (el.clientWidth <= 0) continue;
    const cs = window.getComputedStyle(el);
    if (!cs) continue;
    if (cs.overflowX === 'auto' || cs.overflowX === 'scroll') continue;
    if (cs.textOverflow === 'ellipsis' && cs.overflowX === 'hidden') continue;
    if (el.hasAttribute('data-allow-hscroll') || el.closest('pre, code, .xterm, [data-allow-hscroll]')) continue;
    const delta = el.scrollWidth - el.clientWidth;
    if (delta > 2) {
      horizontalOverflow.push({
        element: labelOf(el),
        scrollWidth: el.scrollWidth,
        clientWidth: el.clientWidth,
        deltaPx: Math.round(delta),
        overflowX: cs.overflowX,
      });
      if (horizontalOverflow.length >= 25) break;
    }
  }

  // (ii) Visible interactive controls / chips / buttons >= 24px height
  const ctrlSel = 'button, [role="button"], [role="tab"], a[href], select, input:not([type="hidden"]):not([type="checkbox"]):not([type="radio"]), [class*="chip"], [class*="pill"]';
  const rawCtrls = Array.from(document.querySelectorAll(ctrlSel));
  const ctrls = [];
  const crushedInteractive = [];
  for (const el of rawCtrls) {
    if (!isVisible(el)) continue;
    if (isDecorativeDot(el)) continue;
    const r = el.getBoundingClientRect();
    ctrls.push({ el, rect: r });
    if (r.height < 24) {
      crushedInteractive.push({
        element: labelOf(el),
        width: Math.round(r.width * 10) / 10,
        height: Math.round(r.height * 10) / 10,
      });
    }
  }

  // (iii) Sibling interactive control overlaps (>2px both axes)
  const siblingOverlap = [];
  const layerSel = '[role="dialog"], [role="menu"], .bf-modal-backdrop, .bf-modal, [data-modal="true"]';
  for (let i = 0; i < ctrls.length; i += 1) {
    const a = ctrls[i];
    for (let j = i + 1; j < ctrls.length; j += 1) {
      const b = ctrls[j];
      if (a.el.contains(b.el) || b.el.contains(a.el)) continue;
      if (a.el.closest(layerSel) !== b.el.closest(layerSel)) continue;
      const iw = Math.min(a.rect.right, b.rect.right) - Math.max(a.rect.left, b.rect.left);
      const ih = Math.min(a.rect.bottom, b.rect.bottom) - Math.max(a.rect.top, b.rect.top);
      if (iw > 2 && ih > 2) {
        siblingOverlap.push({
          a: labelOf(a.el),
          b: labelOf(b.el),
          interW: Math.round(iw * 10) / 10,
          interH: Math.round(ih * 10) / 10,
        });
        if (siblingOverlap.length >= 25) break;
      }
    }
    if (siblingOverlap.length >= 25) break;
  }

  // (iv) Crushed 1-char-per-line CJK vertical wraps
  const cjkVerticalWrap = [];
  const textSel = 'button, label, h1, h2, h3, h4, span, p, a, th, td, dt, div';
  const cjkRe = /[\\u4e00-\\u9fff]/g;
  for (const el of document.querySelectorAll(textSel)) {
    if (!isVisible(el)) continue;
    if (el.children.length > 1) continue;
    if (el.children.length === 1 && (el.children[0].children.length > 0)) continue;
    const text = (el.textContent || '').replace(/\\s+/g, '').trim();
    if (text.length < 2) continue;
    const cs = window.getComputedStyle(el);
    if (!cs || cs.writingMode.startsWith('vertical')) continue;
    const fontSize = parseFloat(cs.fontSize) || 14;
    const r = el.getBoundingClientRect();
    const cjkMatches = text.match(cjkRe);
    const hasCjk = Boolean(cjkMatches && cjkMatches.length >= 2);
    const isCrushedCjk = hasCjk && r.width < fontSize * 2.2 && r.height > fontSize * 2.5;
    const isCrushedGeneral = r.height > fontSize * 3.0 && r.width < fontSize * 2.5;
    if (isCrushedCjk || isCrushedGeneral) {
      cjkVerticalWrap.push({
        element: labelOf(el),
        text: text.slice(0, 24),
        width: Math.round(r.width * 10) / 10,
        height: Math.round(r.height * 10) / 10,
        fontSize: Math.round(fontSize * 10) / 10,
      });
      if (cjkVerticalWrap.length >= 25) break;
    }
  }

  const scrollHeight = docEl ? docEl.scrollHeight : 0;
  return {
    viewport: { width: vw, height: vh },
    scrollHeight,
    overflowHeightRatio: vh > 0 ? Math.round((scrollHeight / vh) * 100) / 100 : 0,
    stats: { controlsChecked: ctrls.length },
    horizontal_overflow: horizontalOverflow,
    crushed_interactive: crushedInteractive,
    sibling_overlap: siblingOverlap,
    cjk_vertical_wrap: cjkVerticalWrap,
  };
})()`;

function readRepoCssSafe(relPath) {
  const full = path.join(REPO_ROOT, relPath);
  return fs.existsSync(full) ? fs.readFileSync(full, 'utf8') : '';
}

function buildPositiveSeededHtml(seed) {
  const sharedCss = readRepoCssSafe('packages/ui/src/components/settings/settings/settings_shared.css');
  const vaultCss = readRepoCssSafe('packages/ui/src/components/settings/settings/vault_settings_pane.css');

  const vaultRowsHtml = seed.vault
    .map(
      (item) => `<tr class="bf-vsp-row-card" data-testid="vault-row-${escapeHtml(item.ref_id)}">
        <td>
          <div class="bf-vsp-scope">${escapeHtml(item.scope)}</div>
          <div class="bf-vsp-note">${escapeHtml(item.note)}</div>
        </td>
        <td>
          <div class="bf-vsp-user" title="${escapeHtml(item.username)}">${escapeHtml(item.username)}</div>
          <div class="bf-st-mono bf-vsp-ref">${escapeHtml(item.ref_id)}</div>
        </td>
        <td><span class="bf-vsp-mask">••••••••</span></td>
        <td><span class="bf-vsp-tag">${escapeHtml(item.source)}</span><div class="bf-vsp-note">${escapeHtml(item.updated)}</div></td>
        <td>
          <div class="bf-vsp-acts">
            <button type="button" class="bf-st-sec bf-vsp-btn-sm">预授权 30 分钟</button>
            <button type="button" class="bf-st-sec bf-vsp-btn-sm">编辑</button>
            <button type="button" class="bf-st-sec bf-vsp-btn-sm bf-vsp-danger">删除</button>
          </div>
        </td>
      </tr>`
    )
    .join('\n');

  const libraryRowsHtml = seed.library
    .map(
      (item) => `<article class="sl-card" data-testid="lib-row-${escapeHtml(item.id)}">
        <div class="sl-card-title">${escapeHtml(item.name)}</div>
        <div class="sl-card-meta">${escapeHtml(item.relPath)} · ${escapeHtml(item.sizeLabel)}</div>
        <div class="sl-card-actions">
          <button type="button" class="sl-btn">预览</button>
          <button type="button" class="sl-btn">${escapeHtml(item.kind)}</button>
        </div>
      </article>`
    )
    .join('\n');

  const dynRowsHtml = seed.dynamicSteps
    .map(
      (step) => `<div class="sl-card" data-testid="dyn-row-${escapeHtml(step.id)}">
        <div class="sl-row-head">
          <span class="bf-status-dot" data-decorative-dot="true"></span>
          <span class="sl-stage">${escapeHtml(step.stage)}</span>
        </div>
        <div class="sl-card-title">${escapeHtml(step.title)}</div>
      </div>`
    )
    .join('\n');

  const usageRowsHtml = seed.usageRows
    .map(
      (row) => `<div class="sl-card sl-usage-row">
        <div class="sl-usage-cell">${escapeHtml(row.date)}</div>
        <div class="sl-usage-cell">${escapeHtml(row.model)}</div>
        <div class="sl-usage-cell">轮次 ${row.turns} · ${escapeHtml(row.tokens)} · 命中 ${escapeHtml(row.cacheHit)} · ${escapeHtml(row.costUsd)}</div>
      </div>`
    )
    .join('\n');

  return `<!doctype html>
<html lang="zh-CN">
<head>
  <meta charset="utf-8" />
  <meta name="viewport" content="width=device-width, initial-scale=1.0" />
  <title>BotFlow UI Shift-Left Seeded Positive Fixture</title>
  <style>
    :root {
      --space-2: 8px; --space-3: 12px; --space-4: 16px; --space-5: 20px;
      --radius-sm: 6px; --radius-md: 10px; --radius-pill: 999px;
      --color-surface-card: #ffffff; --color-surface-elevated: #f8f9fa; --color-surface-hover: #eef1f5;
      --color-border-subtle: #dde2ea; --color-border-strong: #c4ccd8;
      --color-text-primary: #171923; --color-text-secondary: #4a5568; --color-text-muted: #718096;
      --color-text-inverse: #ffffff; --color-accent: #2563eb; --color-accent-subtle: #eff6ff;
      --color-success: #16a34a; --color-success-subtle: #f0fdf4;
      --color-danger: #dc2626; --color-danger-subtle: #fef2f2;
      --font-mono: ui-monospace, SFMono-Regular, Menlo, monospace;
    }
    * { box-sizing: border-box; }
    html, body {
      margin: 0; padding: 0; width: 100%; max-width: 100%;
      background: #f8f9fa; color: #171923;
      font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", "PingFang SC", sans-serif;
      font-size: 14px; line-height: 1.45;
    }
    main { display: flex; flex-direction: column; gap: 16px; padding: 12px; width: 100%; max-width: 100%; min-width: 0; }
    main > * { flex-shrink: 0; min-width: 0; max-width: 100%; }
    .sl-chips { display: flex; flex-wrap: wrap; gap: 8px; align-items: center; flex-shrink: 0; }
    .sl-chip, .sl-btn, .bf-st-pri, .bf-st-sec, .bf-vsp-btn-sm, .bf-vsp-pill {
      min-height: 28px; display: inline-flex; align-items: center; justify-content: center;
      padding: 4px 10px; border-radius: 8px; border: 1px solid #d0d7e2; background: #fff; color: #171923;
      font-size: 13px; line-height: 1.3; flex-shrink: 0;
    }
    .sl-section { display: flex; flex-direction: column; gap: 8px; min-width: 0; max-width: 100%; }
    .sl-grid { display: grid; grid-template-columns: repeat(auto-fill, minmax(min(260px, 100%), 1fr)); gap: 8px; min-width: 0; max-width: 100%; }
    .sl-card {
      display: flex; flex-direction: column; gap: 6px; padding: 10px 12px;
      border: 1px solid #dde2ea; border-radius: 10px; background: #fff;
      min-width: 0; max-width: 100%; overflow-wrap: anywhere; word-break: break-word;
    }
    .sl-card-title { font-weight: 600; min-width: 0; max-width: 100%; overflow-wrap: anywhere; word-break: break-word; }
    .sl-card-meta { font-size: 12px; color: #64748b; min-width: 0; max-width: 100%; overflow-wrap: anywhere; word-break: break-word; }
    .sl-card-actions { display: flex; flex-wrap: wrap; gap: 6px; }
    .sl-row-head { display: flex; align-items: center; gap: 6px; }
    .bf-status-dot { width: 8px; height: 8px; border-radius: 999px; background: #2563eb; display: inline-block; flex-shrink: 0; }
    .sl-stage { font-size: 12px; color: #2563eb; font-weight: 600; }
    .sl-usage-row { gap: 4px; }
    .sl-usage-cell { min-width: 0; max-width: 100%; overflow-wrap: anywhere; word-break: break-word; }
    ${sharedCss}
    ${vaultCss}
  </style>
</head>
<body>
  <main class="ph-subpage" data-testid="shift-left-positive-root">
    <header class="sl-section">
      <div class="sl-chips" role="tablist">
        <button type="button" role="tab" class="sl-chip">全部资料 (${seed.library.length})</button>
        <button type="button" role="tab" class="sl-chip">密码保险箱 (${seed.vault.length})</button>
        <button type="button" role="tab" class="sl-chip">动态步骤 (${seed.dynamicSteps.length})</button>
        <button type="button" role="tab" class="sl-chip">用量账单 (${seed.usageRows.length})</button>
      </div>
    </header>

    <section class="bf-vsp" data-testid="settings-vault-pane">
      <div class="bf-vsp-head">
        <p class="bf-vsp-sub">本机加密保存，永不暴露明文；批准后 30 分钟内免重申</p>
        <button type="button" class="bf-st-pri">+ 新增凭据</button>
      </div>
      <div class="bf-st-card">
        <div class="bf-vsp-toolbar">
          <input type="search" class="bf-st-in bf-st-grow" placeholder="搜索站点、账号或备注…" />
          <span class="bf-vsp-pill">${seed.vault.length} 条</span>
          <button type="button" class="bf-st-sec bf-vsp-btn-sm">刷新</button>
        </div>
        <div class="bf-vsp-table-wrap">
          <table class="bf-vsp-table">
            <thead>
              <tr><th>站点</th><th>账号与编号</th><th>密文</th><th>来源</th><th>操作</th></tr>
            </thead>
            <tbody>${vaultRowsHtml}</tbody>
          </table>
        </div>
      </div>
    </section>

    <section class="sl-section" data-testid="seeded-library-section">
      <h2>资料库 (${seed.library.length})</h2>
      <div class="sl-grid">${libraryRowsHtml}</div>
    </section>

    <section class="sl-section" data-testid="seeded-dynamic-section">
      <h2>动态步骤 (${seed.dynamicSteps.length})</h2>
      <div class="sl-grid">${dynRowsHtml}</div>
    </section>

    <section class="sl-section" data-testid="seeded-usage-section">
      <h2>用量账单 (${seed.usageRows.length})</h2>
      <div class="sl-grid">${usageRowsHtml}</div>
    </section>
  </main>
</body>
</html>`;
}

const SYNTHETIC_NEGATIVE_FIXTURES = {
  '/neg-hscroll': `<!doctype html><html><body style="margin:0;padding:12px;font-family:sans-serif">
    <div data-testid="neg-hscroll-box" style="width:180px;overflow:hidden;border:1px solid #ccc">
      <div style="width:420px;height:28px">unbroken_overflowing_horizontal_content_exceeding_container_width</div>
    </div>
  </body></html>`,
  '/neg-crushed-chip': `<!doctype html><html><body style="margin:0;padding:12px;font-family:sans-serif">
    <div style="display:flex;flex-direction:column;height:40px;overflow:hidden">
      <button data-testid="neg-crushed-filter-chip" class="filter-chip" style="height:14px;min-height:0;padding:0 8px;font-size:10px;line-height:1">全部资料</button>
      <div style="height:300px;flex-shrink:0">tall body</div>
    </div>
  </body></html>`,
  '/neg-sibling-overlap': `<!doctype html><html><body style="margin:0;padding:12px;font-family:sans-serif">
    <div style="position:relative;height:80px">
      <button data-testid="neg-ov-a" style="position:absolute;left:12px;top:12px;width:100px;height:32px">操作甲</button>
      <button data-testid="neg-ov-b" style="position:absolute;left:64px;top:16px;width:100px;height:32px">操作乙</button>
    </div>
  </body></html>`,
  '/neg-cjk-vertical': `<!doctype html><html><body style="margin:0;padding:12px;font-family:sans-serif;font-size:14px">
    <button data-testid="neg-cjk-crushed" style="width:20px;min-height:32px;padding:2px;font-size:14px;line-height:1.25;word-break:break-all">定时任务管理中心</button>
  </body></html>`,
};

async function launchChrome(chromeUserDir, initialUrl) {
  const chromeBin = resolveChromeBinary();
  const cdpPort = await getFreePort();
  const args = [
    '--headless=new',
    '--no-first-run',
    '--no-default-browser-check',
    '--disable-gpu',
    '--disable-background-networking',
    '--disable-component-update',
    '--disable-sync',
    `--remote-debugging-port=${cdpPort}`,
    `--user-data-dir=${chromeUserDir}`,
    '--window-size=1440,900',
    initialUrl,
  ];
  const proc = spawn(chromeBin, args, { stdio: ['ignore', 'pipe', 'pipe'] });
  const target = await waitForCdpPageTarget(cdpPort, 25_000);
  const cdp = new CdpClient(target.webSocketDebuggerUrl);
  await cdp.connect(15_000);
  await cdp.send('Page.enable');
  await cdp.send('Runtime.enable');
  return {
    proc,
    cdp,
    async close() {
      try {
        await cdp.close();
      } catch (err) {
        process.stderr.write(`[verify_ui_shift_left_gates] cdp close note: ${err?.message || err}\n`);
      }
      if (!proc.killed) {
        proc.kill('SIGTERM');
        await new Promise((resolve) => {
          const timer = setTimeout(() => {
            proc.kill('SIGKILL');
            resolve();
          }, 3000);
          proc.once('exit', () => {
            clearTimeout(timer);
            resolve();
          });
        });
      }
    },
  };
}

async function setViewport(cdp, vp) {
  await cdp.send('Emulation.setDeviceMetricsOverride', {
    width: vp.width,
    height: vp.height,
    deviceScaleFactor: vp.mobile ? 2 : 1,
    mobile: vp.mobile,
  });
  await sleep(180);
}

/**
 * Pure-Node PNG decoder + luminance variance check (zero external dependencies).
 * Supports standard 8-bit RGB (colorType=2) and RGBA (colorType=6) Chrome screenshot PNGs.
 */
export function analyzePngNonBlank(pngPath) {
  const buf = fs.readFileSync(pngPath);
  const pngSig = Buffer.from([137, 80, 78, 71, 13, 10, 26, 10]);
  assert.ok(buf.length > 33 && buf.subarray(0, 8).equals(pngSig), `Invalid PNG signature: ${pngPath}`);

  let width = 0;
  let height = 0;
  let bitDepth = 0;
  let colorType = 0;
  const idatParts = [];

  let offset = 8;
  while (offset + 8 <= buf.length) {
    const len = buf.readUInt32BE(offset);
    const type = buf.subarray(offset + 4, offset + 8).toString('ascii');
    const dataStart = offset + 8;
    const dataEnd = dataStart + len;
    if (dataEnd > buf.length) break;
    if (type === 'IHDR') {
      width = buf.readUInt32BE(dataStart);
      height = buf.readUInt32BE(dataStart + 4);
      bitDepth = buf[dataStart + 8];
      colorType = buf[dataStart + 9];
    } else if (type === 'IDAT') {
      idatParts.push(buf.subarray(dataStart, dataEnd));
    } else if (type === 'IEND') {
      break;
    }
    offset = dataEnd + 4;
  }

  assert.ok(width > 0 && height > 0, `Invalid PNG dimensions in ${pngPath}`);
  assert.equal(bitDepth, 8, `Unsupported PNG bitDepth=${bitDepth}`);
  const bpp = colorType === 6 ? 4 : colorType === 2 ? 3 : 0;
  assert.ok(bpp === 3 || bpp === 4, `Unsupported PNG colorType=${colorType}`);

  const raw = zlib.inflateSync(Buffer.concat(idatParts));
  const stride = width * bpp;
  const recon = Buffer.alloc(height * stride);

  const paeth = (a, b, c) => {
    const p = a + b - c;
    const pa = Math.abs(p - a);
    const pb = Math.abs(p - b);
    const pc = Math.abs(p - c);
    return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
  };

  for (let y = 0; y < height; y += 1) {
    const srcOff = y * (stride + 1);
    const filter = raw[srcOff];
    const dstOff = y * stride;
    for (let x = 0; x < stride; x += 1) {
      const val = raw[srcOff + 1 + x];
      const left = x >= bpp ? recon[dstOff + x - bpp] : 0;
      const up = y > 0 ? recon[dstOff - stride + x] : 0;
      const upLeft = y > 0 && x >= bpp ? recon[dstOff - stride + x - bpp] : 0;
      let out = val;
      if (filter === 1) out = (val + left) & 0xff;
      else if (filter === 2) out = (val + up) & 0xff;
      else if (filter === 3) out = (val + ((left + up) >> 1)) & 0xff;
      else if (filter === 4) out = (val + paeth(left, up, upLeft)) & 0xff;
      recon[dstOff + x] = out;
    }
  }

  const bgR = recon[0];
  const bgG = recon[1];
  const bgB = recon[2];
  const stepX = Math.max(1, Math.floor(width / 320));
  const stepY = Math.max(1, Math.floor(height / 200));

  let count = 0;
  let sum = 0;
  let sumSq = 0;
  let minLum = 255;
  let maxLum = 0;
  let nonBgCount = 0;

  for (let y = 0; y < height; y += stepY) {
    const rowOff = y * stride;
    for (let x = 0; x < width; x += stepX) {
      const pOff = rowOff + x * bpp;
      const r = recon[pOff];
      const g = recon[pOff + 1];
      const b = recon[pOff + 2];
      const lum = 0.2126 * r + 0.7152 * g + 0.0722 * b;
      sum += lum;
      sumSq += lum * lum;
      if (lum < minLum) minLum = lum;
      if (lum > maxLum) maxLum = lum;
      if (Math.abs(r - bgR) + Math.abs(g - bgG) + Math.abs(b - bgB) >= 15) {
        nonBgCount += 1;
      }
      count += 1;
    }
  }

  const mean = sum / Math.max(1, count);
  const variance = Math.max(0, sumSq / Math.max(1, count) - mean * mean);
  const stdDev = Math.sqrt(variance);
  const dynamicRange = maxLum - minLum;
  const nonBgRatio = nonBgCount / Math.max(1, count);
  const nonBlank = variance >= 0.5 && dynamicRange >= 16 && nonBgRatio >= 0.001;

  return {
    width,
    height,
    sampledPixels: count,
    meanLuminance: Math.round(mean * 100) / 100,
    luminanceVariance: Math.round(variance * 100) / 100,
    luminanceStdDev: Math.round(stdDev * 100) / 100,
    dynamicRange: Math.round(dynamicRange * 100) / 100,
    nonBgRatio: Math.round(nonBgRatio * 10000) / 10000,
    nonBlank,
  };
}

async function runSelfTest(outBaseDir) {
  const seed = buildOverflowStressSeed();
  assertOverflowSeedInvariants(seed);
  const positiveHtml = buildPositiveSeededHtml(seed);

  const tmpDir = fs.mkdtempSync(path.join(outBaseDir, 'selftest_'));
  const port = await getFreePort();
  const srv = http.createServer((req, res) => {
    const reqPath = (req.url || '/positive').split('?')[0];
    const html = reqPath === '/positive' ? positiveHtml : SYNTHETIC_NEGATIVE_FIXTURES[reqPath];
    if (!html) {
      res.writeHead(404, { 'Content-Type': 'text/plain' });
      res.end('Not found');
      return;
    }
    res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8' });
    res.end(html);
  });
  await new Promise((resolve) => srv.listen(port, '127.0.0.1', resolve));

  let chrome = null;
  try {
    chrome = await launchChrome(path.join(tmpDir, 'chrome_prof'), `http://127.0.0.1:${port}/positive`);
    await sleep(300);

    const positiveResults = [];
    for (const vp of FOUR_VIEWPORTS) {
      await setViewport(chrome.cdp, vp);
      const audit = await chrome.cdp.evalReadOnly(IN_PAGE_SHIFT_LEFT_AUDIT_EXPR);
      const totalFindings =
        audit.horizontal_overflow.length +
        audit.crushed_interactive.length +
        audit.sibling_overlap.length +
        audit.cjk_vertical_wrap.length;
      assert.equal(
        totalFindings,
        0,
        `Positive seeded fixture MUST have 0 findings at ${vp.name}, got: ${JSON.stringify(audit)}`
      );
      assert.ok(
        audit.overflowHeightRatio >= 3.0,
        `Positive seeded fixture MUST be >=3x viewport height at ${vp.name}, got ratio=${audit.overflowHeightRatio}`
      );
      positiveResults.push({
        viewport: vp.name,
        ok: true,
        scrollHeight: audit.scrollHeight,
        overflowHeightRatio: audit.overflowHeightRatio,
        controlsChecked: audit.stats.controlsChecked,
      });
    }

    // Run 4 synthetic negative proofs at phone 360x800
    await setViewport(chrome.cdp, FOUR_VIEWPORTS[3]);
    const negCases = [
      { route: '/neg-hscroll', key: 'horizontal_overflow', desc: 'horizontal overflow' },
      { route: '/neg-crushed-chip', key: 'crushed_interactive', desc: '<24px crushed filter chip' },
      { route: '/neg-sibling-overlap', key: 'sibling_overlap', desc: 'sibling button overlap' },
      { route: '/neg-cjk-vertical', key: 'cjk_vertical_wrap', desc: '1-char CJK vertical wrap' },
    ];
    const negativeResults = [];
    for (const nc of negCases) {
      await chrome.cdp.send('Page.navigate', { url: `http://127.0.0.1:${port}${nc.route}` });
      await sleep(280);
      const audit = await chrome.cdp.evalReadOnly(IN_PAGE_SHIFT_LEFT_AUDIT_EXPR);
      const caught = Array.isArray(audit[nc.key]) ? audit[nc.key].length : 0;
      assert.ok(
        caught >= 1,
        `Negative fixture ${nc.route} (${nc.desc}) MUST be caught in ${nc.key}, got: ${JSON.stringify(audit)}`
      );
      negativeResults.push({ route: nc.route, key: nc.key, caught });
    }

    const receipt = {
      gate: 'UI_SHIFT_LEFT_GATES_3B_3C_SELFTEST',
      overall: 'PASS',
      seedSummary: seed.summary,
      positiveViewports: positiveResults,
      negativeProofs: negativeResults,
    };
    console.log(
      `[verify_ui_shift_left_gates] SELF-TEST PASS (seed=${seed.library.length}/${seed.vault.length}/${seed.dynamicSteps.length}/${seed.usageRows.length}, viewports=4/4 >=3xH, negatives=4/4 caught)`
    );
    return receipt;
  } finally {
    if (chrome) await chrome.close();
    await new Promise((resolve) => srv.close(() => resolve()));
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
}

function startStaticDistServer(distDir) {
  const distRoot = path.resolve(distDir);
  return new Promise((resolve, reject) => {
    const server = http.createServer((req, res) => {
      const pathname = (req.url || '/').split('?')[0];
      const rel = pathname === '/' ? '/index.html' : pathname;
      const safePath = path.resolve(path.join(distRoot, rel));
      if ((safePath !== distRoot && !safePath.startsWith(distRoot + path.sep)) || !fs.existsSync(safePath) || fs.statSync(safePath).isDirectory()) {
        res.writeHead(404, { 'Content-Type': 'text/plain' });
        res.end('Not found');
        return;
      }
      const ext = path.extname(safePath).toLowerCase();
      res.writeHead(200, { 'Content-Type': MIME_MAP[ext] || 'application/octet-stream' });
      fs.createReadStream(safePath).pipe(res);
    });
    server.once('error', reject);
    server.listen(0, '127.0.0.1', () => {
      const addr = server.address();
      resolve({
        port: addr.port,
        close: () => new Promise((done) => server.close(() => done())),
      });
    });
  });
}

async function runFirstFrameGate(opts, outBaseDir) {
  const trigger = shouldRunFirstFrameGate(opts.changedFiles);
  if (!trigger.run) {
    console.log(
      `[verify_ui_shift_left_gates] GATE-3D SKIPPED (${trigger.reason}; 0 Chromium overhead)`
    );
    return {
      gate: 'UI_SHIFT_LEFT_GATE_3D_FIRST_FRAME',
      overall: 'SKIPPED',
      reason: trigger.reason,
      captures: [],
    };
  }

  const indexHtml = path.join(opts.distDir, 'index.html');
  if (!fs.existsSync(indexHtml)) {
    throw new Error(`Gate 3d: dist index.html not found at ${indexHtml}`);
  }

  const pngDir = opts.pngDir || path.join(outBaseDir, 'first_frame_pngs');
  fs.mkdirSync(pngDir, { recursive: true });
  const tmpDir = fs.mkdtempSync(path.join(outBaseDir, 'first_frame_prof_'));
  const server = await startStaticDistServer(opts.distDir);

  let chrome = null;
  try {
    const baseUrl = `http://127.0.0.1:${server.port}/`;
    chrome = await launchChrome(path.join(tmpDir, 'chrome_prof'), 'about:blank');
    await setViewport(chrome.cdp, { width: 1280, height: 800, mobile: false });

    const captures = [];
    for (const theme of ['light', 'dark']) {
      await chrome.cdp.send('Emulation.setEmulatedMedia', {
        features: [{ name: 'prefers-color-scheme', value: theme }],
      });
      const scriptHandle = await chrome.cdp.send('Page.addScriptToEvaluateOnNewDocument', {
        source: `try {
          localStorage.setItem('bf.prefs.theme', ${JSON.stringify(JSON.stringify(theme))});
          document.documentElement.setAttribute('data-theme', ${JSON.stringify(theme)});
        } catch (err) { void err; }`,
      });
      await chrome.cdp.send('Page.navigate', { url: 'about:blank' });
      await sleep(120);

      const t0 = Date.now();
      const navPromise = chrome.cdp.send('Page.navigate', { url: baseUrl });
      for (const targetMs of FIRST_FRAME_CAPTURE_MS) {
        const waitMs = Math.max(0, targetMs - (Date.now() - t0));
        if (waitMs > 0) await sleep(waitMs);
        const pngPath = path.join(pngDir, `first_frame_${theme}_${targetMs}ms.png`);
        await chrome.cdp.captureScreenshotPng(pngPath);
        const metrics = analyzePngNonBlank(pngPath);
        const sha = sha256File(pngPath).slice(0, 12);
        assert.equal(
          metrics.nonBlank,
          true,
          `Gate 3d FAIL: blank frame detected for ${theme} @ ${targetMs}ms: ${JSON.stringify(metrics)}`
        );
        if (theme === 'light') {
          assert.ok(
            metrics.meanLuminance > 150,
            `Gate 3d FAIL: light frame too dark @ ${targetMs}ms (meanLum=${metrics.meanLuminance})`
          );
        } else {
          assert.ok(
            metrics.meanLuminance < 105,
            `Gate 3d FAIL: dark frame too bright @ ${targetMs}ms (meanLum=${metrics.meanLuminance})`
          );
        }
        captures.push({
          theme,
          targetMs,
          elapsedMs: Date.now() - t0,
          pngPath,
          sha256: sha,
          ...metrics,
        });
      }
      await navPromise;
      if (scriptHandle?.identifier) {
        await chrome.cdp.send('Page.removeScriptToEvaluateOnNewDocument', {
          identifier: scriptHandle.identifier,
        });
      }
    }

    const receipt = {
      gate: 'UI_SHIFT_LEFT_GATE_3D_FIRST_FRAME',
      overall: 'PASS',
      distDir: opts.distDir,
      pngDir,
      trigger,
      captures,
    };
    console.log(
      `[verify_ui_shift_left_gates] GATE-3D FIRST-FRAME PASS (6/6 Light+Dark @ 100/500/1200ms non-blank, pngDir=${pngDir})`
    );
    return receipt;
  } finally {
    if (chrome) await chrome.close();
    await server.close();
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
}

async function main() {
  const opts = parseArgs(process.argv.slice(2));
  fs.mkdirSync(DEFAULT_OUT_DIR, { recursive: true });
  const results = {};

  if (opts.selfTest) {
    results.selfTest = await runSelfTest(DEFAULT_OUT_DIR);
  }
  if (opts.firstFrame) {
    results.firstFrame = await runFirstFrameGate(opts, DEFAULT_OUT_DIR);
  }

  const outReceipt = {
    schema_version: 1,
    overall: 'PASS',
    ...results,
  };
  if (opts.outJson) {
    fs.mkdirSync(path.dirname(opts.outJson), { recursive: true });
    fs.writeFileSync(opts.outJson, `${JSON.stringify(outReceipt, null, 2)}\n`, 'utf8');
  }
}

if (process.argv[1] && path.resolve(process.argv[1]) === __filename) {
  main().catch((err) => {
    console.error(`[verify_ui_shift_left_gates] FAIL: ${err instanceof Error ? err.stack || err.message : String(err)}`);
    process.exit(1);
  });
}
