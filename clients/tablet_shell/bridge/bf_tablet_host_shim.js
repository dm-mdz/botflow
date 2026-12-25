(function installBotFlowTabletHostShim(globalScope) {
  'use strict';

  var ALLOWED_SECURE_KEYS = {
    bf_paired_primary_v1: true,
    bf_tablet_device_id: true,
    bf_auth_token: true,
  };

  var bootConfig = globalScope.__BF_TABLET_BOOT__ || {};
  var platform = bootConfig.hostPlatform === 'android_tablet' ? 'android_tablet' : 'ipad';
  var reqSeq = 0;
  var pendingRequests = Object.create(null);
  var activeMicChunkCb = null;

  var runtimeCreds = {
    apiBaseUrl: typeof bootConfig.apiBaseUrl === 'string' ? bootConfig.apiBaseUrl : '',
    wsUrl: typeof bootConfig.wsUrl === 'string' ? bootConfig.wsUrl : '',
    authToken: typeof bootConfig.authToken === 'string' ? bootConfig.authToken : '',
    primaryDeviceName:
      typeof bootConfig.primaryDeviceName === 'string' ? bootConfig.primaryDeviceName : '',
  };

  function postToNative(method, params) {
    return new Promise(function (resolve, reject) {
      var id = 'bf_req_' + (++reqSeq);
      pendingRequests[id] = { resolve: resolve, reject: reject };
      var payload = JSON.stringify({ id: id, method: method, params: params || {} });

      try {
        if (
          globalScope.webkit &&
          globalScope.webkit.messageHandlers &&
          globalScope.webkit.messageHandlers.bfTabletBridge
        ) {
          globalScope.webkit.messageHandlers.bfTabletBridge.postMessage(payload);
          return;
        }
        if (
          globalScope.BfTabletNative &&
          typeof globalScope.BfTabletNative.postMessage === 'function'
        ) {
          globalScope.BfTabletNative.postMessage(payload);
          return;
        }
      } catch (err) {
        delete pendingRequests[id];
        reject(err);
        return;
      }

      delete pendingRequests[id];
      reject(new Error('tablet native bridge unavailable'));
    });
  }

  globalScope.__bfTabletNativeResolve = function (id, ok, result, error) {
    var entry = pendingRequests[id];
    if (!entry) return;
    delete pendingRequests[id];
    if (ok) {
      entry.resolve(result);
    } else {
      entry.reject(new Error(error || 'native bridge call failed'));
    }
  };

  globalScope.__bfTabletNativeMicChunk = function (chunk) {
    if (typeof activeMicChunkCb !== 'function' || !chunk) return;
    try {
      activeMicChunkCb({
        pcm16leBase64: String(chunk.pcm16leBase64 || ''),
        sampleRate: Number(chunk.sampleRate || 16000),
        rmsLevel: Number(chunk.rmsLevel || 0),
        elapsedMs: Number(chunk.elapsedMs || 0),
        meterOnly: Boolean(chunk.meterOnly),
      });
    } catch (_) {
      // Ignore callback errors to keep audio capture loop healthy.
    }
  };

  globalScope.__bfTabletSetKeyboardInset = function (px) {
    var n = Number(px);
    var clamped = Number.isFinite(n) && n > 0 ? Math.round(n) : 0;
    if (typeof document !== 'undefined' && document.documentElement) {
      document.documentElement.style.setProperty('--bf-kb-inset', clamped + 'px');
      document.documentElement.dataset.kbOpen = clamped > 0 ? 'true' : 'false';
    }
    if (typeof globalScope.dispatchEvent === 'function' && typeof CustomEvent === 'function') {
      globalScope.dispatchEvent(
        new CustomEvent('bf-keyboard-inset', { detail: { insetPx: clamped } }),
      );
    }
  };

  globalScope.__bfTabletDidEnterBackground = function () {
    if (typeof document !== 'undefined' && document.documentElement) {
      document.documentElement.classList.add('bf-window-hidden', 'bf-doc-hidden');
    }
    if (typeof globalScope.dispatchEvent === 'function' && typeof CustomEvent === 'function') {
      globalScope.dispatchEvent(
        new CustomEvent('bf-tablet-background', { detail: { tsMs: Date.now() } }),
      );
    }
  };

  globalScope.__bfTabletDidBecomeActive = function () {
    if (typeof document !== 'undefined' && document.documentElement && !document.hidden) {
      document.documentElement.classList.remove('bf-window-hidden', 'bf-doc-hidden');
    }
    if (typeof globalScope.dispatchEvent === 'function' && typeof CustomEvent === 'function') {
      globalScope.dispatchEvent(
        new CustomEvent('bf-tablet-resume', { detail: { tsMs: Date.now() } }),
      );
    }
  };

  globalScope.__bfTabletApplyCredentials = function (creds) {
    if (!creds || typeof creds !== 'object') return;
    if (typeof creds.apiBaseUrl === 'string' && creds.apiBaseUrl) {
      runtimeCreds.apiBaseUrl = creds.apiBaseUrl;
    }
    if (typeof creds.wsUrl === 'string' && creds.wsUrl) {
      runtimeCreds.wsUrl = creds.wsUrl;
    }
    if (typeof creds.authToken === 'string' && creds.authToken) {
      runtimeCreds.authToken = creds.authToken;
    }
    if (typeof creds.primaryDeviceName === 'string' && creds.primaryDeviceName) {
      runtimeCreds.primaryDeviceName = creds.primaryDeviceName;
    }
  };

  function validateSecureKey(key) {
    return typeof key === 'string' && Object.prototype.hasOwnProperty.call(ALLOWED_SECURE_KEYS, key);
  }

  function openExternalPathImpl(targetPath) {
    return postToNative('host.open_external', { target: String(targetPath || '') })
      .then(function () {
        return { ok: true };
      })
      .catch(function (err) {
        return { ok: false, error: err && err.message ? err.message : '无法打开外部链接' };
      });
  }

  globalScope.bfHost = {
    isControlOnly: true,
    hostPlatform: platform,
    windowChromeStyle: 'linux',

    get apiBaseUrl() {
      return runtimeCreds.apiBaseUrl;
    },
    get wsUrl() {
      return runtimeCreds.wsUrl;
    },
    get authToken() {
      return runtimeCreds.authToken;
    },
    get primaryDeviceName() {
      return runtimeCreds.primaryDeviceName;
    },

    async nativePairPrimary(opts) {
      try {
        var res = await postToNative('pair.primary', opts || {});
        if (res && res.ok) {
          globalScope.__bfTabletApplyCredentials(res);
        }
        return res || { ok: false, error: '配对结果为空' };
      } catch (err) {
        return { ok: false, error: err && err.message ? err.message : '原生扫码配对失败' };
      }
    },

    async nativeLoginPrimary(params) {
      try {
        var res = await postToNative('pair.login', params || {});
        if (res && res.ok) {
          globalScope.__bfTabletApplyCredentials(res);
        }
        return res || { ok: false, error: '登录结果为空' };
      } catch (err) {
        return { ok: false, error: err && err.message ? err.message : '连接主电脑登录失败' };
      }
    },

    async nativeDiscoverLan() {
      try {
        var res = await postToNative('pair.discover_lan', {});
        if (res && res.ok && Array.isArray(res.peers)) {
          return { ok: true, peers: res.peers };
        }
        return { ok: false, peers: [], error: (res && res.error) || '未发现局域网主电脑' };
      } catch (err) {
        return {
          ok: false,
          peers: [],
          error: err && err.message ? err.message : '局域网扫描失败',
        };
      }
    },

    async nativeHttpRequest(req) {
      try {
        return await postToNative('rpc.http', req || {});
      } catch (err) {
        return {
          ok: false,
          status: 0,
          error: err && err.message ? err.message : '原生网络请求失败',
        };
      }
    },

    setWindowTheme(theme) {
      return postToNative('host.set_window_theme', {
        theme: theme === 'dark' ? 'dark' : 'light',
      }).catch(function () {});
    },

    async nativeSecureStorageGet(key) {
      if (!validateSecureKey(key)) return null;
      try {
        var res = await postToNative('secure_storage.get', { key: key });
        return typeof res === 'string' ? res : null;
      } catch (_) {
        return null;
      }
    },

    async nativeSecureStorageSet(key, value) {
      if (!validateSecureKey(key)) {
        return { ok: false, error: '安全存储键不在白名单内' };
      }
      try {
        await postToNative('secure_storage.set', { key: key, value: String(value || '') });
        return { ok: true };
      } catch (err) {
        return { ok: false, error: err && err.message ? err.message : '安全存储写入失败' };
      }
    },

    async nativeMicStart(onChunk) {
      activeMicChunkCb = typeof onChunk === 'function' ? onChunk : null;
      try {
        await postToNative('mic.start', { sampleRate: 16000, frameMs: 100 });
        return { ok: true };
      } catch (err) {
        activeMicChunkCb = null;
        return { ok: false, error: err && err.message ? err.message : '原生麦克风启动失败' };
      }
    },

    async nativeMicStop() {
      // Keep `activeMicChunkCb` alive until native `mic.stop` resolves so any flushed
      // tail PCM chunk emitted before resolution is delivered to VoiceRecorderController.
      var cb = activeMicChunkCb;
      try {
        await postToNative('mic.stop', {});
        return { ok: true };
      } catch (err) {
        return { ok: false, error: err && err.message ? err.message : '原生麦克风停止失败' };
      } finally {
        if (activeMicChunkCb === cb) {
          activeMicChunkCb = null;
        }
      }
    },

    nativeH264: {
      async attach(targetDeviceId, rect) {
        try {
          await postToNative('h264.attach', {
            targetDeviceId: String(targetDeviceId || ''),
            rect: rect || { x: 0, y: 0, width: 0, height: 0 },
          });
          return { ok: true };
        } catch (err) {
          return { ok: false, error: err && err.message ? err.message : '原生 H.264 贴层挂载失败' };
        }
      },
      async updateBounds(rect) {
        await postToNative('h264.update_bounds', {
          rect: rect || { x: 0, y: 0, width: 0, height: 0 },
        }).catch(function () {});
      },
      async detach() {
        await postToNative('h264.detach', {}).catch(function () {});
      },
    },

    async writeClipboardText(text) {
      try {
        var res = await postToNative('host.clipboard_write', { text: String(text == null ? '' : text) });
        return res && res.ok === true
          ? { ok: true }
          : { ok: false, error: (res && res.error) || 'clipboard write rejected' };
      } catch (err) {
        return { ok: false, error: err && err.message ? err.message : 'clipboard write rejected' };
      }
    },

    openExternalPath(targetPath) {
      return openExternalPathImpl(targetPath);
    },

    openPathSafe(targetPath) {
      return openExternalPathImpl(targetPath);
    },

    async downloadAndShareFile(req) {
      try {
        var res = await postToNative('host.download_file', req || {});
        if (res && typeof res === 'object') {
          return { ok: Boolean(res.ok), error: res.error ? String(res.error) : undefined };
        }
        return { ok: true };
      } catch (err) {
        return { ok: false, error: err && err.message ? err.message : '原生文件保存失败' };
      }
    },
  };
})(typeof window !== 'undefined' ? window : globalThis);
