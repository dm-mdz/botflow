#!/usr/bin/env node
/**
 * BF-816 Permanent Chrome CDP Layout-Overlap, Text-Collapse & Horizontal-Overflow Gate.
 *
 * Audits built `packages/ui/dist` against an isolated non-RC `botflow-core` across 3 viewports:
 *   1. Wide desktop/tablet (`1366x1024`, right workbench open)
 *   2. Phone portrait (`390x844`, CompactShell tabs)
 *   3. Phone landscape (`844x390`)
 *
 * Enforces 3 mechanical layout invariants on every audited view:
 *   (a) ZERO sibling interactive control rect overlaps (> 2px in both width & height)
 *   (b) ZERO unexpected horizontal scroll overflow (`scrollWidth > clientWidth + 2px`
 *       on non-intentionally-horizontally-scrollable containers)
 *   (c) ZERO crushed vertical 1-char-per-line Chinese/multi-char text wraps
 *       (`rect.height > fontSize * 3.0 && rect.width < fontSize * 2.5`)
 *
 * Modes:
 *   --self-test           Run deterministic Chrome CDP synthetic positive + 3 negative tests
 *   --core-bin <path>     Run live audit against built `packages/ui/dist` + isolated non-RC core
 *   --dist-dir <path>     Override built UI dist directory (default: packages/ui/dist)
 *   --out <json>          Write structured JSON receipt
 *   --png-dir <dir>       Save per-view viewport PNG screenshots
 */
import assert from 'node:assert/strict';
import crypto from 'node:crypto';
import fs from 'node:fs';
import http from 'node:http';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { spawn } from 'node:child_process';
import { fileURLToPath, pathToFileURL } from 'node:url';

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const REPO_ROOT = path.resolve(__dirname, '../..');
const DEFAULT_DIST_DIR = path.join(REPO_ROOT, 'packages/ui/dist');
const CHROME_BIN =
  process.env.BOTFLOW_CHROME_BIN ||
  '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome';

const { CdpClient, sleep, waitForCdpPageTarget } = await import(
  pathToFileURL(path.join(REPO_ROOT, 'test/e2e_golden/cdp_client.mjs')).href
);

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

function parseArgs(argv) {
  const opts = {
    selfTest: false,
    coreBin: (process.env.BOTFLOW_CORE_BIN || '').trim(),
    distDir: DEFAULT_DIST_DIR,
    outJson: '',
    pngDir: '',
  };
  for (let i = 0; i < argv.length; i += 1) {
    const arg = argv[i];
    if (arg === '--self-test') {
      opts.selfTest = true;
    } else if (arg === '--core-bin' && argv[i + 1]) {
      opts.coreBin = path.resolve(argv[i + 1]);
      i += 1;
    } else if (arg === '--dist-dir' && argv[i + 1]) {
      opts.distDir = path.resolve(argv[i + 1]);
      i += 1;
    } else if ((arg === '--out' || arg === '--json-out') && argv[i + 1]) {
      opts.outJson = path.resolve(argv[i + 1]);
      i += 1;
    } else if (arg === '--png-dir' && argv[i + 1]) {
      opts.pngDir = path.resolve(argv[i + 1]);
      i += 1;
    }
  }
  return opts;
}

function sha256File(filePath) {
  return crypto.createHash('sha256').update(fs.readFileSync(filePath)).digest('hex');
}

