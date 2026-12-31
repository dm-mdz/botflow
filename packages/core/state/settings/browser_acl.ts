/**
 * Pure L1 settings domain browser ACL types and row normalizer.
 */

export type BrowserAclMode = 'whitelist' | 'blacklist';

export interface BrowserAclRule {
  id: number;
  projId: number;
  mode: BrowserAclMode;
  pattern: string;
  action: 'allow' | 'block';
  enabled: boolean;
}

export interface RawBrowserAclRow {
  id?: number;
  proj_id?: number;
  mode?: string;
  effect?: string;
  pattern?: string;
  enabled?: boolean;
  action?: string;
}

export function normalizeBrowserAclRules(
  rows: readonly RawBrowserAclRow[],
  fallbackProjId: number,
): BrowserAclRule[] {
  const pid = Number.isFinite(fallbackProjId) && fallbackProjId > 0 ? Math.trunc(fallbackProjId) : 0;
  return rows
    .filter((r): r is RawBrowserAclRow & { pattern: string } => typeof r.pattern === 'string' && r.pattern.length > 0)
    .map((r) => {
      const rawMode = typeof r.mode === 'string' ? r.mode.trim().toLowerCase() : '';
      const rawEffect = typeof r.effect === 'string' ? r.effect.trim().toLowerCase() : '';
      const isBlock =
        rawMode === 'blacklist' ||
        rawMode === 'deny' ||
        rawEffect === 'deny' ||
        (!rawMode && r.action === 'block');
      const isAllow =
        !isBlock &&
        (rawMode === 'whitelist' || rawMode === 'allow' || (!rawMode && r.action === 'allow'));
      const ruleId = typeof r.id === 'number' && Number.isSafeInteger(r.id) && r.id > 0 ? r.id : 0;
      const rowProjId =
        typeof r.proj_id === 'number' && Number.isSafeInteger(r.proj_id) && r.proj_id > 0
          ? r.proj_id
          : pid;
      return {
        id: ruleId,
        projId: rowProjId,
        mode: isAllow ? 'whitelist' : 'blacklist',
        pattern: r.pattern,
        action: isAllow ? 'allow' : 'block',
        enabled: r.enabled !== false,
      };
    });
}
