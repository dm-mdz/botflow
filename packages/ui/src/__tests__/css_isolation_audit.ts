/**
 * Permanent CSS Isolation Audit & Gate Engine (T4-R2-S1 / #41876).
 *
 * Catches three structural CSS regressions:
 *  1) Cross-file bare class collisions (same `.class` defined as a rule subject in >=2 `.css` files)
 *  2) `:global(` syntax leaked into plain `.css` files (invalid outside Svelte `<style>`)
 *  3) Orphaned Svelte `<style>` scoped classes (declared in `<style>` with zero references in template/script)
 *
 * Exports `assertZeroCssCollisionsAndOrphans` for the T4-INT live repo gate.
 */
import fs from 'node:fs';
import path from 'node:path';

export interface VirtualSourceFile {
  readonly path: string;
  readonly content: string;
}

export interface CssClassOccurrence {
  readonly file: string;
  readonly line: number;
  readonly selector: string;
}

export interface BareClassCollision {
  readonly className: string;
  readonly occurrences: readonly CssClassOccurrence[];
}

export interface GlobalInCssViolation {
  readonly file: string;
  readonly line: number;
  readonly snippet: string;
}

export interface OrphanedSvelteStyleViolation {
  readonly file: string;
  readonly line: number;
  readonly className: string;
  readonly selector: string;
}

export interface CssIsolationAuditReport {
  readonly ok: boolean;
  readonly cssFilesScanned: number;
  readonly svelteFilesScanned: number;
  readonly bareClassCollisions: readonly BareClassCollision[];
  readonly globalInCssViolations: readonly GlobalInCssViolation[];
  readonly orphanedSvelteStyles: readonly OrphanedSvelteStyleViolation[];
}

export interface CssIsolationAuditOptions {
  readonly allowedSharedClasses?: ReadonlySet<string>;
  readonly ignorePathPatterns?: readonly RegExp[];
}

const DEFAULT_IGNORE_DIRS = new Set(['node_modules', 'dist', '.git', '__tests__', 'coverage']);
const AT_RULE_WITH_NESTED_RULES = /^@(media|supports|container|layer|document|scope)\b/i;
const AT_RULE_SKIP_BLOCK = /^@(keyframes|-webkit-keyframes|font-face|property|page|counter-style)\b/i;

function stripCssCommentsPreserveNewlines(src: string): string {
  return src.replace(/\/\*[\s\S]*?\*\//g, (match) => match.replace(/[^\n]/g, ' '));
}

function lineNumberAt(src: string, index: number): number {
  let line = 1;
  for (let i = 0; i < index && i < src.length; i += 1) {
    if (src.charCodeAt(i) === 10) line += 1;
  }
  return line;
}

interface ExtractedSelectorRule {
  readonly selector: string;
  readonly line: number;
}

function extractCssRuleSelectors(rawCss: string): ExtractedSelectorRule[] {
  const cleaned = stripCssCommentsPreserveNewlines(rawCss);
  const results: ExtractedSelectorRule[] = [];

  function walkBlock(startIdx: number, endIdx: number): void {
    let i = startIdx;
    let stmtStart = startIdx;
    let inString: string | null = null;
    let parenDepth = 0;

    while (i < endIdx) {
      const ch = cleaned[i];
      if (inString) {
        if (ch === '\\') {
          i += 2;
          continue;
        }
        if (ch === inString) inString = null;
        i += 1;
        continue;
      }
      if (ch === '"' || ch === "'") {
        inString = ch;
        i += 1;
        continue;
      }
      if (ch === '(') {
        parenDepth += 1;
        i += 1;
        continue;
      }
      if (ch === ')' && parenDepth > 0) {
        parenDepth -= 1;
        i += 1;
        continue;
      }
      if (parenDepth === 0 && ch === ';') {
        stmtStart = i + 1;
        i += 1;
        continue;
      }
      if (parenDepth === 0 && ch === '{') {
        const preludeRaw = cleaned.slice(stmtStart, i);
        const preludeTrimmed = preludeRaw.trim();
        const leadingWsLen = preludeRaw.length - preludeRaw.trimStart().length;
        const ruleLine = lineNumberAt(cleaned, stmtStart + leadingWsLen);

        let depth = 1;
        let j = i + 1;
        let innerStr: string | null = null;
        while (j < endIdx && depth > 0) {
          const c = cleaned[j];
          if (innerStr) {
            if (c === '\\') {
              j += 2;
              continue;
            }
            if (c === innerStr) innerStr = null;
          } else if (c === '"' || c === "'") {
            innerStr = c;
          } else if (c === '{') {
            depth += 1;
          } else if (c === '}') {
            depth -= 1;
          }
          j += 1;
        }
        const blockEnd = j - 1;

        if (preludeTrimmed.startsWith('@')) {
          if (AT_RULE_WITH_NESTED_RULES.test(preludeTrimmed)) {
            walkBlock(i + 1, blockEnd);
          } else if (!AT_RULE_SKIP_BLOCK.test(preludeTrimmed)) {
            // Unknown at-rule: skip safely
          }
        } else if (preludeTrimmed.length > 0) {
          const selectors = splitTopLevelCommas(preludeTrimmed);
          for (const sel of selectors) {
            const trimmed = sel.trim();
            if (trimmed) {
              results.push({ selector: trimmed, line: ruleLine });
            }
          }
        }

        i = j;
        stmtStart = j;
        continue;
      }
      i += 1;
    }
  }

  walkBlock(0, cleaned.length);
  return results;
}

function splitTopLevelCommas(selectorList: string): string[] {
  const out: string[] = [];
  let depth = 0;
  let bracket = 0;
  let inStr: string | null = null;
  let start = 0;
  for (let i = 0; i < selectorList.length; i += 1) {
    const ch = selectorList[i];
    if (inStr) {
      if (ch === '\\') {
        i += 1;
        continue;
      }
      if (ch === inStr) inStr = null;
      continue;
    }
    if (ch === '"' || ch === "'") {
      inStr = ch;
    } else if (ch === '(') {
      depth += 1;
    } else if (ch === ')' && depth > 0) {
      depth -= 1;
    } else if (ch === '[') {
      bracket += 1;
    } else if (ch === ']' && bracket > 0) {
      bracket -= 1;
    } else if (ch === ',' && depth === 0 && bracket === 0) {
      out.push(selectorList.slice(start, i));
      start = i + 1;
    }
  }
  out.push(selectorList.slice(start));
  return out;
}

function stripFunctionalPseudo(selector: string, fnName: string): string {
  const token = `:${fnName}(`;
  let out = '';
  let i = 0;
  while (i < selector.length) {
    if (selector.slice(i, i + token.length).toLowerCase() === token) {
      let j = i + token.length;
      let depth = 1;
      while (j < selector.length && depth > 0) {
        if (selector[j] === '(') depth += 1;
        else if (selector[j] === ')') depth -= 1;
        j += 1;
      }
      out += ' ';
      i = j;
    } else {
      out += selector[i];
      i += 1;
    }
  }
  return out;
}

function stripAttributeSelectors(selector: string): string {
  return selector.replace(/\[[^\]]*\]/g, ' ');
}

