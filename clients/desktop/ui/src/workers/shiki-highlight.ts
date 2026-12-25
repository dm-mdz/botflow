import {
  createHighlighter,
  createJavaScriptRegexEngine,
  type BundledLanguage,
  type Highlighter,
} from 'shiki';

export type ThemeMode = 'light' | 'dark';

export interface ShikiHighlightRequest {
  jobId: number;
  jobVersion: number;
  code: string;
  lang: string;
  theme: ThemeMode;
}

export interface ShikiHighlightResponse {
  jobId: number;
  jobVersion: number;
  theme: ThemeMode;
  html: string;
  fallback: boolean;
}

export interface ShikiWorkerLike {
  postMessage: (msg: ShikiHighlightRequest) => void;
  addEventListener: {
    (type: 'message', listener: (ev: MessageEvent<ShikiHighlightResponse>) => void): void;
    (type: 'error', listener: (ev: Event) => void): void;
  };
  removeEventListener: {
    (type: 'message', listener: (ev: MessageEvent<ShikiHighlightResponse>) => void): void;
    (type: 'error', listener: (ev: Event) => void): void;
  };
  terminate: () => void;
}

export interface ShikiHighlighterLike {
  highlight: (
    code: string,
    lang: string,
    theme: ThemeMode,
    jobVersion: number,
    callerId?: string,
  ) => Promise<ShikiHighlightResponse | null>;
  dispose?: () => void;
}

const PRELOADED_LANGS: readonly BundledLanguage[] = [
  'typescript',
  'javascript',
  'json',
  'bash',
  'python',
  'c',
  'css',
  'html',
  'markdown',
  'sql',
  'yaml',
];

const LANG_ALIASES: Readonly<Record<string, BundledLanguage>> = {
  ts: 'typescript',
  tsx: 'typescript',
  typescript: 'typescript',
  js: 'javascript',
  jsx: 'javascript',
  mjs: 'javascript',
  cjs: 'javascript',
  javascript: 'javascript',
  json: 'json',
  jsonc: 'json',
  sh: 'bash',
  shell: 'bash',
  bash: 'bash',
  zsh: 'bash',
  py: 'python',
  python: 'python',
  c: 'c',
  h: 'c',
  css: 'css',
  html: 'html',
  xml: 'html',
  md: 'markdown',
  markdown: 'markdown',
  sql: 'sql',
  yml: 'yaml',
  yaml: 'yaml',
};

const MAX_HIGHLIGHT_CACHE = 500;

let sharedHighlighterPromise: Promise<Highlighter> | null = null;

function getHighlighterInstance(): Promise<Highlighter> {
  if (!sharedHighlighterPromise) {
    sharedHighlighterPromise = createHighlighter({
      themes: ['github-dark'],
      langs: [...PRELOADED_LANGS],
      engine: createJavaScriptRegexEngine(),
    }).catch((err: unknown) => {
      sharedHighlighterPromise = null;
      throw err;
    });
  }
  return sharedHighlighterPromise;
}

