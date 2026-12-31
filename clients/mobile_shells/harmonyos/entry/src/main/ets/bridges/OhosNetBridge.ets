import { connection, http, socket } from '@kit.NetworkKit';
import { util } from '@kit.ArkTS';
import { OhosSecureStorageBridge } from './OhosSecureStorageBridge';
import { formatOhosError } from './OhosErrorFormat';

const DEFAULT_HTTP_PORT: number = 41689;
const DISCOVERY_UDP_PORT: number = 45889;
const LAN_SCAN_CONCURRENCY: number = 24;
const LAN_SCAN_CONNECT_TIMEOUT_MS: number = 350;
const LAN_SCAN_READ_TIMEOUT_MS: number = 450;
const LAN_SCAN_TOTAL_BUDGET_MS: number = 2300;
const LAN_UDP_WINDOW_MS: number = 800;
const DM_PING_JSON: string = '{"id":1,"method":"dm.ping","params":{}}';
const DEV_CLUSTER_ENROLL_LINK_ID: number = 6421;
const SHA256_HEX_RE: RegExp = /^[0-9a-f]{64}$/;
const SCHEME_PREFIX_RE: RegExp = /^([a-zA-Z][a-zA-Z0-9+.-]*):/;
const FORBIDDEN_CONTROL_ONLY_BODY_RE: RegExp =
  /("method"\s*:\s*"(?:tool\.cu\.lease\.release|tool\.browser\.autofill)"|"(?:code|rpc|link_id|linkId|rpc_id|rpcId)"\s*:\s*"?(?:5665|5652)"?\b)/i;
