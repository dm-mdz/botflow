import '@xterm/xterm/css/xterm.css';
import { FitAddon } from '@xterm/addon-fit';
import { Terminal, type ITerminalAddon, type ITerminalOptions, type ITheme } from '@xterm/xterm';
import { stripAnsiEscapes } from './term-ansi';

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
  if (typeof window === 'undefined' || typeof window.getComputedStyle !== 'function') {
    return fallback;
  }
  const fromEl = window.getComputedStyle(el).getPropertyValue(name).trim();
  if (fromEl) return fromEl;
  const fromRoot = window.getComputedStyle(document.documentElement).getPropertyValue(name).trim();
  return fromRoot || fallback;
}

export function readXtermTheme(host: HTMLElement): ITheme {
  const isLight =
    host.closest('[data-theme="light"]') !== null ||
    document.documentElement.getAttribute('data-theme') === 'light';
  const bg = readCssToken(host, '--color-code-bg', isLight ? '#f3f4f8' : '#1a1a20');
  const fg = readCssToken(host, '--tok-plain', isLight ? '#232630' : '#dce0ea');
  const accent = readCssToken(host, '--color-accent', isLight ? '#2563eb' : '#5b8af5');
  const selection = readCssToken(
    host,
    '--color-accent-subtle',
    isLight ? 'rgba(37, 99, 235, 0.22)' : 'rgba(91, 138, 245, 0.28)',
  );
  const red = readCssToken(host, '--color-danger', isLight ? '#d9383a' : '#e5534b');
  const green = readCssToken(host, '--color-success', isLight ? '#1f883d' : '#3fb950');
  const yellow = readCssToken(host, '--color-warning', isLight ? '#c47f00' : '#e3a008');
  const blue = readCssToken(host, '--tok-fn', isLight ? '#3558d6' : '#7aa6f8');
  const magenta = readCssToken(host, '--tok-kw', isLight ? '#6b4ce6' : '#9b8df2');
  const cyan = readCssToken(host, '--tok-type', isLight ? '#0f766e' : '#69d2c5');
  const muted = readCssToken(host, '--color-text-muted', isLight ? '#737373' : '#949494');

  return {
    background: bg,
    foreground: fg,
    cursor: accent,
    cursorAccent: bg,
    selectionBackground: selection,
    black: isLight ? '#1f2328' : '#1b1d24',
    red,
    green,
    yellow,
    blue,
    magenta,
    cyan,
    white: fg,
    brightBlack: muted,
    brightRed: red,
    brightGreen: green,
    brightYellow: yellow,
    brightBlue: accent,
    brightMagenta: magenta,
    brightCyan: cyan,
    brightWhite: isLight ? '#000000' : '#ffffff',
  };
}

function canMountRealXterm(): boolean {
  if (typeof window === 'undefined' || typeof document === 'undefined') return false;
  const ua = typeof navigator !== 'undefined' ? (navigator.userAgent ?? '') : '';
  if (/jsdom/i.test(ua)) return false;
  if (typeof window.matchMedia !== 'function') return false;
  try {
    const probe = document.createElement('canvas');
    return typeof probe.getContext === 'function' && probe.getContext('2d') !== null;
  } catch {
    return false;
  }
}

function attachSmartCopyPaste(term: Terminal): void {
  term.attachCustomKeyEventHandler((ev: KeyboardEvent): boolean => {
    const isCtrlOrMeta = (ev.ctrlKey || ev.metaKey) && !ev.altKey;
    const key = ev.key.toLowerCase();
    if (ev.type === 'keydown' && isCtrlOrMeta && key === 'c') {
      if (term.hasSelection()) {
        const text = term.getSelection();
        if (text && typeof navigator !== 'undefined' && navigator.clipboard?.writeText) {
          void navigator.clipboard.writeText(text).catch(() => undefined);
        }
        term.clearSelection();
        return false;
      }
      return true;
    }
    if (ev.type === 'keydown' && isCtrlOrMeta && key === 'v') {
      if (ev.shiftKey && typeof navigator !== 'undefined' && navigator.clipboard?.readText) {
        ev.preventDefault();
        void navigator.clipboard
          .readText()
          .then((text) => {
            if (text) term.paste(text);
          })
          .catch(() => undefined);
      }
      return false;
    }
    return true;
  });
}

function mapFallbackKey(ev: KeyboardEvent): string | null {
  if ((ev.ctrlKey || ev.metaKey) && !ev.altKey && ev.key.toLowerCase() === 'c') {
    const sel = typeof window !== 'undefined' ? (window.getSelection()?.toString() ?? '') : '';
    if (sel) return null;
    return '\x03';
  }
  if (ev.ctrlKey || ev.metaKey || ev.altKey) return null;
  if (ev.key === 'Enter') return '\r';
  if (ev.key === 'Backspace') return '\x7f';
  if (ev.key === 'Tab') return '\t';
  if (ev.key === 'Escape') return '\x1b';
  if (ev.key === 'ArrowUp') return '\x1b[A';
  if (ev.key === 'ArrowDown') return '\x1b[B';
  if (ev.key === 'ArrowRight') return '\x1b[C';
  if (ev.key === 'ArrowLeft') return '\x1b[D';
  if (ev.key.length === 1) return ev.key;
  return null;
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
    onData(cb) {
      listeners.add(cb);
      return { dispose: () => listeners.delete(cb) };
    },
  };

  return {
    xterm,
    isRealXterm: false,
    rendererMode: 'canvas-dom',
    webglAddon: null,
    focus: () => pre.focus(),
    fit: () => {
      const w = container.clientWidth;
      const h = container.clientHeight;
      if (w <= 0 || h <= 0) return null;
      return {
        cols: Math.max(20, Math.floor(w / 8)),
        rows: Math.max(6, Math.floor(h / 18)),
      };
    },
    sendInput: emitInput,
    clearScreen: resetScreen,
    syncTheme: () => {},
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
  if (!handle) return;
  if (typeof handle === 'function') handle();
  else handle.dispose();
}

