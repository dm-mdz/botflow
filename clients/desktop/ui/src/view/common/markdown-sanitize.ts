import DOMPurify from 'dompurify';
import {
  classifyLocalFile,
  normalizeLocalFileHref,
  parseLocalMediaImageUrl,
  toSafeLocalMediaPreviewUrl,
} from './local-media';

const ALLOWED_TAGS: string[] =
  'p br strong b em i del s code pre blockquote ul ol li h1 h2 h3 h4 h5 h6 a hr table thead tbody tr th td span div sup sub input img'.split(
    ' ',
  );
const ALLOWED_ATTR: string[] =
  'href title alt src class start type checked disabled colspan rowspan align loading data-code-key data-lang data-bf-local-path data-bf-local-img'.split(
    ' ',
  );
const FORBID_TAGS: string[] = 'script style iframe object embed form svg math link meta base'.split(
  ' ',
);
const FORBID_ATTR: string[] = 'style onerror onload onclick onmouseover onfocus onblur'.split(' ');

const HTTP_URI_RE = /^https?:\/\//i;
const SAFE_FILE_TOKEN_RE = /^\/file\/[A-Za-z0-9_-]+$/;
const SAFE_URI_REGEXP = /^(?:(?:https?|botflow|file):|[^a-z]|[a-z+.-]+(?:[^a-z+.-:]|$))/i;
const STRIP_CHECKBOX_ATTRS = ['src', 'href', 'title', 'name', 'id', 'alt', 'class'];

let hooksInstalled = false;

export function isSafeExternalUrl(raw: string): boolean {
  const trimmed = raw.trim();
  if (!HTTP_URI_RE.test(trimmed)) return false;
  try {
    const parsed = new URL(trimmed);
    return parsed.protocol === 'http:' || parsed.protocol === 'https:';
  } catch {
    return false;
  }
}

export function isSafeImageUrl(raw: string): boolean {
  const trimmed = raw.trim();
  if (!trimmed) return false;
  if (SAFE_FILE_TOKEN_RE.test(trimmed)) return true;
  if (parseLocalMediaImageUrl(trimmed)) return true;
  return isSafeExternalUrl(trimmed);
}

function sanitizeAnchorNode(el: Element): void {
  const rawLocalAttr = el.getAttribute('data-bf-local-path');
  if (rawLocalAttr !== null) {
    const validLocal = normalizeLocalFileHref(rawLocalAttr);
    if (!validLocal) {
      el.removeAttribute('data-bf-local-path');
      el.removeAttribute('href');
      return;
    }
    el.setAttribute('data-bf-local-path', validLocal);
    el.setAttribute('href', '#bf-local');
    el.setAttribute('class', 'bf-md-local-link');
    if (!el.getAttribute('title')) el.setAttribute('title', validLocal);
    return;
  }

  const href = el.getAttribute('href') ?? '';
  const localPath = normalizeLocalFileHref(href);
  if (localPath) {
    el.setAttribute('data-bf-local-path', localPath);
    el.setAttribute('href', '#bf-local');
    el.setAttribute('class', 'bf-md-local-link');
    if (!el.getAttribute('title')) el.setAttribute('title', localPath);
    return;
  }

  if (!isSafeExternalUrl(href)) {
    el.removeAttribute('href');
  } else {
    el.setAttribute('rel', 'noopener noreferrer');
  }
}

function sanitizeImageNode(el: Element): void {
  const src = el.getAttribute('src') ?? '';
  const fromLocalMedia = parseLocalMediaImageUrl(src);
  if (fromLocalMedia) {
    const safeUrl = toSafeLocalMediaPreviewUrl(fromLocalMedia);
    if (safeUrl) {
      el.setAttribute('src', safeUrl);
      el.setAttribute('data-bf-local-img', fromLocalMedia);
      el.setAttribute('class', 'bf-md-local-img');
      el.setAttribute('loading', 'lazy');
    } else {
      el.removeAttribute('src');
      el.setAttribute('data-bf-local-img', fromLocalMedia);
    }
    return;
  }

  const localPath = normalizeLocalFileHref(src);
  if (localPath && classifyLocalFile(localPath) === 'image') {
    const safeUrl = toSafeLocalMediaPreviewUrl(localPath);
    if (safeUrl) {
      el.setAttribute('src', safeUrl);
      el.setAttribute('data-bf-local-img', localPath);
      el.setAttribute('class', 'bf-md-local-img');
      el.setAttribute('loading', 'lazy');
    } else {
      el.removeAttribute('src');
      el.setAttribute('data-bf-local-img', localPath);
    }
    return;
  }

  el.removeAttribute('data-bf-local-img');
  if (!isSafeImageUrl(src)) {
    el.removeAttribute('src');
  }
}

