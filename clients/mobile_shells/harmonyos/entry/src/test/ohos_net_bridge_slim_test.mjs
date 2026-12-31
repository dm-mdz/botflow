import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import vm from 'node:vm';
import { stripTypeScriptTypes } from 'node:module';
import { fileURLToPath } from 'node:url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const repoRoot = path.resolve(__dirname, '../../../../../..');
const ohosBridgePath = path.join(repoRoot, 'clients/mobile_shells/harmonyos/entry/src/main/ets/bridges/OhosNetBridge.ets');
const ohosErrFmtPath = path.join(repoRoot, 'clients/mobile_shells/harmonyos/entry/src/main/ets/bridges/OhosErrorFormat.ets');
const androidBridgePath = path.join(repoRoot, 'clients/mobile_shells/android/app/src/main/kotlin/io/botflow/mobile/shell/bridges/AndroidNetworkBridge.kt');

const ohosSrc = fs.readFileSync(ohosBridgePath, 'utf8');
const androidSrc = fs.readFileSync(androidBridgePath, 'utf8');

function lineCount(text) {
  return text.trimEnd().split(/\r?\n/).length;
}

// 1. Measurable slimming & deduplication assertions (BF-1078: 690L -> <=495L OHOS, 569L -> <=440L Android)
const ohosLoc = lineCount(ohosSrc);
const androidLoc = lineCount(androidSrc);
assert.ok(ohosLoc <= 495, `OhosNetBridge.ets must stay slim (<=495L, got ${ohosLoc}L)`);
assert.ok(androidLoc <= 440, `AndroidNetworkBridge.kt must stay slim (<=440L, got ${androidLoc}L)`);