const FORBIDDEN_CONTROL_ONLY_URL_RE: RegExp =
  /(?:\/(?:5665|5652)(?:\b|[/?#])|tool\.cu\.lease\.release|tool\.browser\.autofill)/i;

export interface HttpProxyResult { ok: boolean; status: number; bodyText: string; body?: string; timeout?: boolean; error?: string; }
export interface LanPeerInfo {
  host: string; port: number; deviceName: string; deviceId: string; role: string;
  isPrimary?: boolean; roleTier: number; accountHint: string; spkiFingerprint: string;
}
export interface LanDiscoverResult { ok: boolean; peers: Array<LanPeerInfo>; error?: string; }
interface ParsedHostPort { scheme: string; host: string; port: number; }
interface DecodedRequestBody { bytes: Uint8Array; text: string; invalidBase64: boolean; }
interface RawHttpResponse { status: number; bodyText: string; }

export function isPrivateLanIpv4(rawIp: string): boolean {
  const parts: Array<string> = rawIp.trim().split('.');
  if (parts.length !== 4) return false;
  const o: Array<number> = [];
  for (let i = 0; i < 4; i += 1) {
    const seg: string = parts[i];
    if (seg.length === 0 || seg.length > 3 || !/^\d+$/.test(seg)) return false;
    const v: number = Number(seg);
    if (!Number.isInteger(v) || v < 0 || v > 255) return false;
    o.push(v);
  }
  return o[0] === 10 || (o[0] === 172 && o[1] >= 16 && o[1] <= 31) || (o[0] === 192 && o[1] === 168);
}

export function buildSubnetScanTargets(localIps: Array<string>): Array<string> {
  const selfSet: Set<string> = new Set<string>();
  const prefixes: Array<string> = [];
  const seenPrefixes: Set<string> = new Set<string>();
  for (let i = 0; i < localIps.length; i += 1) {
    const ip: string = localIps[i].trim();
    if (!isPrivateLanIpv4(ip)) continue;
    selfSet.add(ip);
    const dot: number = ip.lastIndexOf('.');
    const prefix: string = dot > 0 ? ip.slice(0, dot) : '';
    if (prefix.length > 0 && !seenPrefixes.has(prefix)) {
      seenPrefixes.add(prefix);
      prefixes.push(prefix);
    }
  }
  const targets: Array<string> = [];
  for (let p = 0; p < prefixes.length; p += 1) {
    for (let octet = 1; octet <= 254; octet += 1) {
      const candidate: string = `${prefixes[p]}.${octet}`;
      if (!selfSet.has(candidate)) targets.push(candidate);
    }
  }
  return targets;
}

function pickFirstNonEmpty(values: Array<Object | undefined>): string {
  for (let i = 0; i < values.length; i += 1) {
    const v = values[i];
    if (typeof v === 'string' && v.trim().length > 0) return v.trim();
  }
  return '';
}

function makeLanPeer(
  host: string, port: number, deviceName: string, deviceId: string, rawRole: string,
  isPrimaryFlag: boolean, roleTier: number, accountHint: string, spkiFingerprint: string,
): LanPeerInfo {
  const role: string = rawRole.trim().toLowerCase();
  const isPrimary: boolean = isPrimaryFlag || role === 'primary';
  return {
    host: host.trim(), port: port, deviceName: deviceName, deviceId: deviceId,
    role: role.length > 0 ? role : (isPrimary ? 'primary' : ''),
    isPrimary: isPrimary, roleTier: roleTier, accountHint: accountHint, spkiFingerprint: spkiFingerprint,
  };
}

export function parseDmPingPeer(ip: string, defaultPort: number, statusCode: number, bodyText: string): LanPeerInfo | null {
  if (statusCode !== 200 || bodyText.trim().length === 0) return null;
  try {
    const decoded = JSON.parse(bodyText) as Record<string, Object>;
    if (decoded['ok'] !== true) return null;
    const payload = (decoded['result'] as Record<string, Object> | undefined) ?? decoded;
    if (payload['pong'] !== true) return null;
    const rawTier: number = Number(payload['role_tier'] ?? 0) || 0;
    if (rawTier > 0 && rawTier < 10) return null;
    const deviceId: string = pickFirstNonEmpty([payload['device_id']]);
    const displayName: string = pickFirstNonEmpty([payload['device_name'], payload['name'], payload['host_name']]) || deviceId || ip;
    const rawPort: number = Number(payload['http_port'] ?? payload['port'] ?? defaultPort);
    const effectivePort: number = Number.isInteger(rawPort) && rawPort > 0 && rawPort <= 65535 ? rawPort : defaultPort;
    return makeLanPeer(
      ip, effectivePort, displayName, deviceId,
      pickFirstNonEmpty([payload['role'], payload['cluster_role']]),
      payload['is_primary'] === true, rawTier > 0 ? rawTier : 10,
      pickFirstNonEmpty([payload['account_hint'], payload['account'], payload['account_name']]),
      pickFirstNonEmpty([payload['spki_fingerprint'], payload['spki']]),
    );
  } catch (_err) {
    return null;
  }
}

export function mergeAndSortLanPeers(httpPeers: Array<LanPeerInfo>, udpPeers: Array<LanPeerInfo>): Array<LanPeerInfo> {
  const byKey: Map<string, LanPeerInfo> = new Map<string, LanPeerInfo>();
  const upsert = (p: LanPeerInfo): void => {
    const host: string = p.host.trim();
    if (host.length === 0) return;
    byKey.set(`${host}:${p.port}`, makeLanPeer(host, p.port, p.deviceName, p.deviceId, p.role, p.isPrimary === true, p.roleTier, p.accountHint, p.spkiFingerprint));
  };
  for (let i = 0; i < udpPeers.length; i += 1) upsert(udpPeers[i]);
  for (let i = 0; i < httpPeers.length; i += 1) upsert(httpPeers[i]);
  const merged: Array<LanPeerInfo> = Array.from(byKey.values());
  merged.sort((a: LanPeerInfo, b: LanPeerInfo): number => {
    const aPrim: number = a.isPrimary === true || a.role === 'primary' ? 1 : 0;
    const bPrim: number = b.isPrimary === true || b.role === 'primary' ? 1 : 0;
    if (aPrim !== bPrim) return bPrim - aPrim;
    if (a.roleTier !== b.roleTier) return b.roleTier - a.roleTier;
    const nameCmp: number = a.deviceName.toLowerCase().localeCompare(b.deviceName.toLowerCase());
    return nameCmp !== 0 ? nameCmp : `${a.host}:${a.port}`.localeCompare(`${b.host}:${b.port}`);
  });
  return merged;
}

/**
 * Slim HarmonyOS NEXT native network & pairing bridge (BF-1078):
 * - Standard media/image/API assets route directly via botflow-core CORS + single-point `resolveCoreAssetUrl`.
 * - Retains ONLY true OS capabilities: `dev.cluster.enroll` (6421) login/storage, RFC1918 `/24` + UDP LAN discovery,
 *   cross-origin `rpc.http` with R-3 `5665`/`5652` guard + sensitive wipe, and Z2/download origin guards.
 */
export class OhosNetBridge {
  private secureStorage: OhosSecureStorageBridge;
  private base64Helper: util.Base64Helper = new util.Base64Helper();
  private textEncoder: util.TextEncoder = new util.TextEncoder();
  private textDecoder: util.TextDecoder = util.TextDecoder.create('utf-8');

  constructor(secureStorage: OhosSecureStorageBridge) {
    this.secureStorage = secureStorage;
  }

  extractUrlScheme(rawUrl: string): string {
    const m = SCHEME_PREFIX_RE.exec(rawUrl.trim());
    return m !== null && m.length > 1 ? m[1].toLowerCase() : 'invalid';
  }

  isSafeHttpUrl(rawUrl: string): boolean {
    const trimmed = rawUrl.trim();
    const scheme = this.extractUrlScheme(trimmed);
    return (scheme === 'http' || scheme === 'https') && /^https?:\/\/[^/\s]+/i.test(trimmed);
  }

  isForbiddenControlOnlyRpc(decodedBodyText: string, rawUrl: string): boolean {
    return (rawUrl.length > 0 && FORBIDDEN_CONTROL_ONLY_URL_RE.test(rawUrl)) ||
      (decodedBodyText.length > 0 && FORBIDDEN_CONTROL_ONLY_BODY_RE.test(decodedBodyText));
  }

  async isSamePairedCoreOrigin(targetUrl: string): Promise<boolean> {
    if (!this.isSafeHttpUrl(targetUrl)) return false;
    const rawMeta = await this.secureStorage.readString('bf_paired_primary_v1');
    if (rawMeta === null || rawMeta.length === 0) return false;
    try {
      const base = String((JSON.parse(rawMeta) as Record<string, Object>)['apiBaseUrl'] ?? '').trim();
      if (!this.isSafeHttpUrl(base)) return false;
      const t = this.parseHostInput(targetUrl, DEFAULT_HTTP_PORT);
      const p = this.parseHostInput(base, DEFAULT_HTTP_PORT);
      return t.scheme === p.scheme && t.host.toLowerCase() === p.host.toLowerCase() && t.port === p.port;
    } catch (_err) {
      return false;
    }
  }

  private decodeRequestBody(params: Record<string, Object>): DecodedRequestBody {
    const rawB64 = String(params['bodyBase64'] ?? '').trim();
    if (rawB64.length > 0) {
      try {
        const bytes = this.base64Helper.decodeSync(rawB64);
        return { bytes: bytes, text: this.textDecoder.decodeToString(bytes), invalidBase64: false };
      } catch (_err) {
        return { bytes: new Uint8Array(0), text: '', invalidBase64: true };
      }
    }
    const rawText = String(params['bodyText'] ?? '');
    const text = rawText.length > 0 ? rawText : String(params['body'] ?? '');
    return text.length > 0
      ? { bytes: this.textEncoder.encodeInto(text), text: text, invalidBase64: false }
      : { bytes: new Uint8Array(0), text: '', invalidBase64: false };
  }

  private resolveHttpMethod(methodStr: string): http.RequestMethod {
    switch (methodStr) {
      case 'GET': return http.RequestMethod.GET;
      case 'HEAD': return http.RequestMethod.HEAD;
      case 'PUT': return http.RequestMethod.PUT;
      case 'DELETE': return http.RequestMethod.DELETE;
      default: return http.RequestMethod.POST;
    }
  }

  private async sendHttpString(
    url: string, method: http.RequestMethod, headers: Record<string, string>,
    connectTimeout: number, readTimeout: number, extraData?: string | ArrayBuffer,
  ): Promise<RawHttpResponse> {
    const client = http.createHttp();
    try {
      const options: http.HttpRequestOptions = {
        method: method, connectTimeout: connectTimeout, readTimeout: readTimeout,
        expectDataType: http.HttpDataType.STRING, header: headers,
      };
      if (extraData !== undefined) options.extraData = extraData;
      const resp = await client.request(url, options);
      const bodyText: string = typeof resp.result === 'string' ? resp.result : JSON.stringify(resp.result ?? '');
      return { status: resp.responseCode, bodyText: bodyText };
    } finally {
      client.destroy();
    }
  }

  async proxyHttpRequest(params: Record<string, Object>): Promise<HttpProxyResult> {
    const rawUrl = String(params['url'] ?? '').trim();
    if (!this.isSafeHttpUrl(rawUrl)) {
      return { ok: false, status: 0, bodyText: '', error: 'Blocked non-http(s) URL in rpc.http' };
    }
    const methodStr = String(params['method'] ?? 'POST').trim().toUpperCase();
    const isSensitive = Boolean(params['sensitive']);
    const decoded = this.decodeRequestBody(params);
    if (decoded.invalidBase64) return { ok: false, status: 400, bodyText: '', error: 'Invalid bodyBase64 encoding' };
    if (this.isForbiddenControlOnlyRpc(decoded.text, rawUrl)) {
      if (isSensitive) decoded.bytes.fill(0);
      return { ok: false, status: 403, bodyText: '', error: 'Control-only host blocks privileged RPC 5665/5652' };
    }

    const reqHeaders = params['headers'] as Record<string, string> | undefined;
    const rawTimeout = Number(params['timeoutMs'] ?? 10000);
    const timeoutMs = Math.min(60000, Math.max(3000, Number.isFinite(rawTimeout) ? rawTimeout : 10000));
    const method = this.resolveHttpMethod(methodStr);
    const isBodyless = method === http.RequestMethod.GET || method === http.RequestMethod.HEAD;
    const headers: Record<string, string> = reqHeaders ?? (isBodyless ? {} : { 'Content-Type': 'application/json' });
    const extraData: ArrayBuffer | undefined = !isBodyless && decoded.bytes.byteLength > 0
      ? decoded.bytes.buffer.slice(decoded.bytes.byteOffset, decoded.bytes.byteOffset + decoded.bytes.byteLength)
      : undefined;

    try {
      const resp = await this.sendHttpString(rawUrl, method, headers, Math.min(8000, timeoutMs), timeoutMs, extraData);
      return { ok: resp.status >= 200 && resp.status < 300, status: resp.status, bodyText: resp.bodyText };
    } catch (err) {
      const msg = formatOhosError(err as Object);
      return { ok: false, status: 0, bodyText: '', timeout: /timeout|timed\s*out/i.test(msg), error: msg };
    } finally {
      if (isSensitive) {
        decoded.bytes.fill(0);
        if (extraData) new Uint8Array(extraData).fill(0);
      }
    }
  }

  extractEnrollSessionToken(parsedResp: Record<string, Object>): string {
    const result = parsedResp['result'] as Record<string, Object> | undefined;
    return pickFirstNonEmpty([result?.['session_token'], result?.['auth_token'], parsedResp['session_token']]);
  }

  async loginPrimary(params: Record<string, Object>): Promise<Record<string, Object>> {
    const accountName = String(params['accountName'] ?? '').trim();
    const passphrase = String(params['passphrase'] ?? '');
    const spkiInput = String(params['spkiFingerprint'] ?? '').trim().toLowerCase();

    // Path A: Canonical account + passphrase enrollment (`dev.cluster.enroll` action="login")
    if (accountName.length > 0 && passphrase.length > 0) {
      const defaultPort = Number(params['port'] ?? DEFAULT_HTTP_PORT);
      const parsed = this.parseHostInput(String(params['host'] ?? '').trim(), Number.isFinite(defaultPort) ? defaultPort : DEFAULT_HTTP_PORT);
      if (parsed.host.length === 0) return { 'ok': false, 'error': 'Primary host address is required' };
      const effectiveSpki = parsed.scheme === 'https' ? spkiInput : '';
      if (effectiveSpki.length > 0 && !SHA256_HEX_RE.test(effectiveSpki)) {
        return { 'ok': false, 'error': 'Invalid 64-hex SPKI SHA-256 fingerprint' };
      }
      const apiBaseUrl = `${parsed.scheme}://${parsed.host}:${parsed.port}`;
      const wsUrl = `${parsed.scheme === 'https' ? 'wss' : 'ws'}://${parsed.host}:${parsed.port}/ws`;
      const enrollParams: Record<string, Object> = {
        'action': 'login', 'account_name': accountName, 'passphrase': passphrase,
        'device_id': await this.ensureDeviceId(), 'device_name': 'HarmonyOS Device', 'role_tier': 1, 'device_form_factor': 'phone',
      };
      const envelope: Record<string, Object> = { 'id': 1, 'linkId': DEV_CLUSTER_ENROLL_LINK_ID, 'method': 'dev.cluster.enroll', 'params': enrollParams };
      const enrollHeaders: Record<string, string> = {
        'Content-Type': 'application/json; x-bf-frame-flags=sensitive',
        'X-BF-Frame-Flags': '4',
      };
      const resp = await this.proxyHttpRequest({
        'url': `${apiBaseUrl}/rpc/sensitive`, 'method': 'POST',
        'headers': enrollHeaders,
        'bodyText': JSON.stringify(envelope), 'sensitive': true, 'timeoutMs': 10000,
      });
      if (!resp.ok) return { 'ok': false, 'error': resp.error ?? `Primary login failed (HTTP ${resp.status})` };
      try {
        const parsedResp = JSON.parse(resp.bodyText) as Record<string, Object>;
        const result = parsedResp['result'] as Record<string, Object> | undefined;
        const authToken = this.extractEnrollSessionToken(parsedResp);
        if (parsedResp['ok'] !== true || authToken.length === 0) {
          const errMsg = String((parsedResp['error'] as Record<string, Object> | undefined)?.['message'] ?? '').trim();
          return { 'ok': false, 'error': errMsg.length > 0 ? errMsg : 'Primary returned empty session_token' };
        }
        return await this.saveCredentials(
          apiBaseUrl, wsUrl, String(result?.['primary_device_id'] ?? '').trim(),
          String(result?.['primary_device_name'] ?? '').trim() || parsed.host,
          effectiveSpki, authToken, String(result?.['account_name'] ?? '').trim() || accountName,
        );
      } catch (_err) {
        return { 'ok': false, 'error': 'Invalid JSON response from primary login' };
      }
    }

    // Path B: Direct pre-authenticated token persistence
    const apiBaseUrl = String(params['apiBaseUrl'] ?? '').trim().replace(/\/+$/, '');
    const authToken = String(params['authToken'] ?? '').trim();
    if (!this.isSafeHttpUrl(apiBaseUrl) || authToken.length === 0) {
      return { 'ok': false, 'error': 'Valid host+accountName+passphrase or apiBaseUrl+authToken required' };
    }
    if (spkiInput.length > 0 && !SHA256_HEX_RE.test(spkiInput)) {
      return { 'ok': false, 'error': 'Invalid 64-hex SPKI SHA-256 fingerprint' };
    }
    const wsRaw = String(params['wsUrl'] ?? '').trim();
    const wsUrl = wsRaw.length > 0 ? wsRaw : `${apiBaseUrl.replace(/^http/i, 'ws')}/ws`;
    return await this.saveCredentials(
      apiBaseUrl, wsUrl, String(params['primaryDeviceId'] ?? '').trim(),
      String(params['primaryDeviceName'] ?? 'Primary').trim(), spkiInput, authToken, accountName,
    );
  }

  private async collectLocalPrivateIpv4s(): Promise<Array<string>> {
    const ips: Array<string> = [];
    const seen: Set<string> = new Set<string>();
    let handles: Array<connection.NetHandle> = [];
    try {
      handles = await connection.getAllNets();
    } catch (_err) {
      try {
        const defNet: connection.NetHandle = await connection.getDefaultNet();
        if (defNet && defNet.netId > 0) handles = [defNet];
      } catch (_err2) {
        return ips;
      }
    }
    for (let i = 0; i < handles.length; i += 1) {
      try {
        const links: Array<connection.LinkAddress> = (await connection.getConnectionProperties(handles[i])).linkAddresses ?? [];
        for (let j = 0; j < links.length; j += 1) {
          const addr: string = String(links[j]?.address?.address ?? '').trim();
          if (isPrivateLanIpv4(addr) && !seen.has(addr)) {
            seen.add(addr);
            ips.push(addr);
          }
        }
      } catch (_err) {}
    }
    return ips;
  }

  private async probeSingleHostHttp(ip: string, port: number, timeoutMs: number): Promise<LanPeerInfo | null> {
    try {
      const resp = await this.sendHttpString(
        `http://${ip}:${port}/rpc`, http.RequestMethod.POST, { 'Content-Type': 'application/json' },
        Math.min(LAN_SCAN_CONNECT_TIMEOUT_MS, timeoutMs), Math.min(LAN_SCAN_READ_TIMEOUT_MS, timeoutMs), DM_PING_JSON,
      );
      return parseDmPingPeer(ip, port, resp.status, resp.bodyText);
    } catch (_err) {
      return null;
    }
  }

  private async discoverLanViaHttp(deadlineMs: number): Promise<Array<LanPeerInfo>> {
    const targets: Array<string> = buildSubnetScanTargets(await this.collectLocalPrivateIpv4s());
    if (targets.length === 0) return [];
    const found: Array<LanPeerInfo> = [];
    let cursor: number = 0;
    const workers: Array<Promise<void>> = [];
    for (let w = 0; w < Math.min(LAN_SCAN_CONCURRENCY, targets.length); w += 1) {
      workers.push((async () => {
        while (cursor < targets.length) {
          const remaining: number = deadlineMs - Date.now();
          if (remaining < 100) break;
          const idx: number = cursor;
          cursor += 1;
          const peer = await this.probeSingleHostHttp(targets[idx], DEFAULT_HTTP_PORT, remaining);
          if (peer !== null) found.push(peer);
        }
      })());
    }
    await Promise.all(workers);
    return found;
  }

  private async discoverLanViaUdpFallback(deadlineMs: number): Promise<Array<LanPeerInfo>> {
    const peers: Array<LanPeerInfo> = [];
    const seen: Set<string> = new Set<string>();
    const udp = socket.constructUDPSocketInstance();
    try {
      await udp.bind({ address: '0.0.0.0', port: 0, family: 1 });
      await udp.setExtraOptions({ broadcast: true });
      udp.on('message', (value: socket.SocketMessageInfo) => {
        try {
          const parsed = JSON.parse(this.textDecoder.decodeToString(new Uint8Array(value.message)).trim()) as Record<string, Object>;
          const host = value.remoteInfo.address;
          const port = Number(parsed['http_port'] ?? parsed['port'] ?? DEFAULT_HTTP_PORT);
          const key = `${host}:${port}`;
          if (!seen.has(key)) {
            seen.add(key);
            peers.push(makeLanPeer(
              host, port, String(parsed['device_name'] ?? host), String(parsed['device_id'] ?? ''),
              String(parsed['role'] ?? 'primary'), parsed['is_primary'] === true,
              Number(parsed['role_tier'] ?? 10), String(parsed['account_hint'] ?? ''), String(parsed['spki_fingerprint'] ?? ''),
            ));
          }
        } catch (_err) {}
      });
      await udp.send({ address: { address: '255.255.255.255', port: DISCOVERY_UDP_PORT, family: 1 }, data: '{"type":"botflow.discover","version":1}' });
      const waitMs: number = Math.max(50, Math.min(LAN_UDP_WINDOW_MS, deadlineMs - Date.now()));
      await new Promise<void>((resolve) => { setTimeout(() => resolve(), waitMs); });
      return peers;
    } catch (_err) {
      return peers;
    } finally {
      try {
        udp.off('message');
        await udp.close();
      } catch (_err) {}
    }
  }

  async discoverLan(): Promise<LanDiscoverResult> {
    const deadlineMs: number = Date.now() + LAN_SCAN_TOTAL_BUDGET_MS;
    try {
      const results = await Promise.all([this.discoverLanViaHttp(deadlineMs), this.discoverLanViaUdpFallback(deadlineMs)]);
      return { ok: true, peers: mergeAndSortLanPeers(results[0], results[1]) };
    } catch (err) {
      return { ok: false, peers: [], error: formatOhosError(err as Object) };
    }
  }

  private async ensureDeviceId(): Promise<string> {
    const existing = await this.secureStorage.readString('bf_tablet_device_id');
    if (existing !== null && existing.length > 0) return existing;
    const created = `ohos_mob_${Date.now().toString(36)}`;
    await this.secureStorage.writeString('bf_tablet_device_id', created);
    return created;
  }

  private async saveCredentials(
    apiBaseUrl: string, wsUrl: string, primaryId: string, primaryName: string,
    spki: string, authToken: string, accountName: string,
  ): Promise<Record<string, Object>> {
    const metaObj: Record<string, Object> = {
      'apiBaseUrl': apiBaseUrl, 'wsUrl': wsUrl, 'primaryDeviceId': primaryId,
      'primaryDeviceName': primaryName, 'spkiFingerprint': spki, 'accountName': accountName,
    };
    const okMeta = await this.secureStorage.writeString('bf_paired_primary_v1', JSON.stringify(metaObj));
    const okTok = await this.secureStorage.writeString('bf_auth_token', authToken);
    if (!okMeta || !okTok) return { 'ok': false, 'error': '安全存储写入失败，无法保存配对凭据' };
    metaObj['ok'] = true;
    metaObj['authToken'] = authToken;
    return metaObj;
  }

  private parseHostInput(rawHost: string, defaultPort: number): ParsedHostPort {
    const trimmed = rawHost.trim();
    if (trimmed.length === 0) return { scheme: 'http', host: '', port: defaultPort };
    const m = /^(https?):\/\/([^/:]+)(?::(\d+))?/i.exec(trimmed);
    if (m !== null) {
      const scheme = m[1].toLowerCase();
      return { scheme: scheme, host: m[2], port: m[3] ? Number(m[3]) : (scheme === 'https' ? 443 : 80) };
    }
    const bare = /^([^/:]+)(?::(\d+))?/.exec(trimmed);
    return bare !== null
      ? { scheme: 'http', host: bare[1], port: bare[2] ? Number(bare[2]) : defaultPort }
      : { scheme: 'http', host: '', port: defaultPort };
  }
}
