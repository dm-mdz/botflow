import { pushRouter, TOPICS } from '../../../bindings/actions/workbench_rpc_actions';

export interface BrowserCdpNavSyncEvent {
  token: number;
  reqId: string;
  projId: number;
  url: string;
}

const MAX_SEEN_REQ_IDS = 256;

function extractNavigateUrl(payload: Record<string, unknown>): string {
  const rawParams = payload.params;
  if (rawParams && typeof rawParams === 'object' && !Array.isArray(rawParams)) {
    const u = (rawParams as Record<string, unknown>).url;
    if (typeof u === 'string' && u.trim()) return u.trim();
  } else if (typeof rawParams === 'string' && rawParams.trim()) {
    try {
      const parsed: unknown = JSON.parse(rawParams);
      if (parsed && typeof parsed === 'object' && !Array.isArray(parsed)) {
        const u = (parsed as Record<string, unknown>).url;
        if (typeof u === 'string' && u.trim()) return u.trim();
      }
    } catch (err) {
      // Ignore malformed params JSON
      void err;
    }
  }
  const direct = payload.url;
  return typeof direct === 'string' ? direct.trim() : '';
}

class BrowserCdpSyncStore {
  pendingNav = $state<BrowserCdpNavSyncEvent | null>(null);
  private seenReqIds = new Set<string>();
  private seq = 0;

  private rememberReqId(reqId: string): boolean {
    if (!reqId) return true;
    if (this.seenReqIds.has(reqId)) return false;
    if (this.seenReqIds.size >= MAX_SEEN_REQ_IDS) {
      const oldest = this.seenReqIds.values().next().value;
      if (typeof oldest === 'string') this.seenReqIds.delete(oldest);
    }
    this.seenReqIds.add(reqId);
    return true;
  }

  /**
   * BF-560: Handle TOPIC_TOOL_STATE browser_cdp_req (Page.navigate).
   * Returns true when matched & accepted (after req_id dedup and project match).
   */
  handleToolStatePayload(
    payload: Record<string, unknown>,
    activeProjId: number,
    onAutoOpenBrowser: () => void,
  ): boolean {
    if (payload.kind !== 'browser_cdp_req') return false;
    const method = String(payload.method ?? '').trim();
    if (method !== 'Page.navigate') return false;

    const url = extractNavigateUrl(payload);
    if (!url) return false;

    const rawProjId = Number(payload.proj_id ?? payload.projId ?? 0);
    const evProjId = Number.isFinite(rawProjId) ? rawProjId : 0;
    if (evProjId > 0 && activeProjId > 0 && evProjId !== activeProjId) {
      return false;
    }

    const reqId = String(payload.req_id ?? payload.reqId ?? '').trim();
    if (!this.rememberReqId(reqId)) {
      return false;
    }

    this.seq += 1;
    this.pendingNav = {
      token: this.seq,
      reqId,
      projId: evProjId,
      url,
    };
    onAutoOpenBrowser();
    return true;
  }

  markConsumed(token: number): void {
    if (this.pendingNav?.token === token) {
      this.pendingNav = null;
    }
  }

  reset(): void {
    this.pendingNav = null;
    this.seenReqIds.clear();
    this.seq = 0;
  }
}

export const browserCdpSyncStore = new BrowserCdpSyncStore();

export function attachBrowserCdpAutoOpen(
  getActiveProjId: () => number,
  onAutoOpenBrowser: () => void,
): () => void {
  return pushRouter.onTopic(TOPICS.TOPIC_TOOL_STATE, (payload) => {
    browserCdpSyncStore.handleToolStatePayload(payload, getActiveProjId(), onAutoOpenBrowser);
  });
}