// Single consolidated HTTP transport call sites (no duplicated createHttp / enroll HTTP boilerplate)
const createHttpMatches = ohosSrc.match(/\bhttp\.createHttp\s*\(/g) ?? [];
assert.equal(createHttpMatches.length, 1, `OhosNetBridge.ets must centralize http.createHttp() into 1 helper, got ${createHttpMatches.length}`);
const androidSensitiveUrlMatches = androidSrc.match(/\/rpc\/sensitive/g) ?? [];
assert.equal(androidSensitiveUrlMatches.length, 1, `AndroidNetworkBridge.kt must centralize /rpc/sensitive into 1 postSensitiveEnroll helper, got ${androidSensitiveUrlMatches.length}`);

// No redundant duplicate `body` field echo alongside canonical `bodyText`
assert.equal(/\bbody\s*:\s*respBody\b/.test(ohosSrc), false, 'OhosNetBridge.ets must not duplicate response text in legacy body field');
assert.equal(/\.put\(\s*"body"\s*,/.test(androidSrc), false, 'AndroidNetworkBridge.kt must not duplicate response text in legacy body field');

// Security redline: zero plaintext secret logging
assert.equal(/\bconsole\.(?:log|debug|info|warn|error)\b/.test(ohosSrc), false, 'OhosNetBridge.ets must never log via console.*');
assert.equal(/\bLog\.[dvie]\s*\(/.test(androidSrc), false, 'AndroidNetworkBridge.kt must never log via android.util.Log');

// 2. Public bridge contract signatures preserved 100% for MainActivity.kt, AndroidSystemBridge.kt, Index.ets, OhosSystemBridge.ets
for (const sig of [
  'fun pairPrimary(',
  'fun verifyAndEnroll(',
  'fun loginPrimary(',
  'fun discoverLan(',
  'fun proxyHttpRequest(',
  'fun openDownloadConnection(',
  'fun pairedApiBaseUrl(',
  'fun authToken(',
  'private fun buildSpkiPinnedSslContext(',
  'private fun verifyEd25519(',
  'Arrays.fill(',
]) {
  assert.equal(androidSrc.includes(sig), true, `AndroidNetworkBridge.kt missing required contract/OS capability: ${sig}`);
}
for (const sig of [
  'extractUrlScheme(',
  'isSafeHttpUrl(',
  'isForbiddenControlOnlyRpc(',
  'async isSamePairedCoreOrigin(',
  'async proxyHttpRequest(',
  'extractEnrollSessionToken(',
  'async loginPrimary(',
  'async discoverLan(',
]) {
  assert.equal(ohosSrc.includes(sig), true, `OhosNetBridge.ets missing required contract/OS capability: ${sig}`);
}

// 3. Runtime VM behavioral verification of slimmed OhosNetBridge.ets
function loadOhosFormatError() {
  const stripped = stripTypeScriptTypes(fs.readFileSync(ohosErrFmtPath, 'utf8'), { mode: 'transform' })
    .replace(/^\s*import\b[^;]+;?\s*$/gm, '')
    .replace(/\bexport\s+(?=(?:const|let|var|class|function)\b)/g, '');
  const box = { fn: null };
  vm.runInNewContext(`${stripped}\nfn = formatOhosError;`, box);
  return box.fn;
}

const formatOhosError = loadOhosFormatError();
const strippedOhos = stripTypeScriptTypes(ohosSrc, { mode: 'transform' })
  .replace(/^\s*import\b[^;]+;?\s*$/gm, '')
  .replace(/\bexport\s+(?=(?:const|let|var|class|function)\b)/g, '');

const httpCalls = [];
let nextHttpBehavior = null;
let lanHttpMode = false;
const mockHttp = {
  RequestMethod: { GET: 'GET', HEAD: 'HEAD', POST: 'POST', PUT: 'PUT', DELETE: 'DELETE' },
  HttpDataType: { STRING: 0 },
  createHttp() {
    let destroyed = false;
    return {
      async request(url, opts) {
        httpCalls.push({ url, opts });
        if (nextHttpBehavior) {
          const fn = nextHttpBehavior;
          nextHttpBehavior = null;
          return await fn(url, opts);
        }
        if (lanHttpMode) {
          if (url === 'http://192.168.50.7:41689/rpc') {
            return {
              responseCode: 200,
              result: JSON.stringify({
                ok: true,
                result: { pong: true, device_name: 'PrimaryMac', device_id: 'dev_p1', is_primary: true, role: 'primary', role_tier: 10, port: 41689 },
              }),
            };
          }
          if (url === 'http://192.168.50.12:41689/rpc') {
            return {
              responseCode: 200,
              result: JSON.stringify({
                ok: true,
                result: { pong: true, device_name: 'SecondaryWin', device_id: 'dev_s2', is_primary: false, role: 'secondary', role_tier: 10, port: 41689 },
              }),
            };
          }
          throw { code: 2300007, message: 'refused' };
        }
        return { responseCode: 200, result: '{"ok":true,"result":{"pong":true}}' };
      },
      destroy() {
        destroyed = true;
      },
      get destroyed() {
        return destroyed;
      },
    };
  },
};

const mockUtil = {
  Base64Helper: class {
    decodeSync(b64) {
      if (!/^[A-Za-z0-9+/=\s]+$/.test(b64) || b64.replace(/\s+/g, '').length % 4 === 1) {
        throw new Error('invalid_base64');
      }
      return new Uint8Array(Buffer.from(b64, 'base64'));
    }
    encodeToStringSync(bytes) {
      return Buffer.from(bytes).toString('base64');
    }
  },
  TextEncoder: class {
    encodeInto(s) {
      return new Uint8Array(Buffer.from(s, 'utf8'));
    }
  },
  TextDecoder: {
    create() {
      return { decodeToString: (b) => Buffer.from(b).toString('utf8') };
    },
  },
};

let udpHandler = null;
const sandbox = {
  connection: {
    async getAllNets() { return [{ netId: 1 }]; },
    async getDefaultNet() { return { netId: 1 }; },
    async getConnectionProperties() {
      return { linkAddresses: [{ address: { address: '192.168.50.99' } }] };
    },
  },
  http: mockHttp,
  socket: {
    constructUDPSocketInstance() {
      return {
        async bind() {},
        async setExtraOptions() {},
        on(_ev, cb) { udpHandler = cb; },
        off() { udpHandler = null; },
        async send() {
          if (udpHandler) {
            udpHandler({
              remoteInfo: { address: '192.168.50.7' },
              message: Buffer.from(JSON.stringify({ http_port: 41689, device_name: 'PrimaryMac', role: 'primary' })),
            });
          }
        },
        async close() {},
      };
    },
  },
  util: mockUtil,
  formatOhosError,
  setTimeout,
  Uint8Array, Array, Map, Set, Number, String, Boolean, Date, Math, RegExp, Object, JSON, Promise,
  OhosNetBridgeOut: null,
};

vm.runInNewContext(`${strippedOhos}\nOhosNetBridgeOut = OhosNetBridge;`, sandbox);
const OhosNetBridge = sandbox.OhosNetBridgeOut;
const kv = new Map();
const secureStorage = {
  async readString(k) { return kv.has(k) ? kv.get(k) : null; },
  async writeString(k, v) { kv.set(k, v); return true; },
};
const bridge = new OhosNetBridge(secureStorage);

// 3a. Scheme / SSRF guards
for (const badUrl of ['file:///etc/passwd', 'javascript:alert(1)', 'data:text/html,hi', 'ftp://192.168.50.7/a', '']) {
  const blocked = await bridge.proxyHttpRequest({ url: badUrl, method: 'GET' });
  assert.equal(blocked.ok, false, `Must block non-http(s) URL: ${badUrl}`);
  assert.equal(blocked.status, 0);
}
assert.equal(httpCalls.length, 0, 'Blocked schemes must never open HTTP sockets');

// 3b. Invalid Base64 -> 400; Control-only 5665/5652 (plain & base64 & URL) -> 403
const badB64 = await bridge.proxyHttpRequest({ url: 'http://192.168.50.7:41689/rpc', method: 'POST', bodyBase64: '%%%bad%%%' });
assert.equal(badB64.ok, false);
assert.equal(badB64.status, 400);

const b64Forbidden = Buffer.from('{"link_id":5665,"method":"tool.cu.lease.release"}', 'utf8').toString('base64');
const blocked5665 = await bridge.proxyHttpRequest({ url: 'http://192.168.50.7:41689/rpc', method: 'POST', bodyBase64: b64Forbidden, sensitive: true });
assert.equal(blocked5665.ok, false);
assert.equal(blocked5665.status, 403);

const blocked5652 = await bridge.proxyHttpRequest({ url: 'http://192.168.50.7:41689/rpc/5652', method: 'POST', bodyText: '{}' });
assert.equal(blocked5652.ok, false);
assert.equal(blocked5652.status, 403);
assert.equal(httpCalls.length, 0, 'Invalid Base64 and control-only 5665/5652 must never open HTTP sockets');

// 3c. Canonical proxyHttpRequest response returns bodyText ONLY (no duplicate body key) and supports HEAD/GET/POST
const postRes = await bridge.proxyHttpRequest({ url: 'http://192.168.50.7:41689/rpc', method: 'POST', bodyText: '{"id":1}' });
assert.equal(postRes.ok, true);
assert.equal(postRes.status, 200);
assert.equal(postRes.bodyText, '{"ok":true,"result":{"pong":true}}');
assert.equal('body' in postRes, false, 'Canonical HttpProxyResult must not echo redundant body field');

const headRes = await bridge.proxyHttpRequest({ url: 'http://192.168.50.7:41689/file/tok123', method: 'HEAD' });
assert.equal(headRes.ok, true);
assert.equal(httpCalls[httpCalls.length - 1].opts.method, 'HEAD');
assert.equal(httpCalls[httpCalls.length - 1].opts.extraData, undefined);

// 3d. Timeout classification
nextHttpBehavior = async () => { throw { code: 2300028, message: 'Operation timed out' }; };
const timeoutRes = await bridge.proxyHttpRequest({ url: 'http://192.168.50.7:41689/rpc', method: 'POST', bodyText: '{}' });
assert.equal(timeoutRes.ok, false);
assert.equal(timeoutRes.status, 0);
assert.equal(timeoutRes.timeout, true);

// 3e. Direct token login (Path B) + same-origin paired core check
const badSpki = await bridge.loginPrimary({ apiBaseUrl: 'https://192.168.50.7:41689', authToken: 'tok_1', spkiFingerprint: 'not-hex' });
assert.equal(badSpki.ok, false);

const directLogin = await bridge.loginPrimary({
  apiBaseUrl: 'http://192.168.50.7:41689',
  authToken: 'tok_direct_99',
  primaryDeviceName: 'MacPrimary',
  primaryDeviceId: 'dev_1',
});
assert.equal(directLogin.ok, true);
assert.equal(await bridge.isSamePairedCoreOrigin('http://192.168.50.7:41689/file/export.pdf'), true);
assert.equal(await bridge.isSamePairedCoreOrigin('http://192.168.50.8:41689/file/export.pdf'), false);
assert.equal(await bridge.isSamePairedCoreOrigin('https://192.168.50.7:41689/file/export.pdf'), false);

// 3f. Canonical account login (Path A) sends 6421 sensitive enroll & persists session_token
nextHttpBehavior = async (_url, opts) => {
  assert.equal(opts.header['X-BF-Frame-Flags'], '4');
  const sent = JSON.parse(Buffer.from(opts.extraData).toString('utf8'));
  assert.equal(sent.linkId, 6421);
  assert.equal(sent.method, 'dev.cluster.enroll');
  return { responseCode: 200, result: JSON.stringify({ ok: true, result: { session_token: 'tok_enroll_42', account_name: 'boss' } }) };
};
const acctLogin = await bridge.loginPrimary({ host: '192.168.50.7', port: 41689, accountName: 'boss', passphrase: 'pw' });
assert.equal(acctLogin.ok, true);
assert.equal(acctLogin.authToken, 'tok_enroll_42');
assert.equal(kv.get('bf_auth_token'), 'tok_enroll_42');

// 3g. LAN discovery retains both HTTP /24 dm.ping & UDP 45889 fallback + dedupe + primary-first sort
lanHttpMode = true;
const lanRes = await bridge.discoverLan();
lanHttpMode = false;
assert.equal(lanRes.ok, true);
assert.equal(lanRes.peers.length, 2, 'discoverLan must dedupe HTTP + UDP by host:port');
assert.equal(lanRes.peers[0].host, '192.168.50.7');
assert.equal(lanRes.peers[0].isPrimary, true, 'discoverLan must sort primary peer first');
assert.equal(lanRes.peers[1].host, '192.168.50.12');
assert.equal(lanRes.peers[1].isPrimary, false);

console.log(`[PASS] ohos_net_bridge_slim_test: OHOS=${ohosLoc}L (from 690L), Android=${androidLoc}L (from 569L), 100% OS capabilities & security redlines verified`);
