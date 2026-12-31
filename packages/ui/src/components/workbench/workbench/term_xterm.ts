import '@xterm/xterm/css/xterm.css';
import { FitAddon } from '@xterm/addon-fit';
import { Terminal, type ITerminalAddon, type ITerminalOptions, type ITheme } from '@xterm/xterm';
import { getHostPlatform } from '../../../app/host_platform_adapter';
import { stripAnsiEscapes } from './term_ansi';

const MOBILE_WEBVIEW_PLATFORMS = new Set(['android', 'ios', 'ipad', 'harmonyos']);
export function isMobileWebViewPlatform(): boolean {
  if (MOBILE_WEBVIEW_PLATFORMS.has(getHostPlatform())) return true;
  const ua = typeof navigator !== 'undefined' ? (navigator.userAgent ?? '') : '';
  return /Android|iPhone|iPad|iPod|HarmonyOS|OpenHarmony/i.test(ua);
}
export type TerminalRendererMode = 'webgl' | 'canvas-dom';
export interface XtermLike {
  write: (chunk: string | Uint8Array) => void;
  clear: () => void;
  reset: () => void;
  onData: (cb: (data: string) => void) => { dispose: () => void };
}
export interface WebglAddonLike {
  onContextLoss: (cb: () => void) => { dispose: () => void } | (() => void);
  dispose: () => void;
}
export interface MountTerminalOptions {
  onRendererModeChange?: (mode: TerminalRendererMode) => void;
  forceRealXterm?: boolean;
  createTerminal?: (opts: ITerminalOptions) => Terminal;
  createFitAddon?: () => FitAddon;
  createWebglAddon?: () => WebglAddonLike & ITerminalAddon;
}
export interface MountedTerminal {
  readonly xterm: XtermLike;
  readonly isRealXterm: boolean;
  readonly rendererMode: TerminalRendererMode;
  readonly webglAddon: WebglAddonLike | null;
  focus: () => void;
  fit: () => { cols: number; rows: number } | null;
  sendInput: (data: string) => void;
  clearScreen: () => void;
  syncTheme: () => void;
  dispose: () => void;
}
function readCssToken(el: HTMLElement, name: string, fallback: string): string {
  if (typeof window === 'undefined' || typeof window.getComputedStyle !== 'function') return fallback;
  const fromEl = window.getComputedStyle(el).getPropertyValue(name).trim();
  return fromEl || window.getComputedStyle(document.documentElement).getPropertyValue(name).trim() || fallback;
}
export function readXtermTheme(host: HTMLElement): ITheme {
  const isLight = host.closest('[data-theme="light"]') !== null || document.documentElement.getAttribute('data-theme') === 'light';
  const tok = (k: string, l: string, d: string): string => readCssToken(host, k, isLight ? l : d);
  const bg = tok('--color-code-bg', '#f3f4f8', '#1a1a20'), fg = tok('--tok-plain', '#232630', '#dce0ea'), accent = tok('--color-accent', '#2563eb', '#5b8af5');
  const red = tok('--color-danger', '#d9383a', '#e5534b'), green = tok('--color-success', '#1f883d', '#3fb950'), yellow = tok('--color-warning', '#c47f00', '#e3a008');
  return {
    background: bg, foreground: fg, cursor: accent, cursorAccent: bg,
    selectionBackground: tok('--color-accent-subtle', 'rgba(37, 99, 235, 0.22)', 'rgba(91, 138, 245, 0.28)'),
    black: isLight ? '#1f2328' : '#1b1d24', red, green, yellow, blue: tok('--tok-fn', '#3558d6', '#7aa6f8'),
    magenta: tok('--tok-kw', '#6b4ce6', '#9b8df2'), cyan: tok('--tok-type', '#0f766e', '#69d2c5'), white: fg,
    brightBlack: tok('--color-text-muted', '#737373', '#949494'), brightRed: red, brightGreen: green, brightYellow: yellow, brightBlue: accent,
    brightMagenta: tok('--tok-kw', '#6b4ce6', '#9b8df2'), brightCyan: tok('--tok-type', '#0f766e', '#69d2c5'), brightWhite: isLight ? '#000000' : '#ffffff',
  };
}
function canMountRealXterm(): boolean {
  if (typeof window === 'undefined' || typeof document === 'undefined' || typeof window.matchMedia !== 'function') return false;
  if (/jsdom/i.test(typeof navigator !== 'undefined' ? (navigator.userAgent ?? '') : '')) return false;
  try {
    const probe = document.createElement('canvas');
    return typeof probe.getContext === 'function' && probe.getContext('2d') !== null;
  } catch { return false; }
}