/**
 * Extracts bare top-level class names from a single CSS selector.
 * A class is considered a "bare class" when the selector has NO ancestor combinator
 * (i.e. `.foo`, `.foo:hover`, `.foo.is-active`, `.foo::before`), which defines global
 * styles on `.foo` directly and will collide if defined in another CSS file.
 */
function extractBareClassesFromSelector(selector: string): string[] {
  const noGlobal = stripFunctionalPseudo(selector, 'global');
  const noNot = stripFunctionalPseudo(noGlobal, 'not');
  const noAttr = stripAttributeSelectors(noNot);
  // If selector has combinators (space, >, +, ~), it is scoped under an ancestor; check standalone compound only
  const normalized = noAttr.replace(/\s*([>+~])\s*/g, ' $1 ').trim();
  if (!normalized || /[\s>+~]/.test(normalized)) {
    return [];
  }
  const withoutPseudos = normalized.replace(/:{1,2}[a-zA-Z-]+(\([^)]*\))?/g, '');
  const classes: string[] = [];
  const re = /\.([a-zA-Z_-][a-zA-Z0-9_-]*)/g;
  let m: RegExpExecArray | null;
  while ((m = re.exec(withoutPseudos)) !== null) {
    classes.push(m[1]);
  }
  // If compound like `.bf-card.is-active`, the primary class is the first class (`.bf-card`)
  // while `.is-active` is a state modifier; record the primary bare class.
  return classes.length > 0 ? [classes[0]] : [];
}

function extractLocalClassesFromSvelteSelector(selector: string): string[] {
  const noGlobal = stripFunctionalPseudo(selector, 'global');
  const noAttr = stripAttributeSelectors(noGlobal);
  const classes: string[] = [];
  const re = /\.([a-zA-Z_-][a-zA-Z0-9_-]*)/g;
  let m: RegExpExecArray | null;
  while ((m = re.exec(noAttr)) !== null) {
    classes.push(m[1]);
  }
  return classes;
}