function resolveNonRcCoreBinary(rawPath) {
  if (!rawPath || !fs.existsSync(rawPath)) {
    throw new Error('BOTFLOW_CORE_BIN / --core-bin must point to an existing approved non-RC botflow-core binary');
  }
  const resolved = fs.realpathSync(rawPath);
  if (resolved.includes('bf_p2_s5b_pkgs')) {
    throw new Error(`E4 VIOLATION: must NOT reuse frozen RC core directory: ${resolved}`);
  }
  return resolved;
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

/**
 * In-page DOM layout auditor executed inside real Chromium via Runtime.evaluate.
 * Returns `{ sibling_overlap, horizontal_overflow, text_collapse, stats }`.
 */
const IN_PAGE_LAYOUT_AUDIT_EXPR = `(() => {
  const vw = window.innerWidth;
  const vh = window.innerHeight;
  const isVisible = (el) => {
    if (!el || !el.isConnected) return false;
    let cur = el;
    while (cur && cur !== document.documentElement) {
      if (cur.hasAttribute && (cur.hasAttribute('inert') || cur.getAttribute('aria-hidden') === 'true')) {
        return false;
      }
      if (cur.tagName === 'DETAILS' && !cur.open) {
        const sum = el.closest && el.closest('summary');
        if (!sum || sum.parentElement !== cur) return false;
      }
      const ccs = window.getComputedStyle(cur);
      if (
        !ccs ||
        ccs.display === 'none' ||
        ccs.visibility === 'hidden' ||
        Number(ccs.opacity) === 0 ||
        ccs.contentVisibility === 'hidden'
      ) {
        return false;
      }
      cur = cur.parentElement;
    }
    const r = el.getBoundingClientRect();
    if (r.width <= 0.5 || r.height <= 0.5) return false;
    if (r.bottom < 0 || r.right < 0 || r.top > vh || r.left > vw) return false;
    return true;
  };
  const clipRectByAncestors = (el) => {
    let r = el.getBoundingClientRect();
    let left = Math.max(0, r.left);
    let top = Math.max(0, r.top);
    let right = Math.min(vw, r.right);
    let bottom = Math.min(vh, r.bottom);
    let p = el.parentElement;
    while (p && p !== document.documentElement) {
      const pcs = window.getComputedStyle(p);
      if (pcs && /(hidden|clip|scroll|auto)/.test(pcs.overflowX + ' ' + pcs.overflowY)) {
        const pr = p.getBoundingClientRect();
        left = Math.max(left, pr.left);
        top = Math.max(top, pr.top);
        right = Math.min(right, pr.right);
        bottom = Math.min(bottom, pr.bottom);
      }
      p = p.parentElement;
    }
    return { left, top, right, bottom, width: Math.max(0, right - left), height: Math.max(0, bottom - top) };
  };
  const labelOf = (el) => {
    const tid = el.getAttribute && el.getAttribute('data-testid');
    const tag = (el.tagName || '').toLowerCase();
    const cls = typeof el.className === 'string' ? el.className.trim().split(/\\s+/).slice(0, 2).join('.') : '';
    const txt = (el.textContent || '').replace(/\\s+/g, ' ').trim().slice(0, 32);
    return (tid ? '[data-testid="' + tid + '"]' : (tag + (cls ? '.' + cls : ''))) + (txt ? ' "' + txt + '"' : '');
  };

  // (a) Sibling / peer interactive control overlaps (>2px in both axes)
  const ctrlSel = 'button, input:not([type="hidden"]), select, a[href], [role="button"], [role="tab"], [class*="badge"], [class*="pill"]';
  const rawCtrls = Array.from(document.querySelectorAll(ctrlSel));
  const ctrls = [];
  for (const el of rawCtrls) {
    if (!isVisible(el)) continue;
    const clipped = clipRectByAncestors(el);
    if (clipped.width <= 2 || clipped.height <= 2) continue;
    ctrls.push({ el, rect: clipped });
  }
  const siblingOverlap = [];
  for (let i = 0; i < ctrls.length; i += 1) {
    const a = ctrls[i];
    for (let j = i + 1; j < ctrls.length; j += 1) {
      const b = ctrls[j];
      if (a.el.contains(b.el) || b.el.contains(a.el)) continue;
      // Only compare controls sharing the same top-level modal/popover layer
      const layerSel = '[role="dialog"], [role="menu"], .bf-modal-backdrop, .bf-modal, .bf-pm, [data-modal="true"]';
      const aModal = a.el.closest(layerSel);
      const bModal = b.el.closest(layerSel);
      if (aModal !== bModal) continue;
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

  // (b) Unexpected horizontal scroll overflow on non-intentionally-scrollable containers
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
  const containerSel = 'section, main, aside, header, nav, form, article, div, ul';
  for (const el of document.querySelectorAll(containerSel)) {
    if (!isVisible(el)) continue;
    if (el.clientWidth <= 0) continue;
    const cs = window.getComputedStyle(el);
    if (!cs) continue;
    if (cs.overflowX === 'auto' || cs.overflowX === 'scroll') continue;
    if (cs.textOverflow === 'ellipsis' && cs.overflowX === 'hidden') continue;
    if (el.hasAttribute('data-allow-hscroll') || el.closest('pre, code, .xterm, [data-allow-hscroll]')) continue;
    const delta = el.scrollWidth - el.clientWidth;
    if (delta > 2) {
      // If overflowX is visible, ignore scrollWidth inflated solely by hidden/positioned tooltips or popovers
      if (cs.overflowX === 'visible') {
        const er = el.getBoundingClientRect();
        let hasVisibleInFlowOverflow = false;
        for (const ch of el.children) {
          if (!isVisible(ch)) continue;
          const chCs = window.getComputedStyle(ch);
          if (chCs && (chCs.position === 'absolute' || chCs.position === 'fixed')) continue;
          const chr = ch.getBoundingClientRect();
          if (chr.right > er.right + 2 || chr.left < er.left - 2) {
            hasVisibleInFlowOverflow = true;
            break;
          }
        }
        if (!hasVisibleInFlowOverflow) continue;
      }
      // Only report visible non-scrollable offending containers
      const clipped = clipRectByAncestors(el);
      if (clipped.width <= 4 || clipped.height <= 4) continue;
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

  // (c) Crushed vertical 1-char-per-line Chinese / multi-char text wraps
  const textCollapse = [];
  const textSel = 'button, label, h1, h2, h3, h4, span, p, a, th, dt';
  for (const el of document.querySelectorAll(textSel)) {
    if (!isVisible(el)) continue;
    // Skip container spans that wrap complex child blocks
    if (el.children.length > 1) continue;
    const text = (el.textContent || '').replace(/\\s+/g, '').trim();
    if (text.length < 2) continue;
    const cs = window.getComputedStyle(el);
    if (!cs || cs.writingMode.startsWith('vertical')) continue;
    const fontSize = parseFloat(cs.fontSize) || 14;
    const r = el.getBoundingClientRect();
    if (r.height > fontSize * 3.0 && r.width < fontSize * 2.5) {
      textCollapse.push({
        element: labelOf(el),
        text: text.slice(0, 24),
        width: Math.round(r.width * 10) / 10,
        height: Math.round(r.height * 10) / 10,
        fontSize: Math.round(fontSize * 10) / 10,
      });
      if (textCollapse.length >= 25) break;
    }
  }

  return {
    viewport: { width: vw, height: vh },
    stats: { controlsChecked: ctrls.length },
    sibling_overlap: siblingOverlap,
    horizontal_overflow: horizontalOverflow,
    text_collapse: textCollapse,
  };
})()`;

async function launchChrome(chromeUserDir, initialUrl) {
  if (!fs.existsSync(CHROME_BIN)) {
    throw new Error(`Chrome binary not found at ${CHROME_BIN}`);
  }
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
    '--window-size=1366,1024',
    initialUrl,
  ];
  const proc = spawn(CHROME_BIN, args, { stdio: ['ignore', 'pipe', 'pipe'] });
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
        process.stderr.write(`[verify_t4_layout_overlap_cdp] cdp close note: ${err?.message || err}\n`);
      }
      if (!proc.killed) {
        proc.kill('SIGTERM');
        await new Promise((resolve) => {
          const t = setTimeout(() => {
            proc.kill('SIGKILL');
            resolve();
          }, 3000);
          proc.once('exit', () => {
            clearTimeout(t);
            resolve();
          });
        });
      }
    },
  };
}

