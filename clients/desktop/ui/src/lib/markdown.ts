import DOMPurify from 'dompurify';
import { marked } from 'marked';
import { highlightCodeToHtml } from './code_highlight';

marked.setOptions({
  gfm: true,
  breaks: true,
});

const TABLE_BLOCK_RE = /<table\b[^>]*>[\s\S]*?<\/table>/gi;
const CODE_BLOCK_RE = /<pre><code(?:\s+class="language-([a-zA-Z0-9_+-]+)")?>([\s\S]*?)<\/code><\/pre>/gi;

function decodeHtmlEntities(encoded: string): string {
  return encoded
    .replace(/&lt;/g, '<')
    .replace(/&gt;/g, '>')
    .replace(/&quot;/g, '"')
    .replace(/&#39;/g, "'")
    .replace(/&amp;/g, '&');
}

/**
 * BF-267: Wrap sanitized Markdown HTML tables in `.bf-table-scroll`
 * so wide tables scroll horizontally without clipping chat bubbles.
 */
export function wrapTablesForHorizontalScroll(html: string): string {
  return html.replace(TABLE_BLOCK_RE, (tableHtml) => {
    return `<div class="bf-table-scroll">${tableHtml}</div>`;
  });
}

/**
 * Zero-CDN fenced code block syntax highlighting + CSP-safe copy button (no inline onclick).
 */
export function enhanceCodeBlocks(html: string): string {
  return html.replace(CODE_BLOCK_RE, (_full, langRaw: string | undefined, innerHtml: string) => {
    const lang = (langRaw || 'text').toLowerCase();
    const rawCode = decodeHtmlEntities(innerHtml);
    const highlighted = highlightCodeToHtml(rawCode, lang);
    return (
      `<div class="bf-code-block" data-lang="${lang}">` +
      `<div class="bf-code-head">` +
      `<span class="bf-code-lang">${lang}</span>` +
      `<button type="button" class="bf-code-copy-btn" data-bf-copy-code="1">复制代码</button>` +
      `</div>` +
      `<pre><code class="language-${lang}">${highlighted}</code></pre>` +
      `</div>`
    );
  });
}

export function renderSafeMarkdown(markdownText: string): string {
  if (!markdownText) return '';
  const rawHtml = marked.parse(markdownText, { async: false });
  const sanitized = DOMPurify.sanitize(typeof rawHtml === 'string' ? rawHtml : '', {
    USE_PROFILES: { html: true },
    FORBID_TAGS: ['script', 'style', 'iframe', 'object', 'embed', 'form'],
    FORBID_ATTR: ['onerror', 'onload', 'onclick', 'onmouseover'],
  });
  return enhanceCodeBlocks(wrapTablesForHorizontalScroll(sanitized));
}
