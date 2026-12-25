import fs from 'node:fs';
import path from 'node:path';

export const FORBIDDEN_MINGW_DLLS = ['libgcc_s_seh-1.dll', 'libwinpthread-1.dll', 'libstdc++-6.dll'] as const;
export interface MingwCheckResult {
  readonly ok: boolean; readonly missing: string[]; readonly forbiddenDlls: string[]; readonly binaryChecked: boolean;
}
export function scanBufferForForbiddenDlls(buf: Buffer): string[] {
  const lower = buf.toString('latin1').toLowerCase();
  return FORBIDDEN_MINGW_DLLS.filter((dll) => lower.includes(dll.toLowerCase()));
}
export function checkWindowsCoreStaticLinking(coreBinaryPath: string): MingwCheckResult {
  if (!fs.existsSync(coreBinaryPath)) return { ok: false, missing: [coreBinaryPath], forbiddenDlls: [], binaryChecked: false };
  const leaked = new Set<string>(scanBufferForForbiddenDlls(fs.readFileSync(coreBinaryPath)));
  const binDir = path.dirname(coreBinaryPath);
  for (const dll of FORBIDDEN_MINGW_DLLS) if (fs.existsSync(path.join(binDir, dll))) leaked.add(dll);
  const forbiddenDlls = Array.from(leaked);
  return { ok: forbiddenDlls.length === 0, missing: [], forbiddenDlls, binaryChecked: true };
}