function attachSmartCopyPaste(term: Terminal): void {
  term.attachCustomKeyEventHandler((ev: KeyboardEvent): boolean => {
    const isCtrlOrMeta = (ev.ctrlKey || ev.metaKey) && !ev.altKey;
    const key = ev.key.toLowerCase();
    if (ev.type === 'keydown' && isCtrlOrMeta && key === 'c') {
      if (!term.hasSelection()) return true;
      const text = term.getSelection();
      if (text && typeof navigator !== 'undefined' && navigator.clipboard?.writeText) {
        void navigator.clipboard.writeText(text).catch(() => undefined);
      }
      term.clearSelection();
      return false;
    }
    if (ev.type === 'keydown' && isCtrlOrMeta && key === 'v') {
      if (ev.shiftKey && typeof navigator !== 'undefined' && navigator.clipboard?.readText) {
        ev.preventDefault();
        void navigator.clipboard.readText().then((t) => { if (t) term.paste(t); }).catch(() => undefined);
      }
      return false;
    }
    return true;
  });
}

const FALLBACK_KEY_MAP: Record<string, string> = {
  Enter: '\r', Backspace: '\x7f', Tab: '\t', Escape: '\x1b',
  ArrowUp: '\x1b[A', ArrowDown: '\x1b[B', ArrowRight: '\x1b[C', ArrowLeft: '\x1b[D',
};

function mapFallbackKey(ev: KeyboardEvent): string | null {
  if ((ev.ctrlKey || ev.metaKey) && !ev.altKey && ev.key.toLowerCase() === 'c') {
    const sel = typeof window !== 'undefined' ? (window.getSelection()?.toString() ?? '') : '';
    return sel ? null : '\x03';
  }
  if (ev.ctrlKey || ev.metaKey || ev.altKey) return null;
  return FALLBACK_KEY_MAP[ev.key] ?? (ev.key.length === 1 ? ev.key : null);
}

function mountFallbackTerminal(container: HTMLElement): MountedTerminal {
  container.textContent = '';
  const pre = document.createElement('pre');
  pre.className = 'bf-t-fallback';
  pre.tabIndex = 0;
  container.appendChild(pre);
  let utf8Decoder = new TextDecoder();
  const listeners = new Set<(data: string) => void>();
  const emitInput = (data: string): void => {
    for (const cb of listeners) cb(data);
  };
  const onKeyDown = (ev: KeyboardEvent): void => {
    const mapped = mapFallbackKey(ev);
    if (!mapped) return;
    ev.preventDefault();
    emitInput(mapped);
  };
  const onPaste = (ev: ClipboardEvent): void => {
    const text = ev.clipboardData?.getData('text/plain') ?? '';
    if (!text) return;
    ev.preventDefault();
    emitInput(text);
  };
  const onFocusTrigger = (): void => pre.focus();
  pre.addEventListener('keydown', onKeyDown);
  pre.addEventListener('paste', onPaste);
  container.addEventListener('pointerdown', onFocusTrigger);
  container.addEventListener('click', onFocusTrigger);
  const resetScreen = (): void => {
    utf8Decoder = new TextDecoder();
    pre.textContent = '';
  };
  const xterm: XtermLike = {
    write(chunk) {
      const raw = typeof chunk === 'string' ? chunk : utf8Decoder.decode(chunk, { stream: true });
      pre.appendChild(document.createTextNode(stripAnsiEscapes(raw)));
      pre.scrollTop = pre.scrollHeight;
    },
    clear: resetScreen,
    reset: resetScreen,
    onData: (cb) => {
      listeners.add(cb);
      return { dispose: () => listeners.delete(cb) };
    },
  };
  return {
    xterm, isRealXterm: false, rendererMode: 'canvas-dom', webglAddon: null,
    focus: () => pre.focus(),
    fit: () => (container.clientWidth > 0 && container.clientHeight > 0
      ? { cols: Math.max(20, Math.floor(container.clientWidth / 8)), rows: Math.max(6, Math.floor(container.clientHeight / 18)) }
      : null),
    sendInput: emitInput, clearScreen: resetScreen, syncTheme: () => {},
    dispose: () => {
      pre.removeEventListener('keydown', onKeyDown);
      pre.removeEventListener('paste', onPaste);
      container.removeEventListener('pointerdown', onFocusTrigger);
      container.removeEventListener('click', onFocusTrigger);
      listeners.clear();
      if (pre.parentElement === container) container.removeChild(pre);
    },
  };
}
function disposeEventHandle(handle: { dispose: () => void } | (() => void) | null): void {
  if (handle) (typeof handle === 'function' ? handle() : handle.dispose());
}