export function mountTerminalView(
  container: HTMLElement,
  opts?: MountTerminalOptions,
): MountedTerminal {
  if (!opts?.forceRealXterm && !canMountRealXterm()) return mountFallbackTerminal(container);
  try {
    container.textContent = '';
    const fontFamily = readCssToken(
      container,
      '--font-mono',
      "'JetBrains Mono', 'Cascadia Code', ui-monospace, SFMono-Regular, Menlo, monospace",
    );
    const termOpts: ITerminalOptions = {
      cursorBlink: true,
      cursorStyle: 'block',
      cursorInactiveStyle: 'outline',
      fontFamily,
      fontSize: 13,
      lineHeight: 1.35,
      scrollback: 5000,
      theme: readXtermTheme(container),
      allowProposedApi: false,
    };
    const term = opts?.createTerminal ? opts.createTerminal(termOpts) : new Terminal(termOpts);
    const fitAddon = opts?.createFitAddon ? opts.createFitAddon() : new FitAddon();
    term.loadAddon(fitAddon);
    attachSmartCopyPaste(term);
    term.open(container);

    let rendererMode: TerminalRendererMode = 'canvas-dom';
    let rawWebglAddon: (WebglAddonLike & ITerminalAddon) | null = null;
    let webglDisposed = false;
    let contextLossSub: { dispose: () => void } | (() => void) | null = null;

    const disposeWebgl = (): void => {
      if (!rawWebglAddon || webglDisposed) return;
      webglDisposed = true;
      disposeEventHandle(contextLossSub);
      contextLossSub = null;
      const addon = rawWebglAddon;
      rawWebglAddon = null;
      try {
        addon.dispose();
      } catch {
        // Ignore WebGL disposal errors after context loss or DOM teardown.
      }
    };

    let exposedWebgl: WebglAddonLike | null = null;
    if (opts?.createWebglAddon) {
      try {
        const addon = opts.createWebglAddon();
        term.loadAddon(addon);
        rawWebglAddon = addon;
        rendererMode = 'webgl';
        contextLossSub = addon.onContextLoss(() => {
          disposeWebgl();
          if (rendererMode !== 'canvas-dom') {
            rendererMode = 'canvas-dom';
            opts.onRendererModeChange?.('canvas-dom');
          }
          try {
            if (term.rows > 0) term.refresh(0, term.rows - 1);
          } catch {
            // Ignore refresh error if terminal is already disposed.
          }
        });
        exposedWebgl = {
          onContextLoss: (cb) => addon.onContextLoss(cb),
          dispose: disposeWebgl,
        };
      } catch {
        disposeWebgl();
        rendererMode = 'canvas-dom';
        exposedWebgl = null;
      }
    }

    const extraListeners = new Set<(data: string) => void>();
    const onFocusTrigger = (): void => term.focus();
    container.addEventListener('pointerdown', onFocusTrigger);
    container.addEventListener('click', onFocusTrigger);

    const xterm: XtermLike = {
      write(chunk) {
        term.write(chunk);
      },
      clear() {
        term.clear();
      },
      reset() {
        term.reset();
      },
      onData(cb) {
        extraListeners.add(cb);
        const sub = term.onData(cb);
        return {
          dispose() {
            extraListeners.delete(cb);
            sub.dispose();
          },
        };
      },
    };

    const fit = (): { cols: number; rows: number } | null => {
      if (container.clientWidth <= 0 || container.clientHeight <= 0) return null;
      try {
        fitAddon.fit();
        return { cols: term.cols, rows: term.rows };
      } catch {
        return null;
      }
    };

    fit();

    return {
      xterm,
      isRealXterm: true,
      get rendererMode(): TerminalRendererMode {
        return rendererMode;
      },
      get webglAddon(): WebglAddonLike | null {
        return exposedWebgl;
      },
      focus: () => term.focus(),
      fit,
      sendInput: (data: string) => {
        for (const cb of extraListeners) cb(data);
      },
      clearScreen: () => term.clear(),
      syncTheme: () => {
        term.options.theme = readXtermTheme(container);
      },
      dispose: () => {
        container.removeEventListener('pointerdown', onFocusTrigger);
        container.removeEventListener('click', onFocusTrigger);
        extraListeners.clear();
        disposeWebgl();
        try {
          fitAddon.dispose();
        } catch {
          // Ignore addon disposal errors on torn-down DOM.
        }
        term.dispose();
      },
    };
  } catch {
    return mountFallbackTerminal(container);
  }
}
