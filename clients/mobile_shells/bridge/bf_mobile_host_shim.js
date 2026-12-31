(function installBotFlowMobileHostShim(globalScope) {
  'use strict';

  var ALLOWED_SECURE_KEYS = { bf_paired_primary_v1: true, bf_tablet_device_id: true, bf_auth_token: true, bf_accounts_vault_v2: true };
  var ALLOWED_HAPTIC_STYLES = { light: true, medium: true, heavy: true, soft: true, rigid: true, selection: true, success: true, warning: true, error: true };
  var FORBIDDEN_METHODS = [['tool', 'cu', 'lease', 'release'].join('.'), ['tool', 'browser', 'autofill'].join('.')];
  var FORBIDDEN_CODES = [5664 + 1, 5652];
  var FORBIDDEN_CODE_STRS = [String(5664 + 1), String(5652)];
  var FORBIDDEN_KEYS = ['method', 'code', 'rpc', 'link_id', 'linkId', 'rpc_id', 'rpcId', 'cmd'];
  var FORBIDDEN_QUERY_KEYS = ['method', 'code', 'rpc', 'link_id', 'linkid', 'rpc_id', 'rpcid', 'cmd'];
  var FORBIDDEN_BODY_RE = /("(?:method|cmd)"\s*:\s*"?(?:tool\.cu\.lease\.release|tool\.browser\.autofill|5665|5652)\b"?|"(?:code|rpc|link_id|linkId|rpc_id|rpcId)"\s*:\s*"?(?:5665|5652)\b"?)/i;
  var FORBIDDEN_URL_RE = /(?:[/?&=](?:5665|5652)(?:\b|[/?#&])|tool\.cu\.lease\.release|tool\.browser\.autofill)/i;
  var SCHEME_RE = /^([a-zA-Z][a-zA-Z0-9+.-]*):/;
  var ZERO_RECT = { x: 0, y: 0, width: 0, height: 0 };

  function normalizeHapticStyle(style) {
    var key = String(style || 'medium').trim().toLowerCase();
    return Object.prototype.hasOwnProperty.call(ALLOWED_HAPTIC_STYLES, key) ? key : 'medium';
  }
  function errMsg(err, fallback) { return err && err.message ? String(err.message) : fallback; }

  function decodeBase64Strict(rawB64) {
    if (typeof rawB64 !== 'string' || !rawB64.trim()) return { ok: true, text: '' };
    var compact = rawB64.replace(/\s+/g, '');
    if (!/^[A-Za-z0-9+/]*={0,2}$/.test(compact) || compact.length % 4 === 1) return { ok: false, text: '' };
    try {
      if (typeof globalScope.atob === 'function') return { ok: true, text: globalScope.atob(compact) };
      if (typeof Buffer === 'function' && typeof Buffer.from === 'function') return { ok: true, text: Buffer.from(compact, 'base64').toString('utf8') };
    } catch (_) { return { ok: false, text: '' }; }
    return { ok: false, text: '' };
  }

  function isForbiddenDict(obj) {
    if (!obj || typeof obj !== 'object') return false;
    if (Array.isArray(obj)) {
      for (var idx = 0; idx < obj.length; idx += 1) if (isForbiddenDict(obj[idx])) return true;
      return false;
    }
    for (var i = 0; i < FORBIDDEN_KEYS.length; i += 1) {
      var k = FORBIDDEN_KEYS[i];
      if (!Object.prototype.hasOwnProperty.call(obj, k)) continue;
      var v = obj[k];
      if (typeof v === 'number' && Number.isFinite(v) && FORBIDDEN_CODES.indexOf(v) >= 0) return true;
      if (typeof v === 'string') {
        var norm = v.trim().toLowerCase();
        if (FORBIDDEN_METHODS.indexOf(norm) >= 0 || FORBIDDEN_CODE_STRS.indexOf(norm) >= 0) return true;
      }
    }
    return false;
  }

  function isForbiddenText(text) {
    if (typeof text !== 'string' || !text) return false;
    if (FORBIDDEN_BODY_RE.test(text)) return true;
    var lower = text.toLowerCase();
    for (var i = 0; i < FORBIDDEN_METHODS.length; i += 1) if (lower.indexOf(FORBIDDEN_METHODS[i]) >= 0) return true;
    try { if (isForbiddenDict(JSON.parse(text))) return true; } catch (_) {}
    return false;
  }

  function isForbiddenUrl(rawUrl) {
    if (typeof rawUrl !== 'string' || !rawUrl.trim()) return false;
    var candidates = [rawUrl.trim()];
    try { var dec = decodeURIComponent(candidates[0]); if (dec !== candidates[0]) candidates.push(dec); } catch (_) {}
    for (var c = 0; c < candidates.length; c += 1) {
      var u = candidates[c];
      if (FORBIDDEN_URL_RE.test(u)) return true;
      var lower = u.toLowerCase();
      var segs = lower.split('?')[0].split('#')[0].split('/');
      for (var s = 0; s < segs.length; s += 1) {
        if (FORBIDDEN_CODE_STRS.indexOf(segs[s]) >= 0 || FORBIDDEN_METHODS.indexOf(segs[s]) >= 0) return true;
      }
      var qIdx = lower.indexOf('?');
      if (qIdx >= 0) {
        var pairs = lower.slice(qIdx + 1).split('#')[0].split('&');
        for (var q = 0; q < pairs.length; q += 1) {
          var eq = pairs[q].indexOf('=');
          if (eq <= 0) continue;
          var qk = pairs[q].slice(0, eq).trim();
          var qv = pairs[q].slice(eq + 1).trim();
          if (FORBIDDEN_QUERY_KEYS.indexOf(qk) >= 0 && (FORBIDDEN_METHODS.indexOf(qv) >= 0 || FORBIDDEN_CODE_STRS.indexOf(qv) >= 0)) return true;
        }
      }
    }
    return false;
  }

  function isForbiddenControlOnlyReq(req) {
    if (!req || typeof req !== 'object') return false;
    if (isForbiddenUrl(req.url)) return true;
    if (typeof req.bodyBase64 === 'string' && req.bodyBase64.trim()) {
      var decoded = decodeBase64Strict(req.bodyBase64);
      if (!decoded.ok || (decoded.text && isForbiddenText(decoded.text))) return true;
    }
    if (typeof req.bodyText === 'string' && isForbiddenText(req.bodyText)) return true;
    if (typeof req.body === 'string' && req.body) {
      if (isForbiddenText(req.body)) return true;
      var decodedBody = decodeBase64Strict(req.body);
      if (decodedBody.ok && decodedBody.text && isForbiddenText(decodedBody.text)) return true;
    } else if (req.body && typeof req.body === 'object') {
      if (isForbiddenDict(req.body)) return true;
      try { if (isForbiddenText(JSON.stringify(req.body))) return true; } catch (_) { return true; }
    }
    return false;
  }

  function validatePreviewHttpUrl(rawUrl) {
    var trimmed = String(rawUrl || '').trim();
    var m = SCHEME_RE.exec(trimmed);
    var scheme = m ? m[1].toLowerCase() : 'invalid';
    if ((scheme === 'http' || scheme === 'https') && /^https?:\/\/[^/\s]+/i.test(trimmed)) return { allowed: true, rejectedScheme: undefined };
    return { allowed: false, rejectedScheme: scheme };
  }

  function getNativeTransport() {
    var handlers = globalScope.webkit && globalScope.webkit.messageHandlers;
    if (handlers) {
      if (handlers.bfTabletBridge && typeof handlers.bfTabletBridge.postMessage === 'function') return { kind: 'ios', handler: handlers.bfTabletBridge };
      if (handlers.bfHost && typeof handlers.bfHost.postMessage === 'function') return { kind: 'ios', handler: handlers.bfHost };
    }
    if (globalScope.BfTabletNative && typeof globalScope.BfTabletNative.postMessage === 'function') return { kind: 'android', handler: globalScope.BfTabletNative };
    if (globalScope.BfArkHost && typeof globalScope.BfArkHost.postMessage === 'function') return { kind: 'harmonyos', handler: globalScope.BfArkHost };
    return null;
  }

  function isIosTransport() {
    var t = getNativeTransport();
    return t ? t.kind === 'ios' : platform === 'ios' || platform === 'ipad';
  }

  var bootConfig = globalScope.__BF_MOBILE_BOOT__ || globalScope.__BF_TABLET_BOOT__ || {};
  var detectedTransport = getNativeTransport();
  var platform = typeof bootConfig.hostPlatform === 'string' && bootConfig.hostPlatform
    ? bootConfig.hostPlatform : detectedTransport ? detectedTransport.kind : 'ios';
  var formFactor = typeof bootConfig.formFactor === 'string' && bootConfig.formFactor
    ? bootConfig.formFactor : platform === 'ipad' || platform === 'android_tablet' ? 'tablet' : 'phone';
  var sizeClass = typeof bootConfig.sizeClass === 'string' && bootConfig.sizeClass
    ? bootConfig.sizeClass : formFactor === 'phone' ? 'compact' : 'regular';

  var reqSeq = 0, micGen = 0, baselineViewportH = 0, baselineOrientation = '';
  var pendingRequests = Object.create(null);
  var activeMicChunkCb = null, activeMicErrorCb = null;
  var memPressureListeners = [], viewportListeners = [], networkTypeListeners = [];
  var lifecycleStateListeners = [], notifTapListeners = [], remoteDeskMetricsListeners = [];
  var remoteDeskFatalListeners = [], remoteDeskReadyListeners = [], remoteDeskStateListeners = [];
  var remoteDeskPresentationListeners = [], remoteDeskDisplaySetListeners = [];
  var remoteDeskExitListeners = [], remoteDeskSecInputListeners = [], asrEventListeners = [];
  var lastViewportMetrics = null, lastImeResizeMode = '', lastNetworkType = '', lastLifecycleState = 'resumed', lastRemoteDeskState = null;
  var runtimeCreds = {
    apiBaseUrl: typeof bootConfig.apiBaseUrl === 'string' ? bootConfig.apiBaseUrl : '',
    wsUrl: typeof bootConfig.wsUrl === 'string' ? bootConfig.wsUrl : '',
    authToken: typeof bootConfig.authToken === 'string' ? bootConfig.authToken : '',
    primaryDeviceName: typeof bootConfig.primaryDeviceName === 'string' ? bootConfig.primaryDeviceName : '',
  };

  function postToNative(method, params) {
    return new Promise(function (resolve, reject) {
      var id = 'bf_req_' + (++reqSeq);
      var timer = null;
      if ((method === 'remote_desk.close' || method === 'remote_desk.release_all' || method === 'remote_desk.send_release_all') && typeof setTimeout === 'function') {
        timer = setTimeout(function () {
          var stale = pendingRequests[id];
          if (!stale) return;
          delete pendingRequests[id];
          stale.reject(new Error('native bridge timeout: ' + method));
        }, 4000);
      }
      pendingRequests[id] = { resolve: resolve, reject: reject, timer: timer };
      var payload = JSON.stringify({ id: id, method: method, params: params || {} });
      var transport = getNativeTransport();
      if (!transport) {
        if (timer !== null && typeof clearTimeout === 'function') clearTimeout(timer);
        delete pendingRequests[id];
        reject(new Error('mobile native bridge unavailable'));
        return;
      }
      try {
        transport.handler.postMessage(payload);
      } catch (err) {
        if (timer !== null && typeof clearTimeout === 'function') clearTimeout(timer);
        delete pendingRequests[id];
        reject(err);
      }
    });
  }

  function normalizeNativeOpResult(res, fallbackErr) {
    if (res && typeof res === 'object') {
      return res.ok === true
        ? Object.assign({}, res, { ok: true })
        : Object.assign({}, res, { ok: false, error: res.error ? String(res.error) : fallbackErr });
    }
    return { ok: false, error: fallbackErr };
  }

  function callCanonicalOp(method, params) {
    return postToNative(method, params || {})
      .then(function (res) { return normalizeNativeOpResult(res, 'unsupported_on_host'); })
      .catch(function (err) { return { ok: false, error: errMsg(err, 'unsupported_on_host') }; });
  }

  function callOk(method, params, fallbackErr) {
    return postToNative(method, params || {})
      .then(function (res) {
        return res && typeof res === 'object' && res.ok === true
          ? { ok: true }
          : { ok: false, error: (res && typeof res === 'object' && res.error) ? String(res.error) : fallbackErr };
      })
      .catch(function (err) { return { ok: false, error: errMsg(err, fallbackErr) }; });
  }

  function resolveBridge(id, ok, result, error) {
    var entry = pendingRequests[id];
    if (!entry) return;
    if (entry.timer !== null && entry.timer !== undefined && typeof clearTimeout === 'function') clearTimeout(entry.timer);
    delete pendingRequests[id];
    if (ok) entry.resolve(result);
    else entry.reject(new Error(error || 'native bridge call failed'));
  }
  globalScope.__bfHostResolve = resolveBridge;
  globalScope.__bfTabletNativeResolve = resolveBridge;

  function dispatchHostEvent(name, detail) {
    if (typeof globalScope.dispatchEvent === 'function' && typeof CustomEvent === 'function') {
      globalScope.dispatchEvent(new CustomEvent(name, { detail: detail }));
    }
  }
  function warnShim(tag, err) {
    if (typeof console !== 'undefined' && typeof console.warn === 'function') console.warn('[bf-shim] ' + tag, err);
  }
  function emitListeners(list, value, eventName, eventDetail) {
    for (var i = 0; i < list.length; i += 1) {
      try { list[i](value); } catch (err) { warnShim('listener:' + (eventName || 'cb'), err); }
    }
    if (eventName) dispatchHostEvent(eventName, eventDetail !== undefined ? eventDetail : value);
  }
  function addListener(list, cb) {
    if (typeof cb !== 'function') return function () {};
    list.push(cb);
    return function () { var idx = list.indexOf(cb); if (idx >= 0) list.splice(idx, 1); };
  }
  function addStickyListener(list, cb, getVal) {
    var unsub = addListener(list, cb);
    if (typeof cb === 'function') {
      var val = getVal();
      if (val !== null && val !== '') { try { cb(val); } catch (err) { warnShim('sticky_listener', err); } }
    }
    return unsub;
  }
  function safeNonNegInt(val, fallback) {
    var n = Number(val);
    return Number.isFinite(n) ? Math.max(0, Math.round(n)) : fallback;
  }
  function isAndroidPlatform() { return platform === 'android' || platform === 'android_tablet'; }
  function applySafeAreaVars(top, bottom, left, right) {
    if (typeof document === 'undefined' || !document.documentElement) return;
    var s = document.documentElement.style;
    var pairs = [['--bf-safe-top', top], ['--bf-safe-bottom', bottom], ['--bf-safe-left', left], ['--bf-safe-right', right]];
    for (var i = 0; i < pairs.length; i += 1) s.setProperty(pairs[i][0], pairs[i][1] + 'px');
  }
  function resolveEffectiveKeyboardInset(rawKb, metrics) {
    var curW = safeNonNegInt(globalScope.innerWidth, 0);
    var curH = safeNonNegInt(globalScope.innerHeight, 0);
    var ori = (metrics && (metrics.orientation === 'landscape' || metrics.orientation === 'portrait'))
      ? metrics.orientation : (curW > curH ? 'landscape' : 'portrait');
    if (ori !== baselineOrientation) { baselineOrientation = ori; baselineViewportH = 0; }
    if (rawKb <= 0) {
      if (curH > baselineViewportH) baselineViewportH = curH;
      var mH = metrics ? safeNonNegInt(metrics.height, 0) : 0;
      if (mH > baselineViewportH) baselineViewportH = mH;
      return 0;
    }
    var mode = (metrics && metrics.imeResizeMode) || lastImeResizeMode;
    if (mode === 'native_resize') return 0;
    if (mode === 'adjustNothing' || !isAndroidPlatform()) return rawKb;
    var refH = baselineViewportH || (lastViewportMetrics ? lastViewportMetrics.height : 0) || (metrics ? safeNonNegInt(metrics.height, 0) : 0);
    var shrunk = refH > 0 && curH > 0 ? Math.max(0, refH - curH) : 0;
    var alreadyResized = shrunk >= 40 ? Math.min(rawKb, shrunk) : 0;
    return Math.max(0, rawKb - alreadyResized);
  }
  function applyKeyboardVars(effectivePx, rawPx) {
    if (typeof document === 'undefined' || !document.documentElement) return;
    var el = document.documentElement;
    var raw = rawPx !== undefined ? rawPx : effectivePx;
    el.dataset.bfNativeKbOwner = '1';
    el.dataset.kbOpen = raw > 0 ? 'true' : 'false';
    el.style.setProperty('--bf-kb-inset', effectivePx + 'px');
    el.style.setProperty('--bf-kb-height', effectivePx + 'px');
  }
  if (typeof document !== 'undefined' && document.documentElement) document.documentElement.dataset.bfNativeKbOwner = '1';

  function normalizeViewportMetrics(metrics) {
    if (typeof metrics.formFactor === 'string' && metrics.formFactor) formFactor = metrics.formFactor;
    if (typeof metrics.sizeClass === 'string' && metrics.sizeClass) sizeClass = metrics.sizeClass;
    var width = safeNonNegInt(metrics.width, 0);
    var height = safeNonNegInt(metrics.height, 0);
    var rawKb = safeNonNegInt(metrics.keyboardHeight, 0);
    var orientation = metrics.orientation === 'landscape' || metrics.orientation === 'portrait'
      ? metrics.orientation : (width > height ? 'landscape' : 'portrait');
    if (typeof metrics.imeResizeMode === 'string' && metrics.imeResizeMode) lastImeResizeMode = metrics.imeResizeMode;
    var effectiveKb = resolveEffectiveKeyboardInset(rawKb, { height: height, orientation: orientation, imeResizeMode: metrics.imeResizeMode });
    return {
      width: width, height: height, formFactor: formFactor, sizeClass: sizeClass === 'regular' ? 'regular' : 'compact',
      orientation: orientation, posture: metrics.posture === 'half-opened' ? 'half-opened' : 'flat', folded: Boolean(metrics.folded),
      safeAreaTop: safeNonNegInt(metrics.safeAreaTop, 0), safeAreaBottom: safeNonNegInt(metrics.safeAreaBottom, 0),
      safeAreaLeft: safeNonNegInt(metrics.safeAreaLeft, 0), safeAreaRight: safeNonNegInt(metrics.safeAreaRight, 0),
      keyboardHeight: effectiveKb, rawKeyboardHeight: rawKb,
    };
  }
  if (globalScope.__bfInitialViewportMetrics && typeof globalScope.__bfInitialViewportMetrics === 'object') {
    lastViewportMetrics = normalizeViewportMetrics(globalScope.__bfInitialViewportMetrics);
    applySafeAreaVars(lastViewportMetrics.safeAreaTop, lastViewportMetrics.safeAreaBottom, lastViewportMetrics.safeAreaLeft, lastViewportMetrics.safeAreaRight);
    applyKeyboardVars(lastViewportMetrics.keyboardHeight, lastViewportMetrics.rawKeyboardHeight);
  }

  globalScope.__bfTabletNativeMicChunk = function (chunk) {
    if (typeof activeMicChunkCb !== 'function' || !chunk) return;
    try {
      activeMicChunkCb({
        pcm16leBase64: String(chunk.pcm16leBase64 || ''), sampleRate: Number(chunk.sampleRate || 16000),
        rmsLevel: Number(chunk.rmsLevel || 0), elapsedMs: Number(chunk.elapsedMs || 0), meterOnly: Boolean(chunk.meterOnly),
      });
    } catch (err) { warnShim('mic_chunk', err); }
  };
  globalScope.__bfTabletNativeMicError = function (err) {
    var detail = {
      code: String((err && err.code) || 'MIC_RUNTIME_ERROR'),
      message: String((err && err.message) || (typeof err === 'string' ? err : 'native mic capture failed')),
    };
    if (typeof activeMicErrorCb === 'function') {
      try { activeMicErrorCb(detail); } catch (e) { warnShim('mic_error', e); }
    }
    dispatchHostEvent('bf-native-mic-error', detail);
  };
  globalScope.__bfHandleSystemBack = function (source) {
    var detail = { source: String(source || 'system'), handled: false, layer: '' };
    if (typeof globalScope.dispatchEvent !== 'function' || typeof CustomEvent !== 'function') return detail;
    var ev = new CustomEvent('bf:phone-back', { cancelable: true, detail: detail });
    globalScope.dispatchEvent(ev);
    if (ev.defaultPrevented) detail.handled = true;
    return detail;
  };
  globalScope.__bfTabletSetKeyboardInset = function (px) {
    var rawKb = safeNonNegInt(px, 0);
    var effectiveKb = resolveEffectiveKeyboardInset(rawKb, lastViewportMetrics);
    applyKeyboardVars(effectiveKb, rawKb);
    if (lastViewportMetrics) {
      lastViewportMetrics.keyboardHeight = effectiveKb;
      lastViewportMetrics.rawKeyboardHeight = rawKb;
    }
    dispatchHostEvent('bf-keyboard-inset', { insetPx: effectiveKb, rawInsetPx: rawKb });
  };
  globalScope.__bfHostSetSafeArea = function (insets) {
    if (!insets || typeof insets !== 'object') return;
    var top = safeNonNegInt(insets.top, 0);
    var bottom = safeNonNegInt(insets.bottom, 0);
    var left = safeNonNegInt(insets.left, 0);
    var right = safeNonNegInt(insets.right, 0);
    applySafeAreaVars(top, bottom, left, right);
    var next = lastViewportMetrics
      ? Object.assign({}, lastViewportMetrics)
      : normalizeViewportMetrics({ width: safeNonNegInt(globalScope.innerWidth, 0), height: safeNonNegInt(globalScope.innerHeight, 0), formFactor: formFactor, sizeClass: sizeClass });
    next.safeAreaTop = top;
    next.safeAreaBottom = bottom;
    next.safeAreaLeft = left;
    next.safeAreaRight = right;
    lastViewportMetrics = next;
    emitListeners(viewportListeners, Object.assign({}, next), 'bf-viewport-metrics');
  };
  globalScope.__bfHostViewportMetrics = function (metrics) {
    if (!metrics || typeof metrics !== 'object') return;
    var normalized = normalizeViewportMetrics(metrics);
    lastViewportMetrics = normalized;
    applySafeAreaVars(normalized.safeAreaTop, normalized.safeAreaBottom, normalized.safeAreaLeft, normalized.safeAreaRight);
    applyKeyboardVars(normalized.keyboardHeight, normalized.rawKeyboardHeight);
    dispatchHostEvent('bf-keyboard-inset', { insetPx: normalized.keyboardHeight, rawInsetPx: normalized.rawKeyboardHeight });
    emitListeners(viewportListeners, Object.assign({}, normalized), 'bf-viewport-metrics');
  };
  globalScope.__bfHostRotationSettled = function (info) {
    var p = info && typeof info === 'object' ? Object.assign({}, info) : {};
    baselineViewportH = 0;
    if (typeof globalScope.scrollTo === 'function') { try { globalScope.scrollTo(0, 0); } catch (_) {} }
    if (typeof document !== 'undefined') {
      if (document.documentElement) { document.documentElement.scrollTop = 0; document.documentElement.scrollLeft = 0; }
      if (document.body) { document.body.scrollTop = 0; document.body.scrollLeft = 0; }
      if (p.resetKeyboard) {
        var ae = document.activeElement;
        if (ae && ae !== document.body && ae !== document.documentElement && typeof ae.blur === 'function') { try { ae.blur(); } catch (_) {} }
      }
    }
    if (p.resetKeyboard) {
      p.keyboardHeight = 0; applyKeyboardVars(0, 0);
      if (lastViewportMetrics) { lastViewportMetrics.keyboardHeight = 0; lastViewportMetrics.rawKeyboardHeight = 0; }
      dispatchHostEvent('bf-keyboard-inset', { insetPx: 0, rawInsetPx: 0 });
    }
    if (safeNonNegInt(p.width, 0) > 0 || safeNonNegInt(p.height, 0) > 0) globalScope.__bfHostViewportMetrics(p);
    var rw = safeNonNegInt(p.width, safeNonNegInt(globalScope.innerWidth, 0)), rh = safeNonNegInt(p.height, safeNonNegInt(globalScope.innerHeight, 0));
    dispatchHostEvent('bf-orientation-settled', { width: rw, height: rh, orientation: p.orientation === 'landscape' || p.orientation === 'portrait' ? p.orientation : (rw > rh ? 'landscape' : 'portrait'), resetKeyboard: Boolean(p.resetKeyboard) });
  };
  globalScope.__bfHostNetworkType = function (rawType) {
    var t = String(rawType || '').trim().toLowerCase();
    var normalized = (t === 'wifi' || t === 'cellular' || t === 'ethernet' || t === 'none') ? t : 'none';
    lastNetworkType = normalized;
    emitListeners(networkTypeListeners, normalized, 'bf-network-type', { networkType: normalized });
  };
  globalScope.__bfHostLifecycleState = function (rawState) {
    var s = String(rawState || '').trim().toLowerCase();
    var normalized = (s === 'inactive' || s === 'paused' || s === 'resumed' || s === 'active') ? (s === 'active' ? 'resumed' : s) : 'resumed';
    lastLifecycleState = normalized;
    emitListeners(lifecycleStateListeners, normalized, 'bf-lifecycle-state', { state: normalized });
  };

  function normalizeNotifPayload(raw) {
    var src = raw && typeof raw === 'object' ? raw : {};
    var aid = String(src.approvalId || src.todoId || src.id || '').trim();
    var route = String(src.routeHint || src.route || '').trim();
    var out = Object.assign({}, src);
    if (aid) {
      out.id = String(src.id || aid);
      out.approvalId = aid;
      out.todoId = String(src.todoId || aid);
    }
    if (route) {
      out.route = route;
      out.routeHint = route;
    }
    return out;
  }

  var pendingNotifTap = null;
  globalScope.__bfHostNotificationTap = function (payload) {
    var detail = normalizeNotifPayload(payload);
    if (notifTapListeners.length === 0) pendingNotifTap = detail;
    emitListeners(notifTapListeners, detail, 'bf-notification-tap', detail);
  };
  globalScope.__bfHostMemoryPressure = function (level) {
    var lv = level === 'critical' ? 'critical' : level === 'normal' ? 'normal' : 'warning';
    emitListeners(memPressureListeners, lv, 'bf-memory-pressure', { level: lv });
  };
  globalScope.__bfHostRemoteDeskMetrics = function (metrics) {
    if (!metrics || typeof metrics !== 'object') return;
    emitListeners(remoteDeskMetricsListeners, {
      connectedAddr: String(metrics.connectedAddr || ''), decodeFps: Number(metrics.decodeFps || 0),
      rttMs: Number(metrics.rttMs || 0), packetLossPct: Number(metrics.packetLossPct || 0), audioActive: Boolean(metrics.audioActive),
    }, 'bf-remote-desk-metrics');
  };
  function emitRemoteDeskFatal(err) {
    if (!err || typeof err !== 'object') return;
    lastRemoteDeskState = null;
    emitListeners(remoteDeskFatalListeners, {
      code: String(err.code || 'REMOTE_DESK_FATAL'), message: String(err.message || 'remote desk session terminated'),
    }, 'bf-remote-desk-fatal-error');
  }
  globalScope.__bfHostRemoteDeskFatal = emitRemoteDeskFatal;
  globalScope.__bfHostRemoteDeskFatalError = emitRemoteDeskFatal;
  globalScope.__bfHostRemoteDeskReady = function (info) { emitListeners(remoteDeskReadyListeners, info && typeof info === 'object' ? info : {}, 'bf-remote-desk-ready'); };
  globalScope.__bfHostRemoteDeskState = function (st) {
    if (!st || typeof st !== 'object') return;
    lastRemoteDeskState = st;
    emitListeners(remoteDeskStateListeners, st, 'bf-remote-desk-state');
  };
  globalScope.__bfHostRemoteDeskPresentation = function (ev) {
    var mode = typeof ev === 'string' ? ev : ev && (ev.mode || ev.presentation);
    if (mode !== 'mini_centered' && mode !== 'fullscreen') return;
    var detail = { mode: mode, presentation: mode, raw: ev && typeof ev === 'object' ? ev : { mode: mode } };
    emitListeners(remoteDeskPresentationListeners, detail, 'bf-remote-desk-presentation', detail);
  };
  globalScope.__bfHostRemoteDeskDisplaySet = function (req) {
    if (!req || typeof req !== 'object') return;
    emitListeners(remoteDeskDisplaySetListeners, req, 'bf-remote-desk-display-set', req);
  };
  function emitRemoteDeskExit(ev) {
    lastRemoteDeskState = null;
    var reason = typeof ev === 'string' ? ev : String((ev && ev.reason) || 'user_close');
    var detail = { reason: reason, raw: ev && typeof ev === 'object' ? ev : { reason: reason } };
    emitListeners(remoteDeskExitListeners, detail, 'bf-remote-desk-closed', detail);
  }
  globalScope.__bfHostRemoteDeskExit = emitRemoteDeskExit;
  globalScope.__bfHostRemoteDeskClosed = emitRemoteDeskExit;
  globalScope.__bfHostRemoteDeskSecInput = function (ev) {
    emitListeners(remoteDeskSecInputListeners, ev && typeof ev === 'object' ? ev : {}, 'bf-remote-desk-sec-input');
  };

  function emitAsrEvent(ev) {
    if (!ev || typeof ev !== 'object') return;
    emitListeners(asrEventListeners, ev, 'bf-native-asr-event');
  }
  globalScope.__bfHostAsrEvent = emitAsrEvent;
  globalScope.__bfNativeAsrEvent = emitAsrEvent;

  globalScope.__bfTabletDidEnterBackground = function () {
    if (typeof document !== 'undefined' && document.documentElement) document.documentElement.classList.add('bf-window-hidden', 'bf-doc-hidden');
    dispatchHostEvent('bf-tablet-background', { tsMs: Date.now() });
  };
  globalScope.__bfTabletDidBecomeActive = function () {
    if (typeof document !== 'undefined' && document.documentElement) document.documentElement.classList.remove('bf-window-hidden', 'bf-doc-hidden');
    dispatchHostEvent('bf-tablet-resume', { tsMs: Date.now() });
  };
  globalScope.__bfTabletApplyCredentials = function (creds) {
    if (!creds || typeof creds !== 'object') return;
    var keys = ['apiBaseUrl', 'wsUrl', 'authToken', 'primaryDeviceName'];
    for (var i = 0; i < keys.length; i += 1) {
      if (typeof creds[keys[i]] === 'string' && creds[keys[i]]) runtimeCreds[keys[i]] = creds[keys[i]];
    }
  };

  function validateSecureKey(key) { return typeof key === 'string' && Object.prototype.hasOwnProperty.call(ALLOWED_SECURE_KEYS, key); }
  function openExternalPathImpl(targetPath) { return callOk('host.open_external', { target: String(targetPath || '') }, 'open external failed'); }

  var previewHandle = {
    async open(reqOrUrl, legacyTitle) {
      if (reqOrUrl && typeof reqOrUrl === 'object' && typeof reqOrUrl.inlineHtml === 'string' && reqOrUrl.inlineHtml && !reqOrUrl.url) {
        return postToNative('preview.open', reqOrUrl).catch(function (err) { return { ok: false, error: errMsg(err, 'preview open failed') }; });
      }
      var req = reqOrUrl && typeof reqOrUrl === 'object'
        ? { url: String(reqOrUrl.url || ''), title: String(reqOrUrl.title || ''), presentation: String(reqOrUrl.presentation || 'sheet') }
        : { url: String(reqOrUrl || ''), title: String(legacyTitle || ''), presentation: 'sheet' };
      if (reqOrUrl && typeof reqOrUrl === 'object' && reqOrUrl.verifyIsolationOnLoad) req.verifyIsolationOnLoad = true;
      var check = validatePreviewHttpUrl(req.url);
      if (!check.allowed) {
        return {
          ok: false, error: 'PREVIEW_SCHEME_DENIED',
          isolation: { ok: false, bfHostUndefined: true, nonPersistentStore: true, bridgeAbsent: true, rejectedScheme: check.rejectedScheme },
        };
      }
      return postToNative('preview.open', req).catch(function (err) { return { ok: false, error: errMsg(err, 'preview open failed') }; });
    },
    async close() { return callOk('preview.close', {}, 'preview close failed'); },
    async verifyIsolation() {
      return postToNative('preview.verify_isolation', {})
        .then(function (res) {
          return res && typeof res === 'object'
            ? {
                ok: Boolean(res.ok), bfHostUndefined: Boolean(res.bfHostUndefined),
                nonPersistentStore: Boolean(res.nonPersistentStore), bridgeAbsent: Boolean(res.bridgeAbsent),
                rejectedScheme: res.rejectedScheme ? String(res.rejectedScheme) : undefined,
              }
            : { ok: false, bfHostUndefined: false, nonPersistentStore: false, bridgeAbsent: false };
        })
        .catch(function (err) { return { ok: false, bfHostUndefined: false, nonPersistentStore: false, bridgeAbsent: false, error: errMsg(err, 'preview verify failed') }; });
    },
  };

  function callCachedStringOp(method, field, onVal) {
    return postToNative(method, {}).then(function (res) {
      if (typeof res === 'string' && res) {
        onVal(res);
        var quick = { ok: true };
        quick[field] = res;
        return quick;
      }
      var norm = normalizeNativeOpResult(res, 'unsupported_on_host');
      if (norm.ok && typeof norm[field] === 'string') onVal(norm[field]);
      return norm;
    }).catch(function (err) { return { ok: false, error: errMsg(err, 'unsupported_on_host') }; });
  }

  var bfHostObj = {
    isControlOnly: true, windowChromeStyle: 'linux',
    get hostPlatform() { return platform; },
    get formFactor() { return formFactor; },
    get sizeClass() { return sizeClass; },
    get apiBaseUrl() { return runtimeCreds.apiBaseUrl; },
    get wsUrl() { return runtimeCreds.wsUrl; },
    get authToken() { return runtimeCreds.authToken; },
    get primaryDeviceName() { return runtimeCreds.primaryDeviceName; },
    onMemoryPressure(cb) { return addListener(memPressureListeners, cb); },
    onViewportMetrics(cb) { return addStickyListener(viewportListeners, cb, function () { return lastViewportMetrics !== null ? Object.assign({}, lastViewportMetrics) : null; }); },
    onNetworkTypeChange(cb) { return addStickyListener(networkTypeListeners, cb, function () { return lastNetworkType; }); },
    onLifecycleStateChange(cb) { return addStickyListener(lifecycleStateListeners, cb, function () { return lastLifecycleState; }); },
    onNotificationTap(cb) { return addStickyListener(notifTapListeners, cb, function () { var cached = pendingNotifTap; pendingNotifTap = null; return cached; }); },
    qrScan(opts) { return callCanonicalOp('qr.scan', opts); },
    mediaPickAndUpload(opts) {
      var req = opts && typeof opts === 'object' ? Object.assign({}, opts) : {};
      if (req.deliveryTarget === 'inline_base64') {
        delete req.uploadUrl;
        if (!(Number(req.maxInlineBytes) > 0)) req.maxInlineBytes = 16777216;
      }
      return callCanonicalOp('media.pickAndUpload', req);
    },
    systemShare(req) { return callCanonicalOp('system.share', req); },
    notifLocal(req) { return callCanonicalOp('notif.local', normalizeNotifPayload(req)); },
    systemNetworkType() { return callCachedStringOp('system.networkType', 'networkType', function (v) { lastNetworkType = v; }); },
    lifecycleState() { return callCachedStringOp('lifecycle.state', 'state', function (v) { lastLifecycleState = v; }); },
    mobileSixBridges: {
      scanQr(opts) { return bfHostObj.qrScan(opts); },
      pickAndUploadMedia(req) { return bfHostObj.mediaPickAndUpload(req); },
      shareSystem(req) { return bfHostObj.systemShare(req); },
      notifyLocal(req) { return bfHostObj.notifLocal(req); },
      getNetworkType() { return bfHostObj.systemNetworkType(); },
      onNetworkTypeChange(cb) { return bfHostObj.onNetworkTypeChange(cb); },
      onLifecycleState(cb) { return bfHostObj.onLifecycleStateChange(cb); },
      onNotificationTap(cb) { return bfHostObj.onNotificationTap(cb); },
    },
    async nativePairPrimary(opts) {
      return postToNative('pair.primary', opts || {}).then(function (res) {
        if (res && res.ok) globalScope.__bfTabletApplyCredentials(res);
        return res || { ok: false, error: 'empty pair response' };
      }).catch(function (err) { return { ok: false, error: errMsg(err, 'native pair failed') }; });
    },
    async nativeLoginPrimary(params) {
      return postToNative('pair.login', params || {}).then(function (res) {
        if (res && res.ok) globalScope.__bfTabletApplyCredentials(res);
        return res || { ok: false, error: 'empty login response' };
      }).catch(function (err) { return { ok: false, error: errMsg(err, 'native login failed') }; });
    },
    async nativeDiscoverLan() {
      return postToNative('pair.discover_lan', {}).then(function (res) {
        return res && res.ok && Array.isArray(res.peers)
          ? { ok: true, peers: res.peers }
          : { ok: false, peers: [], error: (res && res.error) || 'no lan primary found' };
      }).catch(function (err) { return { ok: false, peers: [], error: errMsg(err, 'lan discovery failed') }; });
    },
    async nativeHttpRequest(req) {
      if (isForbiddenControlOnlyReq(req)) {
        return { ok: false, status: 403, bodyText: '', timeout: false, error: 'control_only_rpc_forbidden: privileged RPC 5665/5652 blocked' };
      }
      return postToNative('rpc.http', req || {})
        .then(function (res) {
          if (!res || typeof res !== 'object') return { ok: false, status: 0, bodyText: '', timeout: false, error: 'empty native http response' };
          var bodyText = typeof res.bodyText === 'string' ? res.bodyText : typeof res.body === 'string' ? res.body : '';
          return { ok: Boolean(res.ok), status: Number(res.status || 0), bodyText: bodyText, timeout: Boolean(res.timeout), error: res.error ? String(res.error) : undefined };
        })
        .catch(function (err) { return { ok: false, status: 0, bodyText: '', timeout: false, error: errMsg(err, 'native http failed') }; });
    },
    setWindowTheme(theme) {
      var t = String(theme || 'system').trim().toLowerCase();
      var mode = t === 'dark' || t === 'light' || t === 'system' ? t : 'system';
      return callOk('host.set_window_theme', { theme: mode }, 'set_window_theme_failed');
    },
    async triggerHaptic(style) {
      var normalized = normalizeHapticStyle(style);
      return postToNative('host.haptic_impact', { style: normalized }).then(function (res) {
        if (res && typeof res === 'object' && res.ok === true) return { ok: true, style: res.style ? String(res.style) : normalized };
        return { ok: false, style: normalized, error: (res && typeof res === 'object' && res.error) ? String(res.error) : 'unsupported_on_host' };
      }).catch(function (err) { return { ok: false, style: normalized, error: errMsg(err, 'unsupported_on_host') }; });
    },
    hapticImpact(style) { return this.triggerHaptic(style); },
    async nativeSecureStorageGet(key) {
      if (!validateSecureKey(key)) return null;
      return postToNative('secure_storage.get', { key: key }).then(function (res) { return typeof res === 'string' ? res : null; }).catch(function () { return null; });
    },
    async nativeSecureStorageSet(key, value) {
      if (!validateSecureKey(key)) return { ok: false, error: 'secure key rejected' };
      return callOk('secure_storage.set', { key: key, value: String(value || '') }, 'secure storage write failed');
    },
    async nativeMicStart(onChunk, onError) {
      var gen = ++micGen;
      activeMicChunkCb = typeof onChunk === 'function' ? onChunk : null;
      activeMicErrorCb = typeof onError === 'function' ? onError : null;
      return postToNative('mic.start', { sampleRate: 16000, frameMs: isIosTransport() ? 100 : 200 })
        .then(function (res) {
          if (gen !== micGen) {
            postToNative('mic.stop', {}).catch(function () {});
            return { ok: false, error: 'mic_start_cancelled' };
          }
          if (res && typeof res === 'object' && res.ok === true) return { ok: true };
          activeMicChunkCb = null;
          activeMicErrorCb = null;
          return { ok: false, error: (res && typeof res === 'object' && res.error) ? String(res.error) : 'mic start failed' };
        })
        .catch(function (err) {
          if (gen === micGen) {
            activeMicChunkCb = null;
            activeMicErrorCb = null;
          }
          return { ok: false, error: errMsg(err, 'mic start failed') };
        });
    },
    async nativeMicStop() {
      var cb = activeMicChunkCb;
      var errCb = activeMicErrorCb;
      micGen += 1;
      try {
        var res = await postToNative('mic.stop', {});
        return res && typeof res === 'object' && res.ok === true
          ? { ok: true }
          : { ok: false, error: (res && typeof res === 'object' && res.error) ? String(res.error) : 'mic stop failed' };
      } catch (err) {
        return { ok: false, error: errMsg(err, 'mic stop failed') };
      } finally {
        if (activeMicChunkCb === cb) activeMicChunkCb = null;
        if (activeMicErrorCb === errCb) activeMicErrorCb = null;
      }
    },
    asrProbe() { return postToNative('asr.probe', {}).catch(function (err) { return { ok: false, supported: false, engine: 'none', reason: errMsg(err, 'unsupported_on_host') }; }); },
    asrStart(opts) { return postToNative('asr.start', opts || {}).catch(function (err) { return { ok: false, error: errMsg(err, 'asr_start_failed') }; }); },
    asrStop(sessionId) { return postToNative('asr.stop', sessionId ? { sessionId: String(sessionId) } : {}).catch(function (err) { return { ok: false, error: errMsg(err, 'asr_stop_failed') }; }); },
    asrCancel(sessionId) { return postToNative('asr.cancel', sessionId ? { sessionId: String(sessionId) } : {}).catch(function (err) { return { ok: false, error: errMsg(err, 'asr_cancel_failed') }; }); },
    onAsrEvent(cb) { return addListener(asrEventListeners, cb); },
    nativeH264: {
      attach(targetDeviceId, rect) { return callOk('h264.attach', { targetDeviceId: String(targetDeviceId || ''), rect: rect || ZERO_RECT }, 'h264 attach failed'); },
      updateBounds(rect) { return callOk('h264.update_bounds', { rect: rect || ZERO_RECT }, 'h264_update_bounds_failed'); },
      detach() { return callOk('h264.detach', {}, 'h264_detach_failed'); },
    },
    writeClipboardText(text) { return callOk('host.clipboard_write', { text: String(text == null ? '' : text) }, 'clipboard write rejected'); },
    nativeReadClipboardImage() { return postToNative('host.read_clipboard_image', {}).catch(function (err) { return { ok: false, error: errMsg(err, 'unsupported_on_host') }; }); },
    openExternalPath(targetPath) { return openExternalPathImpl(targetPath); },
    openPathSafe(targetPath) { return openExternalPathImpl(targetPath); },
    downloadAndShareFile(req) {
      return postToNative('host.download_file', req || {})
        .then(function (res) { return res && typeof res === 'object' ? { ok: Boolean(res.ok), error: res.error ? String(res.error) : undefined } : { ok: false, error: 'download/share returned empty response' }; })
        .catch(function (err) { return { ok: false, error: errMsg(err, 'download/share failed') }; });
    },
    biometricInfo() { return postToNative('auth.biometric_info', {}).catch(function () { return { available: false, biometryType: 'none' }; }); },
    biometricVerify(reason, allowPasscode) { return postToNative('auth.biometric_verify', { reason: String(reason || ''), allowPasscode: allowPasscode !== false }).catch(function (err) { return { ok: false, error: errMsg(err, 'biometric_failed') }; }); },
    discoverBonjour(timeoutSec) { return postToNative('pair.discover_bonjour', { timeoutSec: Number(timeoutSec || 1.5) }).catch(function () { return { ok: false, hosts: [] }; }); },
    nativeMemoryInfo() { return postToNative('host.memory_info', {}).catch(function () { return { ok: false, physFootprintBytes: 0, physFootprintMB: 0 }; }); },
    simulateMemoryWarning(level) { return postToNative('host.simulate_memory_warning', { level: level || 'warning' }).catch(function () { return { ok: false }; }); },
    probeDisplayLayer(opts) { return postToNative('h264.probe_display_layer', opts || {}).catch(function (err) { return { ok: false, error: errMsg(err, 'probe_failed') }; }); },
    pocLog(line) { return postToNative('host.poc_log', { line: String(line || '') }).catch(function () { return { ok: false }; }); },
    micPermissionStatus() { return postToNative('mic.permission_status', {}).catch(function () { return { ok: false, permission: 'unknown' }; }); },
    spkiSelfCheck() { return postToNative('host.spki_selfcheck', {}).catch(function () { return { ok: false, pinValidatorOk: false }; }); },
    nativePreviewWebView: previewHandle,
    get previewWebView() { return previewHandle; },
    nativeRemoteDesk: {
      async openSession(ticket, rect) {
        lastRemoteDeskState = null;
        var t = ticket && typeof ticket === 'object' ? ticket : {};
        var ttlRaw = t.ticketTtlMs !== undefined ? t.ticketTtlMs : t.ticket_ttl_ms;
        var hostOs = String(t.hostOs || t.host_os || '');
        var hostName = String(t.hostName || t.deviceName || t.device_name || t.hostDeviceId || t.host_device_id || '');
        var caps = t.capabilities && typeof t.capabilities === 'object' ? t.capabilities : undefined;
        var noCursor = t.noCursor !== undefined ? Boolean(t.noCursor) : (t.no_cursor !== undefined ? Boolean(t.no_cursor) : true);
        var audioUpAvail = t.audioUpAvailable !== undefined ? Boolean(t.audioUpAvailable) : (t.audio_up_available !== undefined ? Boolean(t.audio_up_available) : Boolean(caps && caps.audio_up_available));
        var nativeTouch = t.nativeTouch !== undefined ? Boolean(t.nativeTouch) : (t.native_touch !== undefined ? Boolean(t.native_touch) : Boolean(caps && caps.native_touch));
        var supportsVd = t.supportsVirtualDisplay !== undefined ? Boolean(t.supportsVirtualDisplay) : (t.supports_virtual_display !== undefined ? Boolean(t.supports_virtual_display) : Boolean(caps && caps.virtual_display));
        var transportMode = String(t.transportMode || t.transport_mode || 'direct_udp');
        var hybridRelay = t.hybridRelay !== undefined ? Boolean(t.hybridRelay) : (t.hybrid_relay !== undefined ? Boolean(t.hybrid_relay) : (transportMode === 'hybrid' || Boolean(t.relay)));
        var viewProfile = String(t.viewProfile || t.view_profile || (t.presentation === 'fullscreen' ? 'full' : 'mini'));
        var presentation = String(t.presentation || (viewProfile === 'full' ? 'fullscreen' : 'mini_centered'));
        var payload = {
          ticket: Object.assign({}, t, {
            sessionId: String(t.sessionId || t.session_id || ''), protocol: String(t.protocol || 'af_direct_proto_v6'),
            masterKeyB64: String(t.masterKeyB64 || t.master_key_b64 || ''),
            ticketExpiresAtMs: Number(t.ticketExpiresAtMs || t.ticket_expires_at_ms || 0),
            hostAddrs: Array.isArray(t.hostAddrs) ? t.hostAddrs : (Array.isArray(t.host_addrs) ? t.host_addrs : []),
            videoPort: Number(t.videoPort || t.video_port || 0), inputPort: Number(t.inputPort || t.input_port || 0), audioPort: Number(t.audioPort || t.audio_port || 0),
            width: Number(t.width || 1920), height: Number(t.height || 1080), fps: Number(t.fps || 60),
            audioDown: t.audioDown !== false && t.audio_down !== false, audioUp: Boolean(t.audioUp || t.audio_up),
            audioUpAvailable: audioUpAvail, audio_up_available: audioUpAvail,
            inputMode: String(t.inputMode || t.input_mode || 'human_exclusive'),
            viewProfile: viewProfile, presentation: presentation,
            clipboardSync: Boolean(t.clipboardSync || t.clipboard_sync),
            skipClipboardSync: Boolean(t.skipClipboardSync || t.skip_clipboard_sync),
            transportMode: transportMode, hybridRelay: hybridRelay,
            hostOs: hostOs, host_os: hostOs,
            hostDeviceId: String(t.hostDeviceId || t.host_device_id || ''),
            hostName: hostName, deviceName: hostName,
            displayId: Number(t.displayId !== undefined ? t.displayId : (t.display_id || 0)),
            displays: Array.isArray(t.displays) ? t.displays : [],
            chroma444: Boolean(t.chroma444), noCursor: noCursor, no_cursor: noCursor,
            nativeTouch: nativeTouch, native_touch: nativeTouch,
            supportsVirtualDisplay: supportsVd,
            ...(ttlRaw !== undefined && Number.isFinite(Number(ttlRaw)) ? { ticketTtlMs: Number(ttlRaw), ticket_ttl_ms: Number(ttlRaw) } : {}),
            ...(caps ? { capabilities: caps } : {}),
            ...(t.relay && typeof t.relay === 'object' ? { relay: t.relay } : {}),
            ...(t.relaySubtype !== undefined ? { relaySubtype: Number(t.relaySubtype) } : {}),
            ...(t.locale ? { locale: String(t.locale) } : {}),
            ...(typeof t.useChineseUI === 'boolean' ? { useChineseUI: t.useChineseUI } : {}),
          }),
          rect: rect || ZERO_RECT,
        };
        var method = isIosTransport() ? 'remote_desk.open_session' : 'remote_desk.open';
        try {
          var promise = postToNative(method, payload);
          payload = null;
          var res = await promise;
          if (res && res.ok === true) return Object.assign({}, res, { ok: true });
          return { ok: false, error: (res && res.error) || 'remote_desk_open_failed', ...(res && res.errorCode ? { errorCode: res.errorCode } : {}) };
        } catch (err) {
          payload = null;
          return { ok: false, error: errMsg(err, 'remote_desk_open_failed') };
        }
      },
      updateBounds(rect) { return callOk('remote_desk.update_bounds', { rect: rect || ZERO_RECT }, 'remote_desk_update_bounds_failed'); },
      setPresentationMode(mode) { var m = String(mode || '').trim(); return (m !== 'mini_centered' && m !== 'fullscreen') ? Promise.resolve({ ok: false, error: 'invalid_presentation_mode' }) : callOk('remote_desk.set_presentation_mode', { mode: m }, 'remote_desk_presentation_mode_failed'); },
      setClipboardSync(opts) { var o = opts && typeof opts === 'object' ? opts : {}; return callOk('remote_desk.set_clipboard_sync', { clipboardSync: Boolean(o.clipboardSync), skipClipboardSync: Boolean(o.skipClipboardSync) }, 'remote_desk_clipboard_failed'); },
      setInputMode(mode) { return callOk('remote_desk.set_input_mode', { mode: String(mode || 'human_exclusive') }, 'remote_desk_input_mode_failed'); },
      setAudio(opts) { var o = opts && typeof opts === 'object' ? opts : {}; return callOk('remote_desk.set_audio', { audioDown: Boolean(o.audioDown), audioUp: Boolean(o.audioUp) }, 'remote_desk_audio_failed'); },
      sendReleaseAll() { return callOk(isIosTransport() ? 'remote_desk.send_release_all' : 'remote_desk.release_all', {}, 'remote_desk_release_all_failed'); },
      closeSession(reason) { lastRemoteDeskState = null; return callOk('remote_desk.close', { reason: String(reason || 'user_close') }, 'remote_desk_close_failed'); },
      setSoftKeyboard(visible) { return callOk('remote_desk.set_soft_keyboard', { visible: Boolean(visible) }, 'remote_desk_keyboard_failed'); },
      pushKey(keys) { return callOk('remote_desk.push_key', { keys: String(keys || '') }, 'remote_desk_key_failed'); },
      pushText(text) { return callOk('remote_desk.push_text', { text: String(text || '') }, 'remote_desk_text_failed'); },
      pushClipboard(text) { return callOk('remote_desk.push_clipboard', { text: String(text || '') }, 'remote_desk_clipboard_push_failed'); },
      setTouchMode(mode) { return callOk('remote_desk.set_touch_mode', { mode: String(mode || 'direct_mouse') }, 'remote_desk_touch_mode_failed'); },
      setOrientationMode(mode) { return callOk('remote_desk.set_orientation_mode', { mode: String(mode || 'auto') }, 'remote_desk_orientation_failed'); },
      onMetrics(cb) { return addListener(remoteDeskMetricsListeners, cb); }, onFatalError(cb) { return addListener(remoteDeskFatalListeners, cb); },
      onReady(cb) { return addListener(remoteDeskReadyListeners, cb); }, onState(cb) { return addStickyListener(remoteDeskStateListeners, cb, function () { return lastRemoteDeskState; }); },
      onPresentationRequested(cb) { return addListener(remoteDeskPresentationListeners, cb); }, onDisplaySetRequested(cb) { return addListener(remoteDeskDisplaySetListeners, cb); },
      onExitRequested(cb) { return addListener(remoteDeskExitListeners, cb); }, onSecInput(cb) { return addListener(remoteDeskSecInputListeners, cb); },
    },
  };
  globalScope.bfHost = bfHostObj;
  if (globalScope.botflow && typeof globalScope.botflow === 'object') globalScope.botflow.mobileSixBridges = bfHostObj.mobileSixBridges;
  else globalScope.botflow = bfHostObj;
})(typeof window !== 'undefined' ? window : globalThis);