function attachOptionalWebgl(
  term: Terminal,
  opts?: MountTerminalOptions,
): { getMode: () => TerminalRendererMode; getExposed: () => WebglAddonLike | null; dispose: () => void } {
  let rendererMode: TerminalRendererMode = 'canvas-dom';
  let rawAddon: (WebglAddonLike & ITerminalAddon) | null = null;
  let disposed = false;
  let contextLossSub: { dispose: () => void } | (() => void) | null = null;
  let exposed: WebglAddonLike | null = null;
  const dispose = (): void => {
    if (!rawAddon || disposed) return;
    disposed = true;
    disposeEventHandle(contextLossSub);
    contextLossSub = null;
    const addon = rawAddon;
    rawAddon = null;
    try { addon.dispose(); } catch (err) { void err; }
  };
  if (opts?.createWebglAddon && !isMobileWebViewPlatform()) {
    try {
      const addon = opts.createWebglAddon();
      term.loadAddon(addon);
      rawAddon = addon;
      rendererMode = 'webgl';
      contextLossSub = addon.onContextLoss(() => {
        dispose();
        if (rendererMode !== 'canvas-dom') {
          rendererMode = 'canvas-dom';
          opts.onRendererModeChange?.('canvas-dom');
        }
        try { if (term.rows > 0) term.refresh(0, term.rows - 1); } catch (err) { void err; }
      });
      exposed = { onContextLoss: (cb) => addon.onContextLoss(cb), dispose };
    } catch {
      dispose();
      rendererMode = 'canvas-dom';
      exposed = null;
    }
  }
  return { getMode: () => rendererMode, getExposed: () => exposed, dispose };
}
function createXtermFacade(term: Terminal, listeners: Set<(data: string) => void>): XtermLike {
  return {
    write: (chunk) => term.write(chunk),
    clear: () => term.clear(),
    reset: () => term.reset(),
    onData: (cb) => {
      listeners.add(cb);
      return { dispose: () => listeners.delete(cb) };
    },
  };
}

const TEXTAREA_ATTRS: ReadonlyArray<readonly [string, string]> = [
  ['autocorrect', 'off'], ['autocapitalize', 'none'], ['autocomplete', 'off'],
  ['spellcheck', 'false'], ['enterkeyhint', 'send'], ['inputmode', 'text'], ['data-gramm', 'false'],
];
const MOBILE_IME_RECOVER_MS = 32;
const MOBILE_DEDUPE_WINDOW_MS = 160;
const MOBILE_COMP_DEDUPE_MS = 80;
interface PendingRecoveryItem { text: string; timer: ReturnType<typeof setTimeout> | null }

