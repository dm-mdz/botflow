/**
 * Pure L1 cluster primary-redirect endpoint & candidate ordering helpers (0 DOM/Svelte).
 */
export interface RedirectCandidateNode { deviceId: string; name: string; isPrimary: boolean; addrLan?: string }
export interface RedirectLanPeer { host: string; port?: number; deviceId?: string; deviceName?: string; role?: string }
export interface RedirectProbeCandidate { host: string; port: number; scheme: 'http' | 'https'; deviceId: string; deviceName: string }
export interface ParsedEndpointLike { host: string; port: number; scheme: 'http' | 'https' }

export const normalizeBaseUrl = (raw?: string): string => (raw ?? '').trim().replace(/\/+$/, '').toLowerCase();
export const buildEndpointKey = (host: string, port: number): string => `${host.trim().toLowerCase()}:${port}`;
export const buildWsUrlFromScheme = (scheme: 'http' | 'https', host: string, port: number): string =>
  `${scheme === 'https' ? 'wss' : 'ws'}://${host}:${port}/ws`;

export function isFollowerClusterAttached(
  isControlOnly: boolean, role: string, primaryDeviceId: string, localDeviceId: string,
): boolean {
  return isControlOnly && role !== 'PRIMARY' && role !== 'STANDALONE' && primaryDeviceId !== '' && localDeviceId !== '' && primaryDeviceId !== localDeviceId;
}

export function mergeRedirectCandidates(
  curEndpointKey: string, primaryDeviceId: string, primaryDeviceName: string,
  nodes: readonly RedirectCandidateNode[], lanPeers: readonly RedirectLanPeer[],
  parseEndpoint: (raw: string) => ParsedEndpointLike | null,
): RedirectProbeCandidate[] {
  const seen = new Set<string>();
  const out: RedirectProbeCandidate[] = [];
  const pushCand = (c: RedirectProbeCandidate): void => {
    const k = buildEndpointKey(c.host, c.port);
    if (!c.host || k === curEndpointKey || seen.has(k)) return;
    seen.add(k);
    out.push(c);
  };
  for (const node of nodes) {
    if ((node.deviceId !== primaryDeviceId && !node.isPrimary) || !node.addrLan) continue;
    const parsed = parseEndpoint(node.addrLan);
    if (parsed) {
      pushCand({ ...parsed, deviceId: node.deviceId || primaryDeviceId || 'primary', deviceName: node.name || primaryDeviceName || node.deviceId });
    }
  }
  const rank = (p: RedirectLanPeer): number => (primaryDeviceId && p.deviceId === primaryDeviceId ? 2 : 0) + (p.role?.toLowerCase() === 'primary' ? 1 : 0);
  for (const peer of [...lanPeers].sort((a, b) => rank(b) - rank(a))) {
    const parsed = parseEndpoint(`${peer.host}:${peer.port || 41689}`);
    if (parsed) {
      pushCand({ ...parsed, deviceId: peer.deviceId || primaryDeviceId || 'lan_primary', deviceName: peer.deviceName || peer.deviceId || '主设备' });
    }
  }
  return out;
}
