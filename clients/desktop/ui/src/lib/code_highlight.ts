const KEYWORDS = new Set([
  'async', 'await', 'break', 'case', 'catch', 'class', 'const', 'continue', 'default', 'defer',
  'delete', 'do', 'elif', 'else', 'enum', 'export', 'extends', 'extern', 'false', 'finally',
  'fn', 'for', 'from', 'func', 'function', 'goto', 'if', 'impl', 'import', 'in', 'inline',
  'interface', 'let', 'match', 'mut', 'namespace', 'new', 'null', 'nullptr', 'package',
  'private', 'protected', 'pub', 'public', 'readonly', 'return', 'select', 'sizeof', 'static',
  'struct', 'switch', 'template', 'this', 'throw', 'true', 'try', 'type', 'typedef', 'typeof',
  'union', 'unsigned', 'using', 'var', 'void', 'volatile', 'where', 'while', 'yield',
  'SELECT', 'FROM', 'WHERE', 'INSERT', 'INTO', 'UPDATE', 'DELETE', 'CREATE', 'TABLE', 'INDEX',
  'JOIN', 'LEFT', 'RIGHT', 'INNER', 'ORDER', 'BY', 'GROUP', 'LIMIT', 'VALUES', 'SET', 'AND', 'OR',
]);

const TYPES = new Set([
  'any', 'bool', 'boolean', 'byte', 'char', 'double', 'f32', 'f64', 'float', 'i32', 'i64',
  'int', 'int32_t', 'int64_t', 'long', 'never', 'number', 'object', 'short', 'size_t',
  'string', 'str', 'u32', 'u64', 'uint32_t', 'uint64_t', 'unknown', 'usize', 'Array', 'Map',
  'Promise', 'Record', 'Set', 'Uint8Array', 'Vec',
]);

const TOKEN_RE =
  /(\/\/[^\n]*|\/\*[\s\S]*?\*\/|#[^\n]*|"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'|`(?:\\.|[^`\\])*`|\b0x[0-9a-fA-F]+\b|\b\d+(?:\.\d+)?\b|\b[A-Za-z_][A-Za-z0-9_]*\b)/g;

function escapeHtml(raw: string): string {
  return raw
    .replace(/&/g, '&amp;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;');
}

export function highlightCodeToHtml(rawCode: string, _lang?: string): string {
  if (!rawCode) return '';
  let out = '';
  let lastIdx = 0;
  TOKEN_RE.lastIndex = 0;
  let match: RegExpExecArray | null;
  while ((match = TOKEN_RE.exec(rawCode)) !== null) {
    if (match.index > lastIdx) {
      out += escapeHtml(rawCode.slice(lastIdx, match.index));
    }
    const tok = match[0];
    const esc = escapeHtml(tok);
    if (tok.startsWith('//') || tok.startsWith('/*') || tok.startsWith('#')) {
      out += `<span class="bf-tok-com">${esc}</span>`;
    } else if (tok.startsWith('"') || tok.startsWith("'") || tok.startsWith('`')) {
      out += `<span class="bf-tok-str">${esc}</span>`;
    } else if (/^\d/.test(tok)) {
      out += `<span class="bf-tok-num">${esc}</span>`;
    } else if (KEYWORDS.has(tok)) {
      out += `<span class="bf-tok-kw">${esc}</span>`;
    } else if (TYPES.has(tok)) {
      out += `<span class="bf-tok-type">${esc}</span>`;
    } else {
      const nextChar = rawCode[match.index + tok.length];
      if (nextChar === '(') {
        out += `<span class="bf-tok-fn">${esc}</span>`;
      } else {
        out += esc;
      }
    }
    lastIdx = match.index + tok.length;
  }
  if (lastIdx < rawCode.length) {
    out += escapeHtml(rawCode.slice(lastIdx));
  }
  return out;
}
