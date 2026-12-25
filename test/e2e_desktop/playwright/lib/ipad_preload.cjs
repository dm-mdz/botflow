'use strict';

const fs = require('node:fs');
const { webFrame } = require('electron');

const bootConfig = {
  hostPlatform: 'ipad',
  apiBaseUrl: process.env.BOTFLOW_E2E_API_BASE || '',
  wsUrl: process.env.BOTFLOW_E2E_WS_URL || '',
  authToken: process.env.BOTFLOW_E2E_AUTH_TOKEN || '',
  primaryDeviceName: 'E2E-Primary',
};

const shimPath = process.env.BOTFLOW_E2E_SHIM_PATH || '';
const shimSource = shimPath && fs.existsSync(shimPath) ? fs.readFileSync(shimPath, 'utf8') : '';

const mainWorldBootstrap = `(function installIpadE2eBridge() {
  'use strict';
  if (window.__BF_IPAD_E2E_INSTALLED__) return;
  window.__BF_IPAD_E2E_INSTALLED__ = true;
  window.__BF_TABLET_BOOT__ = ${JSON.stringify(bootConfig)};
  window.__bfE2eBridgeLog = [];
  var secureStore = new Map();

  function base64ToUint8Array(b64) {
    if (!b64) return undefined;
    var bin = atob(b64);
    var out = new Uint8Array(bin.length);
    for (var i = 0; i < bin.length; i += 1) out[i] = bin.charCodeAt(i);
    return out;
  }

  function resolveLater(id, ok, result, err) {
    Promise.resolve().then(function () {
      if (typeof window.__bfTabletNativeResolve === 'function') {
        window.__bfTabletNativeResolve(id, ok, result, err);
      }
    });
  }

  async function handleRpcHttp(id, params) {
    try {
      var url = String(params && params.url ? params.url : '');
      var method = String(params && params.method ? params.method : 'POST');
      var headers = Object.assign({}, (params && params.headers) || {});
      var body = params && params.bodyBase64 ? base64ToUint8Array(params.bodyBase64) : (params && typeof params.body === 'string' ? params.body : undefined);
      var res = await window.fetch(url, { method: method, headers: headers, body: body });
      var bodyText = await res.text();
      resolveLater(id, true, { ok: res.ok, status: res.status, bodyText: bodyText });
    } catch (err) {
      resolveLater(id, true, { ok: false, status: 0, error: err && err.message ? err.message : String(err) });
    }
  }

  window.webkit = window.webkit || {};
  window.webkit.messageHandlers = window.webkit.messageHandlers || {};
  window.webkit.messageHandlers.bfTabletBridge = {
    postMessage: function (raw) {
      var msg;
      try { msg = typeof raw === 'string' ? JSON.parse(raw) : raw; } catch (_) { return; }
      var id = msg && msg.id;
      var method = msg && msg.method;
      var params = (msg && msg.params) || {};
      if (!id || !method) return;

      if (method === 'rpc.http') {
        void handleRpcHttp(id, params);
        return;
      }
      if (method === 'secure_storage.get') {
        var val = secureStore.has(params.key) ? secureStore.get(params.key) : null;
        resolveLater(id, true, val);
        return;
      }
      if (method === 'secure_storage.set') {
        secureStore.set(String(params.key || ''), String(params.value || ''));
        resolveLater(id, true, { ok: true });
        return;
      }
      window.__bfE2eBridgeLog.push({ method: method, params: params, ts: Date.now() });
      if (method === 'host.set_window_theme' || method === 'host.open_external') {
        resolveLater(id, true, { ok: true });
        return;
      }
      if (method === 'pair.discover_lan') {
        resolveLater(id, true, { ok: true, peers: [] });
        return;
      }
      if (method === 'pair.primary' || method === 'pair.login') {
        resolveLater(id, true, Object.assign({ ok: true }, window.__BF_TABLET_BOOT__));
        return;
      }
      resolveLater(id, true, { ok: true });
    }
  };
})();
${shimSource}
`;

// Inject synchronously into the renderer main world while keeping contextIsolation: true
void webFrame.executeJavaScript(mainWorldBootstrap, false);
