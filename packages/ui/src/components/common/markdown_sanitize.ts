import DOMPurify from 'dompurify';
import { getCoreEndpoints } from '../../app/host_platform_adapter';
import {
  classifyLocalFile,
  normalizeLocalFileHref,
  parseLocalMediaImageUrl,
  toSafeLocalMediaPreviewUrl,
} from './local_media_url';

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
const SAFE_FILE_TOKEN_RE = /^\/file\/[A-Za-z0-9_-]+(?:\?[A-Za-z0-9._~&=%+-]+)?$/;
const SAFE_RASTER_DATA_IMAGE_RE =
  /^data:image\/(?:png|jpeg|jpg|webp|gif);base64,[A-Za-z0-9+/=]+$/i;
const SAFE_URI_REGEXP =
  /^(?:(?:https?|botflow|file):|data:image\/(?:png|jpeg|jpg|webp|gif);base64,[A-Za-z0-9+/=]+$|[^a-z]|[a-z+.-]+(?:[^a-z+.-:]|$))/i;
const STRIP_CHECKBOX_ATTRS = ['src', 'href', 'title', 'name', 'id', 'alt', 'class'];

let hooksInstalled = false;

export function getNormalizedCoreApiBaseUrl(explicitBase?: string): string {
  let raw = explicitBase;
  if (raw === undefined) {
    try {
      raw = getCoreEndpoints().apiBaseUrl;
    } catch {
      raw = '';
    }
  }
  const trimmed = (raw ?? '').trim();
  if (!trimmed || !HTTP_URI_RE.test(trimmed)) return '';
  try {
    const parsed = new URL(trimmed);
    if (parsed.protocol !== 'http:' && parsed.protocol !== 'https:') return '';
    const cleanPath = parsed.pathname.replace(/\/+$/, '');
    return `${parsed.origin}${cleanPath}`;
  } catch {
    return '';
  }
}

export function resolveCoreFileTokenUrl(raw: string, explicitBase?: string): string {
  const trimmed = raw.trim();
  if (!SAFE_FILE_TOKEN_RE.test(trimmed)) return trimmed;
  const base = getNormalizedCoreApiBaseUrl(explicitBase);
  return base ? `${base}${trimmed}` : trimmed;
}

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
  if (SAFE_RASTER_DATA_IMAGE_RE.test(trimmed)) return true;
  if (parseLocalMediaImageUrl(trimmed)) return true;
  return isSafeExternalUrl(trimmed);
}

function sanitizeAnchorNode(el: Element): void {
  el.removeAttribute('src');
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
  el.removeAttribute('href');
  const src = el.getAttribute('src') ?? '';
  const fromLocal = parseLocalMediaImageUrl(src);
  const localNorm = fromLocal ? null : normalizeLocalFileHref(src);
  const localImg = fromLocal ?? (localNorm && classifyLocalFile(localNorm) === 'image' ? localNorm : null);
  if (localImg) {
    const safeUrl = toSafeLocalMediaPreviewUrl(localImg);
    el.setAttribute('data-bf-local-img', localImg);
    el.setAttribute('class', 'bf-md-local-img');
    if (safeUrl) {
      el.setAttribute('src', safeUrl);
      el.setAttribute('loading', 'lazy');
    } else {
      el.removeAttribute('src');
    }
    return;
  }

  el.removeAttribute('data-bf-local-img');
  if (!isSafeImageUrl(src)) {
    el.removeAttribute('src');
    return;
  }
  const trimmed = src.trim();
  const resolved = SAFE_FILE_TOKEN_RE.test(trimmed) ? resolveCoreFileTokenUrl(trimmed) : trimmed;
  if (resolved !== src) el.setAttribute('src', resolved);
}

function ensureSanitizerHooks(): void {
  if (hooksInstalled || typeof DOMPurify.addHook !== 'function') return;
  hooksInstalled = true;
  DOMPurify.addHook('afterSanitizeAttributes', (node) => {
    if (!('hasAttribute' in node) || typeof node.hasAttribute !== 'function') return;
    const el = node as Element;
    if (el.hasAttribute('style')) el.removeAttribute('style');
    if (el.tagName === 'INPUT') {
      if ((el.getAttribute('type') ?? '').toLowerCase() !== 'checkbox') return el.remove();
      el.setAttribute('type', 'checkbox');
      el.setAttribute('disabled', '');
      for (const attr of STRIP_CHECKBOX_ATTRS) el.removeAttribute(attr);
      return;
    }
    if (el.tagName === 'A') return sanitizeAnchorNode(el);
    if (el.tagName === 'IMG') return sanitizeImageNode(el);
    el.removeAttribute('src');
    el.removeAttribute('href');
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
