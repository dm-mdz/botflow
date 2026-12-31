/**
 * Reactive App-layer approval deep-link selection & in-app notification fallback store (T3-R3-S2 / Q2).
 * Persists tapped approval ID across COLD launch before todosStore hydrates and drives WARM focus.
 */

export interface InAppNotifFallbackNotice {
  readonly reason: 'unsupported_on_host' | 'permission_denied';
  readonly approvalId: string;
  readonly title: string;
  readonly atMs: number;
}

export type ApprovalRouteListener = (approvalId: string | null) => void;

class ApprovalSelectionState {
  selectedApprovalId = $state<string | null>(null);
  selectionSeq = $state<number>(0);
  notifFallbackNotice = $state<InAppNotifFallbackNotice | null>(null);
  private readonly routeListeners = new Set<ApprovalRouteListener>();

  get pendingApprovalId(): string | null {
    return this.selectedApprovalId;
  }

  get hasRouteListeners(): boolean {
    return this.routeListeners.size > 0;
  }

  subscribeRoute(listener: ApprovalRouteListener): () => void {
    this.routeListeners.add(listener);
    return () => {
      this.routeListeners.delete(listener);
    };
  }

  private notifyRouteListeners(approvalId: string | null): void {
    for (const listener of [...this.routeListeners]) {
      listener(approvalId);
    }
  }

  requestOpenApprovals(): void {
    this.notifyRouteListeners(this.selectedApprovalId);
  }

  setSelectedApprovalId(approvalId: string): void {
    this.selectApproval(approvalId);
  }

  selectApproval(approvalId: string): void {
    const trimmed = approvalId.trim();
    if (!trimmed) return;
    this.selectedApprovalId = trimmed;
    this.selectionSeq += 1;
    this.notifyRouteListeners(trimmed);
  }

  clearSelection(onlyIfId?: string): void {
    if (onlyIfId !== undefined) {
      if (this.selectedApprovalId === onlyIfId.trim()) {
        this.selectedApprovalId = null;
      }
      return;
    }
    this.selectedApprovalId = null;
  }

  setNotifFallback(notice: InAppNotifFallbackNotice): void {
    this.notifFallbackNotice = notice;
  }

  clearNotifFallback(): void {
    this.notifFallbackNotice = null;
  }

  reset(): void {
    this.selectedApprovalId = null;
    this.selectionSeq = 0;
    this.notifFallbackNotice = null;
  }
}

export const approvalSelection = new ApprovalSelectionState();

export function resolveApprovalCenterTab<T extends 'pending' | 'decisions' | 'schedules'>(opts: {
  initialTab: T;
  userChoice: { tab: T; seq: number } | null;
  selectionSeq: number;
  selectedId: string | null;
  decisionMatches: boolean;
}): T {
  if (opts.userChoice && opts.userChoice.seq === opts.selectionSeq) {
    return opts.userChoice.tab;
  }
  if (opts.selectedId) {
    return (opts.decisionMatches ? 'decisions' : 'pending') as T;
  }
  return opts.initialTab;
}

export function focusSelectedApprovalCard(
  container: HTMLElement | undefined,
  approvalId: string | null,
): boolean {
  if (!container || !approvalId) return false;
  const escaped = approvalId.replace(/\\/g, '\\\\').replace(/"/g, '\\"');
  const card = container.querySelector<HTMLElement>(`[data-approval-id="${escaped}"]`);
  if (!card) return false;
  card.scrollIntoView?.({ block: 'nearest' });
  card.focus({ preventScroll: true });
  return true;
}

export function formatNotifFallbackMessage(
  notice: InAppNotifFallbackNotice,
  en: boolean,
): string {
  if (notice.reason === 'permission_denied') {
    return en
      ? `Notification permission denied — review "${notice.title}" in-app.`
      : `系统通知权限被拒，请在应用内处理「${notice.title}」。`;
  }
  return en
    ? `System notifications unsupported on this host — review "${notice.title}" in-app.`
    : `当前宿主不支持系统通知，已在应用内提醒「${notice.title}」。`;
}