async function setViewport(cdp, width, height, mobile = false) {
  await cdp.send('Emulation.setDeviceMetricsOverride', {
    width,
    height,
    deviceScaleFactor: 2,
    mobile,
  });
  await sleep(350);
}

async function runAuditAtCurrentView(cdp, viewId, viewportName, pngDir) {
  await sleep(250);
  const audit = await cdp.evalReadOnly(IN_PAGE_LAYOUT_AUDIT_EXPR);
  let pngPath = null;
  let pngSha = null;
  if (pngDir) {
    fs.mkdirSync(pngDir, { recursive: true });
    const safeName = `${viewportName}_${viewId}`.replace(/[^a-zA-Z0-9_-]/g, '_');
    pngPath = path.join(pngDir, `${safeName}.png`);
    await cdp.captureScreenshotPng(pngPath);
    pngSha = sha256File(pngPath).slice(0, 12);
  }
  const findingCount =
    audit.sibling_overlap.length +
    audit.horizontal_overflow.length +
    audit.text_collapse.length;
  return {
    viewport: viewportName,
    view: viewId,
    ok: findingCount === 0,
    finding_count: findingCount,
    png_path: pngPath,
    png_sha256: pngSha,
    ...audit,
  };
}

/**
 * Deterministic synthetic Chrome CDP self-test proving:
 *   1. Clean page -> PASS (0 findings)
 *   2. Intentionally scrollable container (`overflow-x: auto`) -> PASS (0 false positives)
 *   3. Overlapping sibling buttons (>2px) -> FAIL (`sibling_overlap`)
 *   4. Horizontal overflow on non-scrollable box -> FAIL (`horizontal_overflow`)
 *   5. Crushed vertical 1-char-per-line Chinese label -> FAIL (`text_collapse`)
 */