function findGlobalInCssViolations(file: string, content: string): GlobalInCssViolation[] {
  const cleaned = stripCssCommentsPreserveNewlines(content);
  const violations: GlobalInCssViolation[] = [];
  const re = /:global\s*\(/g;
  let m: RegExpExecArray | null;
  while ((m = re.exec(cleaned)) !== null) {
    const line = lineNumberAt(cleaned, m.index);
    const lineText = content.split(/\r?\n/)[line - 1]?.trim() ?? ':global(';
    violations.push({ file, line, snippet: lineText.slice(0, 120) });
  }
  return violations;
}

function escapeRegExp(s: string): string {
  return s.replace(/[.*+?^${}()|[\]\\]/g, '\\$&');
}

function isClassReferencedInSvelteBody(bodyWithoutStyle: string, className: string): boolean {
  // Check exact token match (handles class="foo bar", class:foo={...}, 'foo', `prefix-${x}` or `foo`)
  const tokenRe = new RegExp(`(?<![a-zA-Z0-9_-])${escapeRegExp(className)}(?![a-zA-Z0-9_-])`);
  if (tokenRe.test(bodyWithoutStyle)) return true;
  // Also allow Svelte/JS dynamic prefix interpolations like `bf-chip-${variant}`, `bf-pos-{idx}`, `is-{tone}`
  const parts = className.split('-');
  for (let cut = parts.length - 1; cut >= 1; cut -= 1) {
    const prefix = `${parts.slice(0, cut).join('-')}-`;
    const dynRe = new RegExp(`(?<![a-zA-Z0-9_-])${escapeRegExp(prefix)}\\$?\\{`);
    if (dynRe.test(bodyWithoutStyle)) return true;
  }
  return false;
}

function findOrphanedSvelteStyles(file: string, content: string): OrphanedSvelteStyleViolation[] {
  const styleBlockRe = /<style\b[^>]*>([\s\S]*?)<\/style>/gi;
  const styleBlocks: { css: string; offset: number }[] = [];
  let match: RegExpExecArray | null;
  while ((match = styleBlockRe.exec(content)) !== null) {
    const openTagEnd = content.indexOf('>', match.index) + 1;
    styleBlocks.push({ css: match[1], offset: openTagEnd });
  }
  if (styleBlocks.length === 0) return [];

  const bodyWithoutStyle = content.replace(/<style\b[^>]*>[\s\S]*?<\/style>/gi, '');
  const violations: OrphanedSvelteStyleViolation[] = [];
  const seen = new Set<string>();

  for (const block of styleBlocks) {
    const baseLine = lineNumberAt(content, block.offset) - 1;
    const rules = extractCssRuleSelectors(block.css);
    for (const rule of rules) {
      const classes = extractLocalClassesFromSvelteSelector(rule.selector);
      for (const cls of classes) {
        if (seen.has(cls)) continue;
        if (!isClassReferencedInSvelteBody(bodyWithoutStyle, cls)) {
          seen.add(cls);
          violations.push({
            file,
            line: baseLine + rule.line,
            className: cls,
            selector: rule.selector,
          });
        }
      }
    }
  }
  return violations;
}

function collectSourceFiles(
  rootDir: string,
  ignorePatterns: readonly RegExp[] = [],
): VirtualSourceFile[] {
  const files: VirtualSourceFile[] = [];
  function walk(dir: string): void {
    for (const entry of fs.readdirSync(dir, { withFileTypes: true })) {
      if (entry.isDirectory()) {
        if (DEFAULT_IGNORE_DIRS.has(entry.name)) continue;
        walk(path.join(dir, entry.name));
        continue;
      }
      if (!entry.name.endsWith('.css') && !entry.name.endsWith('.svelte')) continue;
      const abs = path.join(dir, entry.name);
      const rel = path.relative(rootDir, abs).split(path.sep).join('/');
      if (ignorePatterns.some((re) => re.test(rel))) continue;
      files.push({ path: rel, content: fs.readFileSync(abs, 'utf8') });
    }
  }
  walk(rootDir);
  files.sort((a, b) => a.path.localeCompare(b.path));
  return files;
}

export function auditFilesForCssIsolation(
  files: readonly VirtualSourceFile[],
  opts: CssIsolationAuditOptions = {},
): CssIsolationAuditReport {
  const allowed = opts.allowedSharedClasses ?? new Set<string>();
  const classToOccurrences = new Map<string, CssClassOccurrence[]>();
  const globalInCssViolations: GlobalInCssViolation[] = [];
  const orphanedSvelteStyles: OrphanedSvelteStyleViolation[] = [];
  let cssFilesScanned = 0;
  let svelteFilesScanned = 0;

  for (const file of files) {
    if (file.path.endsWith('.css')) {
      cssFilesScanned += 1;
      globalInCssViolations.push(...findGlobalInCssViolations(file.path, file.content));
      const rules = extractCssRuleSelectors(file.content);
      const recordedInFile = new Set<string>();
      for (const rule of rules) {
        for (const cls of extractBareClassesFromSelector(rule.selector)) {
          if (allowed.has(cls) || recordedInFile.has(cls)) continue;
          recordedInFile.add(cls);
          const list = classToOccurrences.get(cls) ?? [];
          list.push({ file: file.path, line: rule.line, selector: rule.selector });
          classToOccurrences.set(cls, list);
        }
      }
    } else if (file.path.endsWith('.svelte')) {
      svelteFilesScanned += 1;
      orphanedSvelteStyles.push(...findOrphanedSvelteStyles(file.path, file.content));
    }
  }

  const bareClassCollisions: BareClassCollision[] = [];
  for (const [className, occurrences] of classToOccurrences.entries()) {
    const uniqueFiles = new Set(occurrences.map((o) => o.file));
    if (uniqueFiles.size >= 2) {
      bareClassCollisions.push({ className, occurrences });
    }
  }
  bareClassCollisions.sort((a, b) => a.className.localeCompare(b.className));

  return {
    ok:
      bareClassCollisions.length === 0 &&
      globalInCssViolations.length === 0 &&
      orphanedSvelteStyles.length === 0,
    cssFilesScanned,
    svelteFilesScanned,
    bareClassCollisions,
    globalInCssViolations,
    orphanedSvelteStyles,
  };
}

export function auditCssIsolation(
  rootDir: string,
  opts: CssIsolationAuditOptions = {},
): CssIsolationAuditReport {
  const files = collectSourceFiles(rootDir, opts.ignorePathPatterns);
  return auditFilesForCssIsolation(files, opts);
}

/**
 * Hard live-repo gate exported for T4-INT (`#41852` R2):
 * Throws with a detailed breakdown if ANY cross-file bare class collision,
 * `:global(` in plain `.css`, or orphaned Svelte `<style>` class exists.
 */
export function assertZeroCssCollisionsAndOrphans(
  rootDir: string,
  opts: CssIsolationAuditOptions = {},
): CssIsolationAuditReport {
  const report = auditCssIsolation(rootDir, opts);
  if (!report.ok) {
    const parts: string[] = [];
    if (report.bareClassCollisions.length > 0) {
      const sample = report.bareClassCollisions
        .slice(0, 15)
        .map((c) => `.${c.className} -> [${c.occurrences.map((o) => `${o.file}:${o.line}`).join(', ')}]`)
        .join('\n  ');
      parts.push(`Cross-file bare class collisions (${report.bareClassCollisions.length}):\n  ${sample}`);
    }
    if (report.globalInCssViolations.length > 0) {
      const sample = report.globalInCssViolations
        .slice(0, 15)
        .map((v) => `${v.file}:${v.line}: ${v.snippet}`)
        .join('\n  ');
      parts.push(`:global() in plain .css files (${report.globalInCssViolations.length}):\n  ${sample}`);
    }
    if (report.orphanedSvelteStyles.length > 0) {
      const sample = report.orphanedSvelteStyles
        .slice(0, 15)
        .map((v) => `${v.file}:${v.line}: .${v.className} (${v.selector})`)
        .join('\n  ');
      parts.push(`Orphaned Svelte <style> classes (${report.orphanedSvelteStyles.length}):\n  ${sample}`);
    }
    throw new Error(`CSS Isolation Gate FAILED:\n${parts.join('\n')}`);
  }
  return report;
}

/**
 * Scoped slice helper: audits that `targetRelativeFiles` introduce 0 collisions with any
 * `.css` file in `rootDir`, 0 `:global(` in `.css`, and 0 orphaned Svelte styles.
 */
export function assertTargetFilesZeroCssIssues(
  rootDir: string,
  targetRelativeFiles: readonly string[],
): {
  readonly collisionsInvolvingTargets: readonly BareClassCollision[];
  readonly globalInCssInTargets: readonly GlobalInCssViolation[];
  readonly orphansInTargets: readonly OrphanedSvelteStyleViolation[];
} {
  const targetSet = new Set(targetRelativeFiles.map((f) => f.split(path.sep).join('/')));
  const report = auditCssIsolation(rootDir);
  const collisionsInvolvingTargets = report.bareClassCollisions.filter((c) =>
    c.occurrences.some((o) => targetSet.has(o.file)),
  );
  const globalInCssInTargets = report.globalInCssViolations.filter((v) => targetSet.has(v.file));
  const orphansInTargets = report.orphanedSvelteStyles.filter((v) => targetSet.has(v.file));
  if (
    collisionsInvolvingTargets.length > 0 ||
    globalInCssInTargets.length > 0 ||
    orphansInTargets.length > 0
  ) {
    throw new Error(
      `Slice CSS Isolation FAILED: collisions=${JSON.stringify(collisionsInvolvingTargets)}, global=${JSON.stringify(globalInCssInTargets)}, orphans=${JSON.stringify(orphansInTargets)}`,
    );
  }
  return { collisionsInvolvingTargets, globalInCssInTargets, orphansInTargets };
}

export const auditUiCssIsolation = auditCssIsolation;