export function escapeHtml(raw: string): string {
  return raw
    .replace(/&/g, '&amp;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;')
    .replace(/'/g, '&#39;');
}

export function scopeNamesToTokClass(scopes: readonly string[]): string {
  // Prioritize semantic token scopes (comments, strings, keywords, etc.) over wrapping punctuation.
  for (let i = scopes.length - 1; i >= 0; i -= 1) {
    const scope = scopes[i] ?? '';
    if (scope.startsWith('comment')) return 'tok-com';
    if (scope.startsWith('string') || scope.startsWith('markup.inline.raw')) return 'tok-str';
  }
  for (let i = scopes.length - 1; i >= 0; i -= 1) {
    const scope = scopes[i] ?? '';
    if (scope.startsWith('constant.numeric')) return 'tok-num';
    if (scope.startsWith('constant')) return 'tok-const';
    if (scope.startsWith('keyword.operator')) return 'tok-op';
    if (scope.startsWith('keyword') || scope.startsWith('storage')) return 'tok-kw';
    if (scope.startsWith('entity.name.function') || scope.startsWith('support.function')) {
      return 'tok-fn';
    }
    if (
      scope.startsWith('entity.name.type') ||
      scope.startsWith('entity.name.class') ||
      scope.startsWith('support.type') ||
      scope.startsWith('support.class')
    ) {
      return 'tok-type';
    }
    if (scope.startsWith('entity.name.tag')) return 'tok-tag';
    if (scope.startsWith('entity.other.attribute-name')) return 'tok-attr';
    if (
      scope.startsWith('variable.other.property') ||
      scope.startsWith('meta.object-literal.key')
    ) {
      return 'tok-prop';
    }
    if (scope.startsWith('variable')) return 'tok-var';
  }
  for (let i = scopes.length - 1; i >= 0; i -= 1) {
    const scope = scopes[i] ?? '';
    if (scope.startsWith('punctuation')) return 'tok-punct';
  }
  return 'tok-plain';
}

export function normalizeLang(lang: string): BundledLanguage | null {
  const key = lang.trim().toLowerCase();
  if (!key) return null;
  return LANG_ALIASES[key] ?? null;
}

export function highlightPlainFallback(code: string): string {
  return `<span class="tok-plain">${escapeHtml(code)}</span>`;
}

interface PendingJob {
  callerId: string;
  jobVersion: number;
  theme: ThemeMode;
  cacheKey: string;
  code: string;
  resolve: (res: ShikiHighlightResponse | null) => void;
}

interface CachedHighlight {
  readonly code: string;
  readonly html: string;
  readonly fallback: boolean;
}

function hashCodeKey(theme: ThemeMode, lang: string, code: string): string {
  let hash = 0x811c9dc5;
  for (let i = 0; i < code.length; i += 1) {
    hash ^= code.charCodeAt(i);
    hash = Math.imul(hash, 0x01000193);
  }
  return `${theme}\0${lang.trim().toLowerCase()}\0${(hash >>> 0).toString(16)}`;
}

/**
 * Main-thread client managing a shared Shiki Web Worker with per-caller version isolation,
 * bounded LRU caching, theme freshness guard, and worker error recovery (DD-12 §4.2 / P1-3).
 */
export class ShikiWorkerClient implements ShikiHighlighterLike {
  private readonly worker: ShikiWorkerLike;
  private readonly pending = new Map<number, PendingJob>();
  private readonly latestVersionByCaller = new Map<string, number>();
  private readonly cache = new Map<string, CachedHighlight>();
  private nextJobId = 0;
  private activeTheme: ThemeMode = 'dark';
  private disposed = false;

  private readonly onMessageBound = (ev: MessageEvent<ShikiHighlightResponse>): void => {
    this.handleWorkerMessage(ev.data);
  };

  private readonly onErrorBound = (): void => {
    for (const job of this.pending.values()) {
      job.resolve(null);
    }
    this.pending.clear();
  };

  public constructor(worker: ShikiWorkerLike) {
    this.worker = worker;
    this.worker.addEventListener('message', this.onMessageBound);
    this.worker.addEventListener('error', this.onErrorBound);
  }

  public setTheme(theme: ThemeMode): void {
    this.activeTheme = theme;
  }

  public get cacheSize(): number {
    return this.cache.size;
  }

  public clearCache(): void {
    this.cache.clear();
  }

  public highlight(
    code: string,
    lang: string,
    theme: ThemeMode,
    jobVersion: number,
    callerId = 'default',
  ): Promise<ShikiHighlightResponse | null> {
    if (this.disposed) return Promise.resolve(null);
    this.activeTheme = theme;
    const prevLatest = this.latestVersionByCaller.get(callerId) ?? 0;
    if (jobVersion > prevLatest) {
      this.latestVersionByCaller.set(callerId, jobVersion);
    }

    const cacheKey = hashCodeKey(theme, lang, code);
    const cached = this.getCached(cacheKey, code);
    if (cached) {
      return Promise.resolve({
        jobId: 0,
        jobVersion,
        theme,
        html: cached.html,
        fallback: cached.fallback,
      });
    }

    const jobId = ++this.nextJobId;
    return new Promise<ShikiHighlightResponse | null>((resolve) => {
      this.pending.set(jobId, { callerId, jobVersion, theme, cacheKey, code, resolve });
      this.worker.postMessage({
        jobId,
        jobVersion,
        code,
        lang,
        theme,
      });
    });
  }

  public isResponseFresh(
    res: Pick<ShikiHighlightResponse, 'jobVersion' | 'theme'>,
    callerId = 'default',
  ): boolean {
    if (this.disposed) return false;
    const latest = this.latestVersionByCaller.get(callerId) ?? 0;
    return res.jobVersion === latest && res.theme === this.activeTheme;
  }

  public dispose(): void {
    if (this.disposed) return;
    this.disposed = true;
    this.worker.removeEventListener('message', this.onMessageBound);
    this.worker.removeEventListener('error', this.onErrorBound);
    for (const job of this.pending.values()) {
      job.resolve(null);
    }
    this.pending.clear();
    this.latestVersionByCaller.clear();
    this.cache.clear();
    this.worker.terminate();
  }

  private getCached(cacheKey: string, code: string): CachedHighlight | undefined {
    const hit = this.cache.get(cacheKey);
    if (hit && hit.code === code) {
      this.cache.delete(cacheKey);
      this.cache.set(cacheKey, hit);
      return hit;
    }
    return undefined;
  }

  private setCached(cacheKey: string, entry: CachedHighlight): void {
    if (this.cache.has(cacheKey)) {
      this.cache.delete(cacheKey);
    } else if (this.cache.size >= MAX_HIGHLIGHT_CACHE) {
      const oldest = this.cache.keys().next().value;
      if (oldest !== undefined) this.cache.delete(oldest);
    }
    this.cache.set(cacheKey, entry);
  }

  private handleWorkerMessage(res: ShikiHighlightResponse): void {
    const job = this.pending.get(res.jobId);
    if (!job) return;
    this.pending.delete(res.jobId);

    this.setCached(job.cacheKey, {
      code: job.code,
      html: res.html,
      fallback: res.fallback,
    });

    if (!this.isResponseFresh(res, job.callerId)) {
      job.resolve(null);
      return;
    }
    job.resolve(res);
  }
}