async function runSelfTest() {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'bf_t4_layout_selftest_'));
  const fixtures = {
    '/clean': `<!doctype html><html><body style="margin:0;padding:12px;font-family:sans-serif">
      <div style="display:flex;gap:12px">
        <button data-testid="btn-a" style="padding:6px 12px">保存设置</button>
        <button data-testid="btn-b" style="padding:6px 12px">取消</button>
      </div>
      <div data-testid="allowed-scroll" style="width:120px;overflow-x:auto;white-space:nowrap;margin-top:12px">
        <span>这是一个允许横向滚动的长标签条容器</span>
      </div>
      <div style="position:relative;display:inline-flex;width:24px;height:24px;margin-top:12px">
        <button data-testid="tip-trigger" style="width:24px;height:24px">?</button>
        <div style="position:absolute;left:0;top:28px;width:220px;opacity:0;visibility:hidden;pointer-events:none">hidden tooltip</div>
      </div>
      <div style="position:absolute;inset:0;content-visibility:hidden;pointer-events:none;z-index:-1">
        <button data-testid="inactive-keepalive-btn" style="position:absolute;left:12px;top:12px;width:120px;height:36px">后台保活按钮</button>
      </div>
      <details style="margin-top:8px">
        <summary>折叠项</summary>
        <input type="checkbox" style="position:relative;top:-20px" />
      </details>
    </body></html>`,
    '/neg-overlap': `<!doctype html><html><body style="margin:0;padding:12px">
      <div style="position:relative;height:60px">
        <button data-testid="ov-1" style="position:absolute;left:10px;top:10px;width:90px;height:32px">操作一</button>
        <button data-testid="ov-2" style="position:absolute;left:60px;top:14px;width:90px;height:32px">操作二</button>
      </div>
    </body></html>`,
    '/neg-overflow': `<!doctype html><html><body style="margin:0;padding:12px">
      <div data-testid="bad-box" style="width:120px;overflow:hidden;border:1px solid #ccc">
        <div style="width:280px;height:24px">overflowing-child</div>
      </div>
    </body></html>`,
    '/neg-collapse': `<!doctype html><html><body style="margin:0;padding:12px;font-size:14px">
      <button data-testid="crushed-cn" style="width:24px;padding:2px;font-size:14px;line-height:1.2;word-break:break-all">定时任务管理中心</button>
    </body></html>`,
  };
  const port = await getFreePort();
  const srv = http.createServer((req, res) => {
    const html = fixtures[req.url || '/clean'] || fixtures['/clean'];
    res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8' });
    res.end(html);
  });
  await new Promise((resolve) => srv.listen(port, '127.0.0.1', resolve));

  let chrome = null;
  try {
    chrome = await launchChrome(path.join(tmpDir, 'chrome_prof'), `http://127.0.0.1:${port}/clean`);
    await setViewport(chrome.cdp, 390, 844, true);

    const navigateAndAudit = async (route, label) => {
      await chrome.cdp.send('Page.navigate', { url: `http://127.0.0.1:${port}${route}` });
      await sleep(350);
      return runAuditAtCurrentView(chrome.cdp, label, 'selftest', '');
    };

    const rClean = await navigateAndAudit('/clean', 'clean');
    assert.equal(rClean.ok, true, `Clean synthetic page must pass, got: ${JSON.stringify(rClean)}`);

    const rOverlap = await navigateAndAudit('/neg-overlap', 'neg_overlap');
    assert.ok(rOverlap.sibling_overlap.length >= 1, 'Synthetic sibling overlap MUST fail');

    const rOverflow = await navigateAndAudit('/neg-overflow', 'neg_overflow');
    assert.ok(rOverflow.horizontal_overflow.length >= 1, 'Synthetic horizontal overflow MUST fail');

    const rCollapse = await navigateAndAudit('/neg-collapse', 'neg_collapse');
    assert.ok(rCollapse.text_collapse.length >= 1, 'Synthetic crushed vertical Chinese text MUST fail');

    console.log(
      '[verify_t4_layout_overlap_cdp] SELF-TEST PASS (clean+allowed-hscroll+keepalive-hidden+hidden-tooltip+closed-details + neg-overlap + neg-overflow + neg-text-collapse 7/7)'
    );
    return 0;
  } finally {
    if (chrome) await chrome.close();
    await new Promise((resolve) => srv.close(() => resolve()));
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
}

