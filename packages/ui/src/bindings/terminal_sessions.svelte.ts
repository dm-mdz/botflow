export interface CachedTerminalSession {
  id: number;
  label: string;
  exited?: boolean;
}

export interface ProjectTerminalState {
  sessions: CachedTerminalSession[];
  activeTermId: number | null;
  nextSeq: number;
}

const projectCache = new Map<number, ProjectTerminalState>();

function normalizeKey(projId: number | null | undefined): number {
  return typeof projId === 'number' && Number.isFinite(projId) && projId > 0 ? projId : 0;
}

class TerminalSessionsStore {
  get(projId: number | null | undefined): ProjectTerminalState | null {
    const cached = projectCache.get(normalizeKey(projId));
    if (!cached) return null;
    return {
      sessions: cached.sessions.map((s) => ({ ...s })),
      activeTermId: cached.activeTermId,
      nextSeq: cached.nextSeq,
    };
  }

  save(projId: number | null | undefined, state: ProjectTerminalState): void {
    const key = normalizeKey(projId);
    if (state.sessions.length === 0) {
      projectCache.delete(key);
      return;
    }
    projectCache.set(key, {
      sessions: state.sessions.map((s) => ({ ...s })),
      activeTermId: state.activeTermId,
      nextSeq: state.nextSeq,
    });
  }

  markExited(projId: number | null | undefined, termId: number): void {
    const key = normalizeKey(projId);
    const cached = projectCache.get(key);
    if (!cached) return;
    cached.sessions = cached.sessions.map((s) => (s.id === termId ? { ...s, exited: true } : s));
  }

  clearProject(projId: number | null | undefined): void { projectCache.delete(normalizeKey(projId)); }
  resetAll(): void { projectCache.clear(); }
  reset(): void { projectCache.clear(); }
}

export const terminalSessionsStore = new TerminalSessionsStore();