function ensureSanitizerHooks(): void {
  if (hooksInstalled || typeof DOMPurify.addHook !== 'function') return;
  hooksInstalled = true;
  DOMPurify.addHook('afterSanitizeAttributes', (node) => {
    if (!('hasAttribute' in node) || typeof node.hasAttribute !== 'function') return;
    const el = node as Element;
    if (el.hasAttribute('style')) {
      el.removeAttribute('style');
    }
    if (el.tagName === 'INPUT') {
      const inputType = (el.getAttribute('type') ?? '').toLowerCase();
      if (inputType !== 'checkbox') {
        el.remove();
        return;
      }
      el.setAttribute('type', 'checkbox');
      el.setAttribute('disabled', '');
      for (const attr of STRIP_CHECKBOX_ATTRS) {
        el.removeAttribute(attr);
      }
      return;
    }
    if (el.tagName === 'A') {
      sanitizeAnchorNode(el);
      return;
    }
    if (el.tagName === 'IMG') {
      sanitizeImageNode(el);
      return;
    }
    el.removeAttribute('data-bf-local-path');
    el.removeAttribute('data-bf-local-img');
  });
}

const SANITIZE_BASE_CONFIG = {
  ALLOWED_TAGS,
  ALLOWED_ATTR,
  FORBID_TAGS,
  FORBID_ATTR,
  ALLOWED_URI_REGEXP: SAFE_URI_REGEXP,
  ALLOW_DATA_ATTR: false,
  RETURN_TRUSTED_TYPE: false as const,
};

let inertSanitizeDoc: Document | null = null;
let inertSanitizeRoot: HTMLDivElement | null = null;

function getInertSanitizeRoot(): HTMLDivElement | null {
  if (typeof document === 'undefined' || typeof document.implementation?.createHTMLDocument !== 'function') {
    return null;
  }
  if (!inertSanitizeDoc) {
    inertSanitizeDoc = document.implementation.createHTMLDocument('');
  }
  if (!inertSanitizeRoot) {
    inertSanitizeRoot = inertSanitizeDoc.createElement('div');
  }
  return inertSanitizeRoot;
}

/**
 * Sanitizes HTML strictly with ZERO `style` attribute, checkbox-only `<input>`,
 * validated `/file/<token>` or `file:///` local images, and safe links.
 * Reuses a single inert HTMLDocument via DOMPurify IN_PLACE so rendering dozens
 * of chat messages does not allocate detached DOMParser HTMLDocuments that later
 * trigger 150-200ms idle V8/Oilpan major GC sweeps.
 */
export function sanitizeStrictHtml(dirtyHtml: string): string {
  ensureSanitizerHooks();
  if (!dirtyHtml) return '';
  if (!dirtyHtml.includes('<')) {
    return DOMPurify.sanitize(dirtyHtml, SANITIZE_BASE_CONFIG);
  }
  const root = getInertSanitizeRoot();
  if (root) {
    try {
      root.innerHTML = dirtyHtml;
      DOMPurify.sanitize(root, { ...SANITIZE_BASE_CONFIG, IN_PLACE: true });
      const clean = root.innerHTML;
      root.textContent = '';
      return clean;
    } catch {
      inertSanitizeRoot = null;
      return DOMPurify.sanitize(dirtyHtml, SANITIZE_BASE_CONFIG);
    }
  }
  return DOMPurify.sanitize(dirtyHtml, SANITIZE_BASE_CONFIG);
}