async function startIsolatedCore(coreBin, workDir) {
  const wsPort = await getFreePort();
  const httpPort = await getFreePort();
  const token = crypto.randomBytes(16).toString('hex');
  const dataDir = path.join(workDir, 'core_data');
  fs.mkdirSync(dataDir, { recursive: true });
  const ipcSock = path.join(workDir, 'bf_layout.sock');
  const logPath = path.join(workDir, 'core.log');
  const logFd = fs.openSync(logPath, 'w');

  const proc = spawn(
    coreBin,
    [
      '--headless',
      '--no-boot-probe',
      '--data-dir',
      dataDir,
      '--host',
      '127.0.0.1',
      '--port',
      String(wsPort),
      '--http-port',
      String(httpPort),
      '--ipc',
      ipcSock,
      '--auth-token-env',
      'BOTFLOW_LAYOUT_GATE_TOK',
    ],
    {
      env: {
        ...process.env,
        BOTFLOW_LAYOUT_GATE_TOK: token,
        BOTFLOW_NO_NMH_POINTER: '1',
        BOTFLOW_LAN_PORT: '0',
        BOTFLOW_BIND_LOOPBACK: '1',
        BOTFLOW_E2E_NO_VENDOR_CLI: '1',
      },
      stdio: ['ignore', logFd, logFd],
    }
  );

  const rpc = async (method, linkId, params) => {
    const resp = await fetch(`http://127.0.0.1:${httpPort}/rpc`, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json', Authorization: `Bearer ${token}` },
      body: JSON.stringify({ id: 1, linkId, method, params }),
    });
    return { status: resp.status, json: await resp.json() };
  };

  let ready = false;
  for (let i = 0; i < 60; i += 1) {
    try {
      const r = await rpc('core.ping', 1001, {});
      if (r.status === 200) {
        ready = true;
        break;
      }
    } catch {
      await sleep(150);
    }
  }
  if (!ready) {
    proc.kill('SIGKILL');
    fs.closeSync(logFd);
    throw new Error('Isolated botflow-core failed to become ready');
  }

  // Seed realistic workspace: project + bot + messages so all views render real data
  const projRes = await rpc('proj.create', 5102, { name: 'LayoutAuditProj', work_dir: workDir });
  const projId = projRes.json?.result?.id || projRes.json?.result?.proj_id || 1;
  try {
    await rpc('bot.create', 5202, { proj_id: projId, name: 'LayoutAuditBot', role: 'worker' });
  } catch (err) {
    process.stderr.write(`[verify_t4_layout_overlap_cdp] seed bot note: ${err?.message || err}\n`);
  }

  return {
    httpPort,
    wsPort,
    token,
    logPath,
    async stop() {
      if (!proc.killed) {
        proc.kill('SIGTERM');
        await new Promise((resolve) => {
          const t = setTimeout(() => {
            proc.kill('SIGKILL');
            resolve();
          }, 5000);
          proc.once('exit', () => {
            clearTimeout(t);
            resolve();
          });
        });
      }
      fs.closeSync(logFd);
      const logText = fs.existsSync(logPath) ? fs.readFileSync(logPath, 'utf8') : '';
      return { leakedBytesZero: !/leaked_bytes=[1-9]/i.test(logText) };
    },
  };
}

