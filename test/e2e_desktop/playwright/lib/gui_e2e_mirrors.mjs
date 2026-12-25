import crypto from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const SECRET_PATTERNS = [
  /Bearer\s+[A-Za-z0-9._~+/=-]+/gi,
  /("auth_token"\s*:\s*")[^"]+(")/gi,
  /("token"\s*:\s*")[^"]+(")/gi,
  /("secret"\s*:\s*")[^"]+(")/gi,
  /(BOTFLOW_CORE_AUTH_TOKEN=)[^\s&"']+/gi,
];

export function redactSecrets(input, extraTokens = []) {
  let out = String(input ?? '');
  for (const tok of extraTokens) {
    if (tok && tok.length >= 6) out = out.split(tok).join('[REDACTED]');
  }
  out = out.replace(SECRET_PATTERNS[0], 'Bearer [REDACTED]');
  out = out.replace(SECRET_PATTERNS[1], '$1[REDACTED]$2');
  out = out.replace(SECRET_PATTERNS[2], '$1[REDACTED]$2');
  out = out.replace(SECRET_PATTERNS[3], '$1[REDACTED]$2');
  out = out.replace(SECRET_PATTERNS[4], '$1[REDACTED]');
  return out;
}

export function createMirrorMetrics(opts = {}) {
  return {
    runner: opts.runner || 'playwright',
    mode: opts.mode || 'desktop',
    startedAt: new Date().toISOString(),
    dead_buttons: 0,
    console_rpc_errors: 0,
    reload_roundtrip_done: 0,
    reload_roundtrip_total: 0,
    errors: [],
    actions: [],
    reload_checks: [],
    journeys: [],
    screenshots: [],
    hostClean: true,
    leakedBytesZero: null,
  };
}

function isAllowed(kind, detail, allowRules) {
  for (const rule of allowRules) {
    if (typeof rule === 'function' && rule(kind, detail)) return true;
    if (rule instanceof RegExp && rule.test(detail)) return true;
    if (typeof rule === 'string' && detail.includes(rule)) return true;
  }
  return false;
}

function recordError(metrics, kind, detail, extraTokens, allowRules) {
  const safe = redactSecrets(detail, extraTokens);
  if (isAllowed(kind, safe, allowRules)) return;
  metrics.console_rpc_errors += 1;
  metrics.errors.push({ kind, detail: safe.slice(0, 400), ts: Date.now() });
}

export function attachErrorMirror(page, metrics, opts = {}) {
  const allowRules = opts.allowRules ?? [];
  const secretTokens = opts.secretTokens ?? [];
  const pendingOps = new Set();

  const track = (p) => {
    pendingOps.add(p);
    p.finally(() => pendingOps.delete(p));
  };

  const onConsole = (msg) => {
    const type = typeof msg?.type === 'function' ? msg.type() : msg?.type;
    if (type !== 'error') return;
    const text = typeof msg?.text === 'function' ? msg.text() : String(msg?.text ?? '');
    recordError(metrics, 'console.error', text, secretTokens, allowRules);
  };

  const onPageError = (err) => {
    const text = err instanceof Error ? `${err.name}: ${err.message}` : String(err);
    recordError(metrics, 'pageerror', text, secretTokens, allowRules);
  };

  const onResponse = (res) => {
    const p = (async () => {
      try {
        const status = typeof res?.status === 'function' ? res.status() : Number(res?.status ?? 0);
        const url = typeof res?.url === 'function' ? res.url() : String(res?.url ?? '');
        const isSensitive = url.includes('/rpc/sensitive');
        const safeUrl = redactSecrets(url, secretTokens);
        if (status >= 400) {
          recordError(
            metrics,
            'http.error',
            `${status} ${safeUrl}${isSensitive ? ' [SENSITIVE_REDACTED]' : ''}`,
            secretTokens,
            allowRules,
          );
          return;
        }
        const headers = typeof res?.headers === 'function' ? res.headers() : (res?.headers ?? {});
        const ct = String(headers['content-type'] ?? headers['Content-Type'] ?? '').toLowerCase();
        if (!ct.includes('json') && !url.includes('/rpc')) return;
        const text = typeof res?.text === 'function' ? await res.text() : String(res?.body ?? '');
        if (!text || !text.trim().startsWith('{')) return;
        const body = JSON.parse(text);
        if (body && body.ok === false) {
          const errObj = body.error && typeof body.error === 'object' ? body.error : null;
          const code = body.error_code ?? body.code ?? errObj?.code ?? '';
          const name = errObj?.name ?? '';
          let reqMethod = '';
          if (!isSensitive) {
            try {
              const post = typeof res?.request === 'function' ? res.request()?.postData?.() : '';
              if (post && post.startsWith('{')) reqMethod = String(JSON.parse(post).method ?? '');
            } catch { /* ignore */ }
          }
          const errStr = isSensitive
            ? '[SENSITIVE_REDACTED]'
            : String(errObj?.message ?? (typeof body.error === 'string' ? body.error : '') ?? body.message ?? '');
          recordError(
            metrics,
            'rpc.ok_false',
            `${safeUrl}${reqMethod ? ` method=${reqMethod}` : ''} code=${code}${name ? ` name=${name}` : ''} err=${errStr}`,
            secretTokens,
            allowRules,
          );
        }
      } catch {
        // Ignore unparseable or already-closed response bodies during navigation/reload
      }
    })();
    track(p);
  };

  const onWebSocket = (ws) => {
    if (!ws || typeof ws.on !== 'function') return;
    ws.on('framereceived', (frame) => {
      try {
        const raw = typeof frame?.payload === 'string' ? frame.payload : String(frame?.payload ?? '');
        if (!raw || !raw.startsWith('{')) return;
        const msg = JSON.parse(raw);
        if (msg && msg.ok === false) {
          const id = msg.id ?? '';
          const code = msg.error_code ?? msg.code ?? '';
          const errStr = String(msg.error ?? msg.message ?? '');
          recordError(metrics, 'ws.ok_false', `ws id=${id} code=${code} err=${errStr}`, secretTokens, allowRules);
        }
      } catch {
        // Ignore binary or non-JSON WS frames
      }
    });
  };

  page.on('console', onConsole);
  page.on('pageerror', onPageError);
  page.on('response', onResponse);
  if (typeof page.on === 'function') page.on('websocket', onWebSocket);

  return {
    async flush() {
      if (pendingOps.size > 0) await Promise.allSettled([...pendingOps]);
    },
    detach() {
      page.off?.('console', onConsole);
      page.off?.('pageerror', onPageError);
      page.off?.('response', onResponse);
      page.off?.('websocket', onWebSocket);
    },
  };
}

async function capturePageDigest(page) {
  if (typeof page.evaluate !== 'function') {
    return `${typeof page.url === 'function' ? page.url() : ''}`;
  }
  try {
    return await page.evaluate(() => {
      const root = document.body;
      if (!root) return '';
      const active = document.activeElement;
      const activeKey = active
        ? `${active.tagName}:${active.getAttribute('data-testid') || active.id || ''}`
        : '';
      const ariaState = Array.from(
        document.querySelectorAll('[aria-selected],[aria-expanded],[aria-pressed],[data-state],[open]'),
      )
        .slice(0, 80)
        .map(
          (el) =>
            `${el.getAttribute('data-testid') || el.tagName}=${el.getAttribute('aria-selected') ?? ''}:${el.getAttribute('aria-expanded') ?? ''}:${el.getAttribute('aria-pressed') ?? ''}:${el.getAttribute('data-state') ?? ''}:${el.hasAttribute('open') ? '1' : '0'}`,
        )
        .join('|');
      const txt = (root.innerText || '').replace(/\s+/g, ' ').trim();
      return `${location.href}#${txt.length}#${txt.slice(0, 400)}#${txt.slice(-200)}#${activeKey}#${ariaState}`;
    });
  } catch {
    return '';
  }
}

export async function clickWithEffectMirror(page, locator, metrics, opts = {}) {
  const label = opts.label || 'unnamed-control';
  const effectTimeoutMs = Number(opts.effectTimeoutMs ?? 500);
  if (!Number.isFinite(effectTimeoutMs) || effectTimeoutMs <= 0) {
    throw new Error(`[MIRROR-1 INVALID_TIMEOUT] ${label}: effectTimeoutMs must be > 0`);
  }

  let reqCount = 0;
  let dialogCount = 0;
  let downloadCount = 0;
  const onReq = () => { reqCount += 1; };
  const onDlg = () => { dialogCount += 1; };
  const onDl = () => { downloadCount += 1; };

  page.on?.('request', onReq);
  page.on?.('dialog', onDlg);
  page.on?.('download', onDl);

  try {
    if (typeof locator.waitFor === 'function') {
      await locator.waitFor({ state: 'visible', timeout: Math.max(effectTimeoutMs, 5000) });
    }
    const beforeDigest = await capturePageDigest(page);
    const beforeReq = reqCount;
    const beforeDlg = dialogCount;
    const beforeDl = downloadCount;

    await locator.click();

    const deadline = Date.now() + effectTimeoutMs;
    let observed = null;
    while (Date.now() <= deadline) {
      if (typeof opts.checkEffect === 'function') {
        const ok = await opts.checkEffect();
        if (ok) { observed = 'custom_effect'; break; }
      }
      if (reqCount > beforeReq) { observed = 'network_request'; break; }
      if (dialogCount > beforeDlg) { observed = 'dialog'; break; }
      if (downloadCount > beforeDl) { observed = 'download'; break; }
      const afterDigest = await capturePageDigest(page);
      if (afterDigest && afterDigest !== beforeDigest) { observed = 'dom_change'; break; }
      await new Promise((r) => setTimeout(r, 25));
    }

    if (!observed) {
      metrics.dead_buttons += 1;
      metrics.actions.push({ label, ok: false, observed: 'none', ts: Date.now() });
      throw new Error(`[MIRROR-1 DEAD_BUTTON] "${label}" produced no observable effect within ${effectTimeoutMs}ms`);
    }
    metrics.actions.push({ label, ok: true, observed, ts: Date.now() });
    return observed;
  } finally {
    page.off?.('request', onReq);
    page.off?.('dialog', onDlg);
    page.off?.('download', onDl);
  }
}

export async function verifyReloadPersistence(page, metrics, opts) {
  const { label, mutate, readServerId, verifyAfterReload, waitUntil = 'domcontentloaded' } = opts;
  metrics.reload_roundtrip_total += 1;
  await mutate();
  const serverId = await readServerId();
  if (serverId === null || serverId === undefined || String(serverId).trim() === '') {
    metrics.reload_checks.push({ label, ok: false, reason: 'missing_server_id', ts: Date.now() });
    throw new Error(`[MIRROR-3 MISSING_SERVER_ID] "${label}" returned empty server ID before reload`);
  }
  await page.reload({ waitUntil });
  await verifyAfterReload(serverId);
  metrics.reload_roundtrip_done += 1;
  metrics.reload_checks.push({ label, ok: true, serverId: String(serverId), ts: Date.now() });
  return serverId;
}

// LINT.IfChange(gui_3mirror_receipt)
export function formatGuiReceipt(metrics, artifactRef = 'none:000000000000') {
  return (
    `gui_3mirror_receipt: dead_buttons=${metrics.dead_buttons}` +
    ` | console_rpc_errors=${metrics.console_rpc_errors}` +
    ` | reload_roundtrip=${metrics.reload_roundtrip_done}/${metrics.reload_roundtrip_total}` +
    ` | runner=${metrics.runner || 'playwright'}` +
    ` | artifact=${artifactRef}`
  );
}
// LINT.ThenChange(test/e2e_desktop/playwright/run_bf656_e2e.mjs:gui_3mirror_receipt)

export function writeGuiReceipt(metrics, outPath) {
  fs.mkdirSync(path.dirname(outPath), { recursive: true });
  const payload = {
    ...metrics,
    finishedAt: new Date().toISOString(),
  };
  const json = `${JSON.stringify(payload, null, 2)}\n`;
  fs.writeFileSync(outPath, json, 'utf8');
  const sha12 = crypto.createHash('sha256').update(json, 'utf8').digest('hex').slice(0, 12);
  const artifactRef = `${path.basename(outPath)}:${sha12}`;
  const receiptLine = formatGuiReceipt(metrics, artifactRef);
  return { path: outPath, sha12, artifactRef, receiptLine };
}

export function assertReceiptClean(metrics) {
  const problems = [];
  if (metrics.dead_buttons !== 0) problems.push(`dead_buttons=${metrics.dead_buttons}`);
  if (metrics.console_rpc_errors !== 0) problems.push(`console_rpc_errors=${metrics.console_rpc_errors}`);
  if (metrics.reload_roundtrip_total <= 0 || metrics.reload_roundtrip_done !== metrics.reload_roundtrip_total) {
    problems.push(`reload_roundtrip=${metrics.reload_roundtrip_done}/${metrics.reload_roundtrip_total}`);
  }
  if (problems.length > 0) {
    throw new Error(`[MIRROR_ASSERT_FAIL] ${problems.join(', ')}`);
  }
}

function makeFakePage() {
  const listeners = new Map();
  let stateText = 'initial-state';
  let reloadCount = 0;
  let storedId = '';
  return {
    setState(v) { stateText = v; },
    setStoredId(v) { storedId = v; },
    getStoredId() { return storedId; },
    getReloadCount() { return reloadCount; },
    on(ev, fn) {
      if (!listeners.has(ev)) listeners.set(ev, new Set());
      listeners.get(ev).add(fn);
    },
    off(ev, fn) { listeners.get(ev)?.delete(fn); },
    emit(ev, arg) { for (const fn of listeners.get(ev) ?? []) fn(arg); },
    url() { return 'file:///app/index.html'; },
    async evaluate() { return `${stateText}#r=${reloadCount}`; },
    async reload() { reloadCount += 1; },
  };
}

async function runSelfTest() {
  // 1. Dead button injection -> dead_buttons === 1
  const m1 = createMirrorMetrics({ mode: 'self-test' });
  const p1 = makeFakePage();
  let deadCaught = false;
  try {
    await clickWithEffectMirror(p1, { async click() {} }, m1, { label: 'dead-btn', effectTimeoutMs: 60 });
  } catch (err) {
    deadCaught = String(err.message).includes('MIRROR-1 DEAD_BUTTON');
  }
  if (!deadCaught || m1.dead_buttons !== 1) throw new Error(`Self-test #1 failed: dead_buttons=${m1.dead_buttons}`);

  // 2. Error mirror injection (console.error + HTTP 500 + RPC ok:false + WS ok:false) + secret redaction
  const m2 = createMirrorMetrics({ mode: 'self-test' });
  const p2 = makeFakePage();
  const fakeSecret = 'sec_tok_example_999999';
  const mirror2 = attachErrorMirror(p2, m2, { secretTokens: [fakeSecret] });
  p2.emit('console', { type: () => 'error', text: () => `boom Bearer ${fakeSecret}` });
  p2.emit('response', { status: () => 500, url: () => 'http://127.0.0.1:41689/rpc/sensitive', headers: () => ({}) });
  p2.emit('response', {
    status: () => 200,
    url: () => 'http://127.0.0.1:41689/rpc',
    headers: () => ({ 'content-type': 'application/json' }),
    text: async () => JSON.stringify({ ok: false, error_code: 'DM_ERR', error: 'bad' }),
  });
  const fakeWs = { on(ev, fn) { if (ev === 'framereceived') fn({ payload: JSON.stringify({ id: 1, ok: false, error: 'ws_fail' }) }); } };
  p2.emit('websocket', fakeWs);
  await mirror2.flush();
  mirror2.detach();
  if (m2.console_rpc_errors !== 4) throw new Error(`Self-test #2 failed: console_rpc_errors=${m2.console_rpc_errors}`);
  if (JSON.stringify(m2.errors).includes(fakeSecret)) throw new Error('Self-test #2 failed: secret leaked');

  // 3. Reload persistence failure -> done < total
  const m3 = createMirrorMetrics({ mode: 'self-test' });
  const p3 = makeFakePage();
  let missingIdCaught = false;
  try {
    await verifyReloadPersistence(p3, m3, {
      label: 'lost-id',
      mutate: async () => {},
      readServerId: async () => '',
      verifyAfterReload: async () => {},
    });
  } catch (err) {
    missingIdCaught = String(err.message).includes('MIRROR-3 MISSING_SERVER_ID');
  }
  if (!missingIdCaught || m3.reload_roundtrip_done !== 0 || m3.reload_roundtrip_total !== 1) {
    throw new Error('Self-test #3 failed');
  }

  // 4. Positive path -> clean receipt
  const m4 = createMirrorMetrics({ mode: 'self-test' });
  const p4 = makeFakePage();
  const mirror4 = attachErrorMirror(p4, m4);
  await clickWithEffectMirror(
    p4,
    { async click() { p4.setState('clicked-state'); } },
    m4,
    { label: 'live-btn', effectTimeoutMs: 120 },
  );
  await verifyReloadPersistence(p4, m4, {
    label: 'persist-item',
    mutate: async () => { p4.setStoredId('srv-42'); },
    readServerId: async () => p4.getStoredId(),
    verifyAfterReload: async (id) => {
      if (id !== 'srv-42' || p4.getReloadCount() !== 1) throw new Error('reload mismatch');
    },
  });
  await mirror4.flush();
  mirror4.detach();
  assertReceiptClean(m4);
  const receipt = formatGuiReceipt(m4, 'self_test.json:000000000000');
  if (!receipt.includes('dead_buttons=0 | console_rpc_errors=0 | reload_roundtrip=1/1 | runner=playwright')) {
    throw new Error(`Self-test #4 bad receipt: ${receipt}`);
  }
  console.log(`SELF_TEST_PASS ${receipt}`);
}

const isMain = process.argv[1] && path.resolve(process.argv[1]) === fileURLToPath(import.meta.url);
if (isMain && process.argv.includes('--self-test')) {
  runSelfTest().catch((err) => {
    console.error(err);
    process.exit(1);
  });
}
