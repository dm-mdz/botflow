import { errMsg } from './index.js';
import type { BrowserTabInfo, BrowserViewHost } from './browser-view-host.js';
export const EXPLICIT_SCREENSHOT_TIMEOUT_MS = 1500;
export type BrowserActAction = 'navigate' | 'snapshot' | 'click' | 'fill' | 'select' | 'wait' | 'screenshot' | 'tabs' | 'eval_ro';
export const BROWSER_ACT_ACTIONS: ReadonlySet<string> = new Set<BrowserActAction>(['navigate', 'snapshot', 'click', 'fill', 'select', 'wait', 'screenshot', 'tabs', 'eval_ro']);
export interface BrowserActRequest { readonly proj_id: number; readonly bot_id?: number; readonly tab_id?: string; readonly peer_id?: string; readonly action: BrowserActAction; readonly url?: string; readonly params?: Record<string, unknown>; readonly timeout_ms?: number; }
export interface SnapshotRefEntry { readonly ref: string; readonly role: string; readonly name: string; readonly backendDOMNodeId?: number; readonly selector?: string; readonly redacted?: boolean; }
const INTERACTIVE_ROLES = new Set(['button', 'link', 'textbox', 'searchbox', 'combobox', 'listbox', 'option', 'checkbox', 'radio', 'switch', 'tab', 'menuitem', 'spinbutton', 'slider']);
const MAX_SNAPSHOT_REFS = 120, MAX_EVAL_RO_BYTES = 32_768;
const MUTATION_GUARD_RE = /\b(?:document\.(?:cookie|write|writeln)|localStorage\.(?:setItem|removeItem|clear)|sessionStorage\.(?:setItem|removeItem|clear)|window\.location\s*=|location\.(?:assign|replace|reload)|fetch\s*\(|XMLHttpRequest|\.submit\s*\()/;
const FILL_NODE_FN = `function(v){const pwd=this.tagName==='INPUT'&&(this.type||'').toLowerCase()==='password';this.focus?.();const p=this.tagName==='TEXTAREA'?HTMLTextAreaElement.prototype:HTMLInputElement.prototype;const d=Object.getOwnPropertyDescriptor(p,'value');if(d?.set)d.set.call(this,v);else this.value=v;this.dispatchEvent?.(new Event('input',{bubbles:true}));this.dispatchEvent?.(new Event('change',{bubbles:true}));return {filled:true,redacted:pwd};}`;
const SELECT_NODE_FN = `function(v){if(!this||this.tagName!=='SELECT')return false;const opt=[...this.options].find((o)=>o.value===v||o.text.trim()===v);if(!opt)return false;this.value=opt.value;this.dispatchEvent?.(new Event('change',{bubbles:true}));return true;}`;
const CLICK_NODE_FN = `function(){this.scrollIntoView?.({block:'center'});this.click?.();return true;}`;
const sleep = (ms: number) => new Promise<void>((r) => { const t = setTimeout(r, ms); t.unref?.(); });
const errCode = (msg: string, code: string) => Object.assign(new Error(msg), { code });
const isPasswordLike = (role: string, name: string, props?: unknown): boolean => /password|passcode|secret|pin\b/i.test(`${role} ${name}`) || (Array.isArray(props) && props.some((p) => { const r = p as { name?: string; value?: { value?: unknown } }; return r?.name === 'type' && String(r?.value?.value ?? '').toLowerCase() === 'password'; }));
function extractAxNodes(raw: unknown): SnapshotRefEntry[] {
  const nodes = Array.isArray((raw as { nodes?: unknown[] })?.nodes) ? (raw as { nodes: Record<string, unknown>[] }).nodes : [], refs: SnapshotRefEntry[] = [];
  for (const n of nodes) {
    if (refs.length >= MAX_SNAPSHOT_REFS || n.ignored) continue;
    const role = String((n.role as { value?: unknown })?.value ?? '').toLowerCase(); if (!INTERACTIVE_ROLES.has(role)) continue;
    const nameRaw = String((n.name as { value?: unknown })?.value ?? '').trim(), redacted = isPasswordLike(role, nameRaw, n.properties), backendDOMNodeId = typeof n.backendDOMNodeId === 'number' ? n.backendDOMNodeId : undefined;
    refs.push({ ref: `@e${refs.length + 1}`, role, name: redacted ? '[REDACTED]' : nameRaw.slice(0, 120), ...(backendDOMNodeId !== undefined ? { backendDOMNodeId } : {}), ...(redacted ? { redacted: true } : {}) });
  }
  return refs;
}
function resolveTarget(host: BrowserViewHost, projId: number, tabId: string | undefined, params: Record<string, unknown>) {
  const ref = typeof params.ref === 'string' ? params.ref.trim() : '', selector = typeof params.selector === 'string' ? params.selector.trim() : '';
  if (ref) { const entry = host.getSnapshotRef(projId, tabId, ref); if (!entry) throw errCode(`Unknown snapshot ref: ${ref}`, 'REF_NOT_FOUND'); return { ref, backendDOMNodeId: entry.backendDOMNodeId, selector: entry.selector }; }
  if (!selector) throw errCode('Missing ref or selector', 'INVALID_ARGS'); return { selector };
}
async function evalInTab(host: BrowserViewHost, projId: number, tabId: string | undefined, expression: string): Promise<unknown> {
  const res = (await host.sendCdpCommand(projId, 'Runtime.evaluate', { expression, returnByValue: true, awaitPromise: false }, tabId)) as { result?: { value?: unknown }; exceptionDetails?: { text?: string } } | undefined;
  if (res?.exceptionDetails) throw new Error(res.exceptionDetails.text || 'Runtime.evaluate exception'); return res?.result?.value;
}
async function callOnBackendNode(host: BrowserViewHost, projId: number, tabId: string | undefined, backendNodeId: number, functionDeclaration: string, args: unknown[] = []): Promise<unknown> {
  const objectId = ((await host.sendCdpCommand(projId, 'DOM.resolveNode', { backendNodeId }, tabId)) as { object?: { objectId?: string } } | undefined)?.object?.objectId;
  if (!objectId) return null;
  const out = (await host.sendCdpCommand(projId, 'Runtime.callFunctionOn', { objectId, functionDeclaration, arguments: args.map((value) => ({ value })), returnByValue: true }, tabId)) as { result?: { value?: unknown }; exceptionDetails?: { text?: string } } | undefined;
  if (out?.exceptionDetails) throw new Error(out.exceptionDetails.text || 'Runtime.callFunctionOn exception'); return out?.result?.value;
}
export async function executeBrowserAct(host: BrowserViewHost, req: BrowserActRequest): Promise<Record<string, unknown>> {
  const { proj_id: projId, action } = req, params = req.params ?? {};
  if (!BROWSER_ACT_ACTIONS.has(action)) throw errCode(`Unsupported browser act action: ${action}`, 'ACT_ACTION_DENIED');
  const tabId = req.tab_id?.trim() || host.getActiveTabId(projId);
  if (action === 'tabs') {
    const op = String(params.op ?? 'list').toLowerCase(), id = String(params.target_tab_id ?? params.tab_id ?? tabId).trim(), tabUrl = typeof params.url === 'string' ? params.url : req.url;
    if (op === 'new') return { op, tab: await host.createTab(projId, tabUrl), tabs: host.listTabs(projId) };
    if (op === 'switch') return { op, ok: host.switchTab(projId, id), active_tab_id: host.getActiveTabId(projId), tabs: host.listTabs(projId) };
    if (op === 'close') return { op, ok: await host.closeTab(projId, id), active_tab_id: host.getActiveTabId(projId), tabs: host.listTabs(projId) };
    const tabs: BrowserTabInfo[] = host.listTabs(projId); return { op: 'list', active_tab_id: host.getActiveTabId(projId), tabs };
  }
  if (action === 'navigate') {
    const nav = await host.navigate(projId, String(req.url ?? params.url ?? ''), tabId); if (!nav.ok) throw errCode(nav.error || 'Navigation failed', nav.code || 'NAV_FAILED');
    return { tab_id: host.getActiveTabId(projId, tabId), url: nav.url ?? '' };
  }
  host.warmViewForCommand(projId, tabId);
  if (action === 'snapshot') {
    let refs: SnapshotRefEntry[] = []; try { refs = extractAxNodes(await host.sendCdpCommand(projId, 'Accessibility.getFullAXTree', {}, tabId)); } catch { refs = []; }
    if (!refs.length) {
      const domRefs = (await evalInTab(host, projId, tabId, `(()=>{const els=[...document.querySelectorAll('a,button,input,select,textarea,[role]')].slice(0,${MAX_SNAPSHOT_REFS});return els.map((e,i)=>{const pwd=(e.tagName==='INPUT'&&(e.type||'').toLowerCase()==='password');const sel=e.id?'#'+CSS.escape(e.id):(e.getAttribute('data-testid')?'[data-testid="'+e.getAttribute('data-testid')+'"]':e.tagName.toLowerCase()+':nth-of-type('+(i+1)+')');const nm=(e.getAttribute('aria-label')||e.innerText||e.getAttribute('placeholder')||e.getAttribute('name')||'').trim();return {ref:'@e'+(i+1),role:(e.getAttribute('role')||e.tagName).toLowerCase(),name:pwd?'[REDACTED]':nm.slice(0,120),selector:sel,redacted:pwd||undefined};});})()`)) as SnapshotRefEntry[] | undefined;
      if (Array.isArray(domRefs)) refs = domRefs;
    }
    host.setSnapshotRefs(projId, tabId, refs);
    const meta = (await evalInTab(host, projId, tabId, `({url:location.href,title:document.title})`)) as { url?: string; title?: string } | undefined;
    return { tab_id: host.getActiveTabId(projId, tabId), url: meta?.url ?? '', title: meta?.title ?? '', refs };
  }
  if (action === 'screenshot') {
    const dataUrl = await host.captureScreenshot(projId, tabId, typeof params.timeout_ms === 'number' ? params.timeout_ms : EXPLICIT_SCREENSHOT_TIMEOUT_MS);
    if (!dataUrl) throw errCode('Screenshot capture timed out', 'SCREENSHOT_TIMEOUT'); return { tab_id: host.getActiveTabId(projId, tabId), data_url: dataUrl };
  }
  if (action === 'wait') {
    const ms = Math.min(15_000, Math.max(0, Number(params.ms ?? params.timeout_ms ?? 1000) || 0)), sel = typeof params.selector === 'string' ? params.selector.trim() : '', txt = typeof params.text === 'string' ? params.text.trim() : '';
    if (!sel && !txt) { await sleep(ms); return { tab_id: host.getActiveTabId(projId, tabId), waited_ms: ms }; }
    for (const deadline = Date.now() + Math.max(200, ms); Date.now() <= deadline;) {
      if (await evalInTab(host, projId, tabId, `(()=>{if(${JSON.stringify(sel)}&&document.querySelector(${JSON.stringify(sel)}))return true;if(${JSON.stringify(txt)}&&(document.body?.innerText||'').includes(${JSON.stringify(txt)}))return true;return false;})()`)) return { tab_id: host.getActiveTabId(projId, tabId), matched: true };
      await sleep(100);
    }
    throw errCode('Wait condition timed out', 'WAIT_TIMEOUT');
  }
  if (action === 'eval_ro') {
    const expr = String(params.expression ?? '').trim(); if (!expr) throw errCode('Missing expression', 'INVALID_ARGS');
    if (MUTATION_GUARD_RE.test(expr)) throw errCode('eval_ro rejected mutating expression', 'EVAL_RO_MUTATION_DENIED');
    const out = String((await evalInTab(host, projId, tabId, `(()=>{const __r=(${expr});return typeof __r==='string'?__r:JSON.stringify(__r??null);})()`)) ?? 'null');
    return { tab_id: host.getActiveTabId(projId, tabId), value: out.length > MAX_EVAL_RO_BYTES ? `${out.slice(0, MAX_EVAL_RO_BYTES)}...[truncated]` : out };
  }
  const target = resolveTarget(host, projId, tabId, params);
  if (action === 'click') {
    if (target.backendDOMNodeId !== undefined && !target.selector) {
      const c = ((await host.sendCdpCommand(projId, 'DOM.getBoxModel', { backendNodeId: target.backendDOMNodeId }, tabId)) as { model?: { content?: number[] } } | undefined)?.model?.content;
      if (Array.isArray(c) && c.length >= 6) {
        const x = Math.round(((c[0]! + c[2]! + c[4]! + c[6]!) / 4) || 0), y = Math.round(((c[1]! + c[3]! + c[5]! + c[7]!) / 4) || 0);
        await host.sendCdpCommand(projId, 'Input.dispatchMouseEvent', { type: 'mousePressed', x, y, button: 'left', clickCount: 1 }, tabId);
        await host.sendCdpCommand(projId, 'Input.dispatchMouseEvent', { type: 'mouseReleased', x, y, button: 'left', clickCount: 1 }, tabId);
        return { tab_id: host.getActiveTabId(projId, tabId), clicked: true, x, y, ...(target.ref ? { ref: target.ref } : {}) };
      }
      if (!(await callOnBackendNode(host, projId, tabId, target.backendDOMNodeId, CLICK_NODE_FN))) throw errCode(`Element not found: ${target.ref}`, 'ELEMENT_NOT_FOUND');
      return { tab_id: host.getActiveTabId(projId, tabId), clicked: true, ...(target.ref ? { ref: target.ref } : {}) };
    }
    if (!target.selector || !(await evalInTab(host, projId, tabId, `(()=>{const e=document.querySelector(${JSON.stringify(target.selector)});return e?(${CLICK_NODE_FN}).call(e):false;})()`))) throw errCode(`Element not found: ${target.ref || target.selector}`, 'ELEMENT_NOT_FOUND');
    return { tab_id: host.getActiveTabId(projId, tabId), clicked: true, ...(target.ref ? { ref: target.ref } : {}) };
  }
  if (action === 'fill') {
    const val = String(params.value ?? ''), res = (target.backendDOMNodeId !== undefined && !target.selector ? await callOnBackendNode(host, projId, tabId, target.backendDOMNodeId, FILL_NODE_FN, [val]) : (target.selector ? await evalInTab(host, projId, tabId, `(()=>{const e=document.querySelector(${JSON.stringify(target.selector)});return e?(${FILL_NODE_FN}).call(e,${JSON.stringify(val)}):null;})()`) : null)) as { filled?: boolean; redacted?: boolean } | null;
    if (!res?.filled) throw errCode(`Element not found: ${target.ref || target.selector || ''}`, 'ELEMENT_NOT_FOUND');
    return { tab_id: host.getActiveTabId(projId, tabId), filled: true, redacted: Boolean(res.redacted), ...(target.ref ? { ref: target.ref } : {}) };
  }
  if (action === 'select') {
    const val = String(params.value ?? params.label ?? ''), ok = target.backendDOMNodeId !== undefined && !target.selector ? await callOnBackendNode(host, projId, tabId, target.backendDOMNodeId, SELECT_NODE_FN, [val]) : (target.selector ? await evalInTab(host, projId, tabId, `(()=>{const e=document.querySelector(${JSON.stringify(target.selector)});return e?(${SELECT_NODE_FN}).call(e,${JSON.stringify(val)}):false;})()`) : false);
    if (!ok) throw errCode(`Select option not found: ${val}`, 'ELEMENT_NOT_FOUND');
    return { tab_id: host.getActiveTabId(projId, tabId), selected: true, value: val, ...(target.ref ? { ref: target.ref } : {}) };
  }
  throw new Error(errMsg(`Unhandled action: ${action}`));
}