async function startDistProxy(distDir, coreHttpPort, token) {
  const proxyPort = await getFreePort();
  const server = http.createServer((req, res) => {
    const reqUrl = req.url || '/';
    const pathname = reqUrl.split('?')[0];
    if (pathname.startsWith('/rpc') || pathname.startsWith('/file') || pathname === '/ping') {
      const chunks = [];
      req.on('data', (c) => chunks.push(c));
      req.on('end', () => {
        const bodyBuf = Buffer.concat(chunks);
        const upstream = http.request(
          {
            hostname: '127.0.0.1',
            port: coreHttpPort,
            path: reqUrl,
            method: req.method,
            headers: {
              ...req.headers,
              host: `127.0.0.1:${coreHttpPort}`,
              authorization: req.headers.authorization || `Bearer ${token}`,
            },
          },
          (upRes) => {
            res.writeHead(upRes.statusCode || 502, upRes.headers);
            upRes.pipe(res);
          }
        );
        upstream.on('error', (err) => {
          res.writeHead(502, { 'Content-Type': 'application/json' });
          res.end(JSON.stringify({ ok: false, error: err.message }));
        });
        if (bodyBuf.length > 0) upstream.write(bodyBuf);
        upstream.end();
      });
      return;
    }
    const rel = pathname === '/' ? '/index.html' : pathname;
    const safePath = path.normalize(path.join(distDir, rel));
    if (!safePath.startsWith(distDir) || !fs.existsSync(safePath) || fs.statSync(safePath).isDirectory()) {
      res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8' });
      fs.createReadStream(path.join(distDir, 'index.html')).pipe(res);
      return;
    }
    const ext = path.extname(safePath).toLowerCase();
    res.writeHead(200, { 'Content-Type': MIME_MAP[ext] || 'application/octet-stream' });
    fs.createReadStream(safePath).pipe(res);
  });

  server.on('upgrade', (req, clientSock, head) => {
    const coreSock = net.connect(coreHttpPort, '127.0.0.1', () => {
      const hdrs = [`${req.method} ${req.url} HTTP/1.1`];
      for (let i = 0; i < req.rawHeaders.length; i += 2) {
        const k = req.rawHeaders[i];
        const v = k.toLowerCase() === 'host' ? `127.0.0.1:${coreHttpPort}` : req.rawHeaders[i + 1];
        hdrs.push(`${k}: ${v}`);
      }
      coreSock.write(`${hdrs.join('\r\n')}\r\n\r\n`);
      if (head && head.length > 0) coreSock.write(head);
      clientSock.pipe(coreSock);
      coreSock.pipe(clientSock);
    });
    coreSock.on('error', () => clientSock.destroy());
    clientSock.on('error', () => coreSock.destroy());
  });

  await new Promise((resolve, reject) => {
    server.once('error', reject);
    server.listen(proxyPort, '127.0.0.1', resolve);
  });
  return {
    port: proxyPort,
    close: () => new Promise((resolve) => server.close(() => resolve())),
  };
}