function attachMobileTextareaGuards(
  container: HTMLElement,
  emitInput: (data: string) => void,
): { dispose: () => void; handleNativeData: (chunk: string) => string } {
  const noop = { dispose: () => {}, handleNativeData: (c: string) => c };
  const ta = container.querySelector<HTMLTextAreaElement>('textarea.xterm-helper-textarea');
  if (!ta) return noop;
  for (const [k, v] of TEXTAREA_ATTRS) ta.setAttribute(k, v);
  ta.spellcheck = false;
  if (!isMobileWebViewPlatform()) return noop;

  let composing = false;
  let disposed = false;
  let lastCompEndText = '';
  let lastCompEndAt = 0;
  let nativeBuf = '';
  let nativeBufAt = 0;
  let recoveredBuf = '';
  let recoveredBufAt = 0;
  const pendingQueue: PendingRecoveryItem[] = [];

  const pruneBufs = (now: number): void => {
    if (nativeBuf && now - nativeBufAt > MOBILE_DEDUPE_WINDOW_MS) nativeBuf = '';
    if (recoveredBuf && now - recoveredBufAt > MOBILE_DEDUPE_WINDOW_MS) recoveredBuf = '';
  };

  const flushQueuePrefix = (count: number): void => {
    const now = Date.now();
    for (const entry of pendingQueue.splice(0, count)) {
      if (entry.timer !== null) clearTimeout(entry.timer);
      if (!entry.text) continue;
      pruneBufs(now);
      recoveredBuf = `${recoveredBuf}${entry.text}`.slice(-128);
      recoveredBufAt = now;
      emitInput(entry.text);
    }
  };

  const handleNativeData = (chunk: string): string => {
    if (!chunk || disposed) return '';
    const now = Date.now();
    pruneBufs(now);
    let rest = chunk;
    if (recoveredBuf) {
      if (recoveredBuf.startsWith(rest)) {
        recoveredBuf = recoveredBuf.slice(rest.length);
        return '';
      }
      if (rest.startsWith(recoveredBuf)) {
        rest = rest.slice(recoveredBuf.length);
        recoveredBuf = '';
      }
    }
    if (!rest) return '';
    if (pendingQueue.length > 0 && !rest.startsWith('\x1b')) {
      const matchIdx = pendingQueue.findIndex(
        (p) => p.text === rest || p.text.startsWith(rest) || rest.startsWith(p.text),
      );
      if (matchIdx >= 0) {
        if (matchIdx > 0) flushQueuePrefix(matchIdx);
        let rem = rest;
        while (rem && pendingQueue.length > 0) {
          const head = pendingQueue[0]!;
          if (rem.startsWith(head.text)) {
            rem = rem.slice(head.text.length);
            if (head.timer !== null) clearTimeout(head.timer);
            pendingQueue.shift();
          } else if (head.text.startsWith(rem)) {
            head.text = head.text.slice(rem.length);
            rem = '';
          } else break;
        }
        return rest;
      }
      flushQueuePrefix(pendingQueue.length);
    }
    if (!rest.startsWith('\x1b')) {
      nativeBuf = `${nativeBuf}${rest}`.slice(-128);
      nativeBufAt = now;
    }
    return rest;
  };

  const enqueueRecovery = (rawText: string): void => {
    if (!rawText || disposed) return;
    pruneBufs(Date.now());
    let text = rawText;
    if (nativeBuf && pendingQueue.length === 0) {
      if (nativeBuf.startsWith(text)) {
        nativeBuf = nativeBuf.slice(text.length);
        return;
      }
      if (nativeBuf.endsWith(text)) {
        const prefix = nativeBuf.slice(0, nativeBuf.length - text.length);
        nativeBuf = prefix.endsWith(text) ? text : '';
        return;
      }
      if (text.startsWith(nativeBuf)) {
        text = text.slice(nativeBuf.length);
        nativeBuf = '';
      }
    }
    if (!text) return;
    const item: PendingRecoveryItem = { text, timer: null };
    pendingQueue.push(item);
    item.timer = setTimeout(() => {
      item.timer = null;
      const idx = disposed ? -1 : pendingQueue.indexOf(item);
      if (idx < 0) return;
      flushQueuePrefix(idx + 1);
      if (pendingQueue.length === 0 && !composing && ta.value) ta.value = '';
    }, MOBILE_IME_RECOVER_MS);
  };

  const onCompStart = (): void => { composing = true; };
  const onCompEnd = (ev: CompositionEvent): void => {
    composing = false;
    const text = typeof ev.data === 'string' && ev.data ? ev.data : ta.value;
    if (!text) return;
    lastCompEndText = text;
    lastCompEndAt = Date.now();
    enqueueRecovery(text);
  };
  const onInput = (ev: Event): void => {
    if (composing) return;
    const ie = ev as InputEvent;
    const itype = ie.inputType ?? '';
    if (itype === 'insertLineBreak' || itype === 'insertParagraph') return enqueueRecovery('\r');
    if (itype !== 'insertText' && itype !== 'insertFromComposition' && itype !== 'insertReplacementText') return;
    const rawData = typeof ie.data === 'string' && ie.data ? ie.data : '';
    let text = rawData || ta.value;
    if (!text) return;
    if (lastCompEndText && Date.now() - lastCompEndAt < MOBILE_COMP_DEDUPE_MS && text === lastCompEndText) {
      lastCompEndText = '';
      return;
    }
    if (!rawData && pendingQueue.length > 0) {
      const queuedStr = pendingQueue.map((p) => p.text).join('');
      if (queuedStr && text.startsWith(queuedStr)) text = text.slice(queuedStr.length);
    }
    if (text) enqueueRecovery(text);
  };

  ta.addEventListener('compositionstart', onCompStart);
  ta.addEventListener('compositionend', onCompEnd);
  ta.addEventListener('input', onInput);
  return {
    handleNativeData,
    dispose: () => {
      disposed = true;
      for (const item of pendingQueue) if (item.timer !== null) clearTimeout(item.timer);
      pendingQueue.length = 0;
      ta.removeEventListener('compositionstart', onCompStart);
      ta.removeEventListener('compositionend', onCompEnd);
      ta.removeEventListener('input', onInput);
    },
  };
}
export function mountTerminalView(container: HTMLElement, opts?: MountTerminalOptions): MountedTerminal {
  if (!opts?.forceRealXterm && !canMountRealXterm()) return mountFallbackTerminal(container);
  try {
    container.textContent = '';
    const fontFamily = readCssToken(container, '--font-mono', "'JetBrains Mono', 'Cascadia Code', ui-monospace, SFMono-Regular, Menlo, monospace");
    const termOpts: ITerminalOptions = {
      cursorBlink: true, cursorStyle: 'block', cursorInactiveStyle: 'outline',
      fontFamily, fontSize: 13, lineHeight: 1.35, scrollback: 5000, theme: readXtermTheme(container), allowProposedApi: false,
    };
    const term = opts?.createTerminal ? opts.createTerminal(termOpts) : new Terminal(termOpts);
    const fitAddon = opts?.createFitAddon ? opts.createFitAddon() : new FitAddon();
    term.loadAddon(fitAddon);
    attachSmartCopyPaste(term);
    term.open(container);
    const webgl = attachOptionalWebgl(term, opts);
    const listeners = new Set<(data: string) => void>();
    const emitInput = (data: string): void => {
      if (!data) return;
      for (const cb of listeners) cb(data);
    };
    const mobileGuards = attachMobileTextareaGuards(container, emitInput);
    const nativeSub = term.onData((chunk) => {
      const out = mobileGuards.handleNativeData(chunk);
      if (out) emitInput(out);
    });
    const onFocusTrigger = (): void => {
      term.focus();
      const ta = container.querySelector<HTMLTextAreaElement>('textarea.xterm-helper-textarea');
      if (ta && document.activeElement !== ta) ta.focus({ preventScroll: true });
    };
    container.addEventListener('pointerdown', onFocusTrigger);
    container.addEventListener('click', onFocusTrigger);
    const fit = (): { cols: number; rows: number } | null => {
      if (container.clientWidth <= 0 || container.clientHeight <= 0) return null;
      try {
        fitAddon.fit();
        return { cols: term.cols, rows: term.rows };
      } catch { return null; }
    };
    let deferredFitRaf: number | null = null;
    if (!fit() && typeof requestAnimationFrame === 'function') {
      deferredFitRaf = requestAnimationFrame(() => {
        deferredFitRaf = null;
        fit();
      });
    }
    return {
      xterm: createXtermFacade(term, listeners),
      isRealXterm: true,
      get rendererMode(): TerminalRendererMode { return webgl.getMode(); },
      get webglAddon(): WebglAddonLike | null { return webgl.getExposed(); },
      focus: onFocusTrigger,
      fit,
      sendInput: emitInput,
      clearScreen: () => term.clear(),
      syncTheme: () => { term.options.theme = readXtermTheme(container); },
      dispose: () => {
        if (deferredFitRaf !== null && typeof cancelAnimationFrame === 'function') cancelAnimationFrame(deferredFitRaf);
        nativeSub.dispose();
        mobileGuards.dispose();
        container.removeEventListener('pointerdown', onFocusTrigger);
        container.removeEventListener('click', onFocusTrigger);
        listeners.clear();
        webgl.dispose();
        try { fitAddon.dispose(); } catch (err) { void err; }
        term.dispose();
      },
    };
  } catch { return mountFallbackTerminal(container); }
}
