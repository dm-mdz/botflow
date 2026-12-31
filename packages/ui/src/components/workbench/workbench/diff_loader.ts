import { callFilesRpc } from '../../../bindings/actions/files_rpc_actions';

export interface DiffHunkItem {
  id: string;
  filePath: string;
  header: string;
  patch: string;
  staged: boolean;
  untracked?: boolean;
}

export interface DiffLoadResult {
  hunks: DiffHunkItem[];
  emptyReason: string;
}

const DEFAULT_EMPTY_REASON = '当前目录未检测到 Git 仓库或无改动';

/**
 * Parse unified `git diff` output into stageable per-hunk items.
 */
export function parseGitDiffToHunks(diffOutput: string, staged: boolean): DiffHunkItem[] {
  if (!diffOutput.trim()) return [];
  const lines = diffOutput.split(/\r?\n/);
  const hunks: DiffHunkItem[] = [];

  let currentFile = '';
  let fileHeaders: string[] = [];
  let hunkHeader = '';
  let hunkLines: string[] = [];
  let hunkIndex = 0;

  const flushHunk = (): void => {
    if (!currentFile || !hunkHeader) return;
    const prefix =
      fileHeaders.length > 0 ? fileHeaders : [`--- a/${currentFile}`, `+++ b/${currentFile}`];
    const patch = [...prefix, hunkHeader, ...hunkLines].join('\n') + '\n';
    hunks.push({
      id: `${staged ? 'staged' : 'unstaged'}:${currentFile}:${hunkIndex}`,
      filePath: currentFile,
      header: hunkHeader,
      patch,
      staged,
    });
    hunkIndex += 1;
    hunkHeader = '';
    hunkLines = [];
  };

  for (const line of lines) {
    if (line.startsWith('diff --git ')) {
      flushHunk();
      const match = /^diff --git a\/(.+?) b\/(.+)$/.exec(line);
      currentFile = match?.[2] ?? '';
      fileHeaders = [];
      hunkIndex = 0;
      continue;
    }
    if (line.startsWith('--- ') || line.startsWith('+++ ')) {
      if (line.startsWith('+++ b/')) {
        currentFile = line.slice(6).trim() || currentFile;
      }
      if (!hunkHeader) {
        fileHeaders.push(line);
      }
      continue;
    }
    if (line.startsWith('@@ ')) {
      flushHunk();
      hunkHeader = line;
      hunkLines = [];
      continue;
    }
    if (hunkHeader) {
      hunkLines.push(line);
    }
  }
  flushHunk();
  return hunks;
}

/**
 * Parse `git status --porcelain` lines for files not covered by unified diff (e.g. untracked files).
 */
export function parseGitStatusEntries(
  statusOutput: string,
  coveredPaths: ReadonlySet<string>,
): DiffHunkItem[] {
  if (!statusOutput.trim()) return [];
  const out: DiffHunkItem[] = [];
  const lines = statusOutput.split(/\r?\n/);
  for (let i = 0; i < lines.length; i += 1) {
    const raw = lines[i] ?? '';
    if (raw.length < 4) continue;
    const code = raw.slice(0, 2);
    const filePath = raw.slice(3).trim();
    if (!filePath || coveredPaths.has(filePath)) continue;
    const staged = code[0] !== ' ' && code[0] !== '?';
    const untracked = code === '??';
    out.push({
      id: `status:${filePath}:${i}`,
      filePath,
      header: untracked ? '未跟踪新文件 (??)' : `status ${code.trim() || 'M'}`,
      patch: untracked ? '' : `${code} ${filePath}`,
      staged,
      ...(untracked ? { untracked: true } : {}),
    });
  }
  return out;
}

export async function loadGitDiffHunks(repoDir: string, projId?: number): Promise<DiffLoadResult> {
  const trimmed = repoDir.trim();
  if (!trimmed && !projId) {
    return { hunks: [], emptyReason: DEFAULT_EMPTY_REASON };
  }
  const baseParams: Record<string, unknown> = {
    ...(trimmed ? { repo_dir: trimmed, work_dir: trimmed } : {}),
    ...(projId && projId > 0 ? { proj_id: projId } : {}),
  };
  try {
    const [statusRes, unstagedRes, stagedRes] = await Promise.allSettled([
      callFilesRpc<{
        ok?: boolean;
        output?: string;
        files?: Array<string | { path?: string; file_path?: string; xy?: string; status?: string }>;
      }>('tool.git.status', baseParams),
      callFilesRpc<{ ok?: boolean; output?: string; diff?: string; patch?: string }>('tool.git.diff', {
        ...baseParams,
        cached: false,
      }),
      callFilesRpc<{ ok?: boolean; output?: string; diff?: string; patch?: string }>('tool.git.diff', {
        ...baseParams,
        cached: true,
      }),
    ]);

    const allRejected =
      statusRes.status === 'rejected' &&
      unstagedRes.status === 'rejected' &&
      stagedRes.status === 'rejected';
    if (allRejected) {
      return { hunks: [], emptyReason: DEFAULT_EMPTY_REASON };
    }

    const unstagedOut =
      unstagedRes.status === 'fulfilled'
        ? (unstagedRes.value?.output ?? unstagedRes.value?.diff ?? unstagedRes.value?.patch ?? '')
        : '';
    const stagedOut =
      stagedRes.status === 'fulfilled'
        ? (stagedRes.value?.output ?? stagedRes.value?.diff ?? stagedRes.value?.patch ?? '')
        : '';
    let statusOut = statusRes.status === 'fulfilled' ? (statusRes.value?.output ?? '') : '';
    if (!statusOut && statusRes.status === 'fulfilled' && Array.isArray(statusRes.value?.files)) {
      statusOut = statusRes.value.files
        .map((f) => {
          if (typeof f === 'string') return ` M ${f}`;
          const p = String(f?.path ?? f?.file_path ?? '').trim();
          if (!p) return '';
          const xyRaw = String(f?.xy ?? f?.status ?? ' M');
          const xy = xyRaw.length >= 2 ? xyRaw.slice(0, 2) : ` ${xyRaw || 'M'}`;
          return `${xy} ${p}`;
        })
        .filter(Boolean)
        .join('\n');
    }

    const unstagedHunks = parseGitDiffToHunks(unstagedOut, false);
    const stagedHunks = parseGitDiffToHunks(stagedOut, true);
    const covered = new Set<string>([
      ...unstagedHunks.map((h) => h.filePath),
      ...stagedHunks.map((h) => h.filePath),
    ]);
    const extraStatus = parseGitStatusEntries(statusOut, covered);

    return {
      hunks: [...unstagedHunks, ...stagedHunks, ...extraStatus],
      emptyReason: DEFAULT_EMPTY_REASON,
    };
  } catch {
    return { hunks: [], emptyReason: DEFAULT_EMPTY_REASON };
  }
}