async function tryClickSelector(cdp, selector) {
  const pos = await cdp.locateCenter({ selector });
  if (!pos) return false;
  await cdp.send('Input.dispatchMouseEvent', { type: 'mouseMoved', x: pos.x, y: pos.y, button: 'none', clickCount: 0 });
  await cdp.send('Input.dispatchMouseEvent', { type: 'mousePressed', x: pos.x, y: pos.y, button: 'left', clickCount: 1 });
  await cdp.send('Input.dispatchMouseEvent', { type: 'mouseReleased', x: pos.x, y: pos.y, button: 'left', clickCount: 1 });
  await sleep(300);
  return true;
}

async function runLiveAudit(opts) {
  const coreBin = resolveNonRcCoreBinary(opts.coreBin);
  const indexHtml = path.join(opts.distDir, 'index.html');
  if (!fs.existsSync(indexHtml)) {
    throw new Error(`Built UI dist missing index.html at ${opts.distDir}`);
  }
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'bf_t4_layout_live_'));
  let core = null;
  let proxy = null;
  let chrome = null;
  try {
    core = await startIsolatedCore(coreBin, tmpDir);
    proxy = await startDistProxy(opts.distDir, core.httpPort, core.token);
    const bootUrl = `http://127.0.0.1:${proxy.port}/`;
    chrome = await launchChrome(path.join(tmpDir, 'chrome_prof'), 'about:blank');

    // Inject isolated loopback endpoints before loading built packages/ui/dist
    await chrome.cdp.send('Page.addScriptToEvaluateOnNewDocument', {
      source: `window.bfHost = Object.assign(window.bfHost || {}, {
        hostPlatform: 'desktop',
        apiBaseUrl: 'http://127.0.0.1:${proxy.port}',
        wsUrl: 'ws://127.0.0.1:${proxy.port}/ws',
        authToken: '${core.token}',
        isControlOnly: false
      });`,
    });

    await setViewport(chrome.cdp, 1366, 1024, false);
    await chrome.cdp.send('Page.navigate', { url: bootUrl });
    await chrome.cdp.waitFor(`Boolean(document.querySelector('[data-testid="rail-primary-zone"], [data-testid="phone-bottom-dock"]'))`, {
      timeoutMs: 15_000,
      label: 'BotFlow shell mounted',
    });

    const results = [];

    // 1. Wide (1366x1024) + right workbench open + primary views + SettingsModal
    const wideSteps = [
      { id: 'home', sel: '[data-testid="rail-home-btn"]' },
      { id: 'tasks_schedules', sel: '[data-testid="rail-tasks-btn"]' },
      { id: 'files', sel: '[data-testid="rail-files-btn"]' },
      { id: 'usage', sel: '[data-testid="rail-usage-btn"]' },
      { id: 'chat_workbench', sel: '[data-testid="rail-chat-btn"]' },
    ];
    for (const step of wideSteps) {
      await tryClickSelector(chrome.cdp, step.sel);
      if (step.id === 'chat_workbench') {
        const wbAlreadyOpen = await chrome.cdp.evalReadOnly(
          `Boolean(document.querySelector('[data-testid="workbench-pane"]') && document.querySelector('[data-testid="workbench-pane"]').getBoundingClientRect().width > 10)`
        );
        if (!wbAlreadyOpen) {
          await tryClickSelector(chrome.cdp, '[data-testid="toggle-workbench-btn"]');
        }
        for (const wbTab of ['[data-testid="wb-pill-devices"]', '[data-testid="wb-pill-computer"]', '[data-testid="wb-pill-schedules"]']) {
          if (await tryClickSelector(chrome.cdp, wbTab)) {
            const tabTag = wbTab.slice(14, -2);
            results.push(await runAuditAtCurrentView(chrome.cdp, `${step.id}_${tabTag}`, 'wide_1366x1024', opts.pngDir));
            if (wbTab === '[data-testid="wb-pill-computer"]' && await tryClickSelector(chrome.cdp, '[data-testid="workbench-tab-takeover"]')) {
              results.push(await runAuditAtCurrentView(chrome.cdp, `${step.id}_takeover`, 'wide_1366x1024', opts.pngDir));
            }
          }
        }
      }
      results.push(await runAuditAtCurrentView(chrome.cdp, step.id, 'wide_1366x1024', opts.pngDir));
    }
    if (await tryClickSelector(chrome.cdp, '[data-testid="sidebar-notif-btn"]')) {
      if (await tryClickSelector(chrome.cdp, '[data-testid="notification-go-approvals-btn"]')) {
        results.push(await runAuditAtCurrentView(chrome.cdp, 'approvals_center', 'wide_1366x1024', opts.pngDir));
      } else {
        await chrome.cdp.cdpPressKey('Escape', 'Escape', 27);
        await sleep(200);
      }
    }
    if (await tryClickSelector(chrome.cdp, '[data-testid="rail-user-btn"]')) {
      if (await tryClickSelector(chrome.cdp, '[data-testid="profile-settings-btn"]')) {
        results.push(await runAuditAtCurrentView(chrome.cdp, 'settings_modal', 'wide_1366x1024', opts.pngDir));
      }
      await chrome.cdp.cdpPressKey('Escape', 'Escape', 27);
      await sleep(200);
      await chrome.cdp.cdpPressKey('Escape', 'Escape', 27);
      await sleep(200);
    }

    // 2. Phone Portrait (390x844) CompactShell tabs
    await setViewport(chrome.cdp, 390, 844, true);
    const phoneTabs = [
      { id: 'compact_bots', sel: '[data-testid="phone-nav-bots"]' },
      { id: 'compact_approvals', sel: '[data-testid="phone-nav-approvals"]' },
      { id: 'compact_library', sel: '[data-testid="phone-nav-library"]' },
      { id: 'compact_devices', sel: '[data-testid="phone-nav-devices"]' },
    ];
    for (const tab of phoneTabs) {
      await tryClickSelector(chrome.cdp, tab.sel);
      results.push(await runAuditAtCurrentView(chrome.cdp, tab.id, 'phone_portrait_390x844', opts.pngDir));
    }

    // 3. Phone Landscape (844x390)
    await setViewport(chrome.cdp, 844, 390, true);
    results.push(await runAuditAtCurrentView(chrome.cdp, 'landscape_active', 'phone_landscape_844x390', opts.pngDir));
    if (await tryClickSelector(chrome.cdp, '[data-testid="rail-tasks-btn"], [data-testid="phone-nav-approvals"]')) {
      results.push(await runAuditAtCurrentView(chrome.cdp, 'landscape_secondary', 'phone_landscape_844x390', opts.pngDir));
    }

    const coreStats = await core.stop();
    core = null;

    const counts = { sibling_overlap: 0, horizontal_overflow: 0, text_collapse: 0 };
    for (const r of results) {
      counts.sibling_overlap += r.sibling_overlap.length;
      counts.horizontal_overflow += r.horizontal_overflow.length;
      counts.text_collapse += r.text_collapse.length;
    }
    const totalFindings = counts.sibling_overlap + counts.horizontal_overflow + counts.text_collapse;
    const receipt = {
      schema_version: 1,
      gate: 'BF-816_chrome_cdp_layout_overlap_gate',
      overall: totalFindings === 0 ? 'PASS' : 'FAIL',
      total_views_audited: results.length,
      total_findings: totalFindings,
      counts,
      core_sha256: sha256File(coreBin),
      dist_index_sha256: sha256File(indexHtml),
      leaked_bytes_zero: coreStats.leakedBytesZero,
      views: results,
    };

    if (opts.outJson) {
      fs.mkdirSync(path.dirname(opts.outJson), { recursive: true });
      fs.writeFileSync(opts.outJson, `${JSON.stringify(receipt, null, 2)}\n`, 'utf8');
    }
    console.log(
      `[verify_t4_layout_overlap_cdp] ${receipt.overall} views=${results.length} findings=${totalFindings} counts=${JSON.stringify(counts)}`
    );
    return totalFindings === 0 ? 0 : 1;
  } finally {
    if (chrome) await chrome.close();
    if (proxy) await proxy.close();
    if (core) await core.stop();
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
}

const opts = parseArgs(process.argv.slice(2));
const exitCode = opts.selfTest ? await runSelfTest() : await runLiveAudit(opts);
process.exit(exitCode);
