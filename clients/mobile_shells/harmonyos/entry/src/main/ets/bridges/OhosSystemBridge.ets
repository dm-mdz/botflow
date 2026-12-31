import { common, Want, wantAgent } from '@kit.AbilityKit';
import { pasteboard } from '@kit.BasicServicesKit';
import { fileIo, picker } from '@kit.CoreFileKit';
import { http } from '@kit.NetworkKit';
import { notificationManager } from '@kit.NotificationKit';
import { vibrator } from '@kit.SensorServiceKit';
import { util } from '@kit.ArkTS';
import { window } from '@kit.ArkUI';
import { OhosNetBridge } from './OhosNetBridge';
import { OhosSecureStorageBridge } from './OhosSecureStorageBridge';
import { formatOhosError } from './OhosErrorFormat';

const MAX_DOWNLOAD_BYTES: number = 50 * 1024 * 1024;
const MAX_UPLOAD_BYTES: number = 512 * 1024 * 1024;
const MAX_INLINE_BYTES: number = 16 * 1024 * 1024;
const ERR_ATTACH_REMOTE_LIMIT_16M: string = 'BF_ATTACH_REMOTE_LIMIT_16M';

export interface OhosDownloadResult {
  ok: boolean;
  path?: string;
  error?: string;
}

export interface OhosBridgeResult {
  ok: boolean;
  id?: string;
  approvalId?: string;
  todoId?: string;
  path?: string;
  name?: string;
  fileName?: string;
  mime?: string;
  mimeType?: string;
  dataBase64?: string;
  deliveryMode?: string;
  deliveryTarget?: string;
  maxInlineBytes?: number;
  code?: string;
  sizeBytes?: number;
  source?: string;
  nativePickerUsed?: boolean;
  kind?: string;
  route?: string;
  routeHint?: string;
  error?: string;
  fallback?: string;
  message?: string;
}

/**
 * HarmonyOS NEXT system bridge: clipboard, external browser, 9-style haptics,
 * edge-to-edge system bar theme, and paired-core `host.download_file` staging.
 */
export class OhosSystemBridge {
  private resolveInlineMime(ext: string): string {
    switch (ext) {
      case 'jpg':
      case 'jpeg': return 'image/jpeg';
      case 'png': return 'image/png';
      case 'webp': return 'image/webp';
      case 'gif': return 'image/gif';
      case 'heic': return 'image/heic';
      case 'mp4': return 'video/mp4';
      case 'pdf': return 'application/pdf';
      case 'txt': return 'text/plain';
      case 'md': return 'text/markdown';
      case 'json': return 'application/json';
      case 'zip': return 'application/zip';
      default: return 'application/octet-stream';
    }
  }

  private context: common.UIAbilityContext;
  private netBridge: OhosNetBridge;
  private secureStorage: OhosSecureStorageBridge | null;
  private mainWindow: window.Window | null = null;
  private base64Helper: util.Base64Helper = new util.Base64Helper();

  constructor(
    context: common.UIAbilityContext,
    netBridge: OhosNetBridge,
    secureStorage: OhosSecureStorageBridge | null = null,
  ) {
    this.context = context;
    this.netBridge = netBridge;
    this.secureStorage = secureStorage;
  }

  setMainWindow(win: window.Window): void {
    this.mainWindow = win;
  }

  async setPrivacyCover(enabled: boolean): Promise<void> {
    if (this.mainWindow === null) {
      return;
    }
    try {
      await this.mainWindow.setWindowPrivacyMode(enabled);
    } catch (_err) {}
  }

  async writeClipboard(text: string): Promise<boolean> {
    try {
      const data = pasteboard.createData(pasteboard.MIMETYPE_TEXT_PLAIN, text);
      const sysPasteboard = pasteboard.getSystemPasteboard();
      await sysPasteboard.setData(data);
      return true;
    } catch (_err) {
      return false;
    }
  }

  async openExternal(rawUrl: string): Promise<string | null> {
    const trimmed = rawUrl.trim();
    if (!/^https?:\/\/[^/\s]+/i.test(trimmed)) {
      return 'Only http/https external links are permitted';
    }
    try {
      const want: Want = {
        action: 'ohos.want.action.viewData',
        entities: ['entity.system.browsable'],
        uri: trimmed,
      };
      await this.context.startAbility(want);
      return null;
    } catch (err) {
      return `Open external failed: ${formatOhosError(err as Object)}`;
    }
  }

  async downloadAndShareFile(params: Record<string, Object>): Promise<OhosDownloadResult> {
    const rawName = String(params['fileName'] ?? params['file_name'] ?? params['name'] ?? 'botflow-export.bin')
      .replace(/[^A-Za-z0-9._-]/g, '_') || 'botflow-export.bin';
    const rawUrl = String(params['url'] ?? '').trim();
    const b64 = String(params['base64'] ?? '').trim();

    let payloadBytes: Uint8Array | null = null;
    if (rawUrl.length > 0) {
      const allowed = await this.netBridge.isSamePairedCoreOrigin(rawUrl);
      if (!allowed) {
        return { ok: false, error: 'File downloads are restricted to the paired primary host' };
      }
      const client = http.createHttp();
      try {
        const reqHeaders = params['headers'] as Record<string, string> | undefined;
        const options: http.HttpRequestOptions = {
          method: http.RequestMethod.GET,
          connectTimeout: 8000,
          readTimeout: 60000,
          expectDataType: http.HttpDataType.ARRAY_BUFFER,
          header: reqHeaders,
        };
        const resp = await client.request(rawUrl, options);
        if (resp.responseCode !== 200 || !(resp.result instanceof ArrayBuffer)) {
          return { ok: false, error: `File download failed (HTTP ${resp.responseCode})` };
        }
        if (resp.result.byteLength <= 0 || resp.result.byteLength > MAX_DOWNLOAD_BYTES) {
          return { ok: false, error: 'Downloaded file size out of allowed bounds (1B..50MiB)' };
        }
        payloadBytes = new Uint8Array(resp.result);
      } catch (err) {
        return { ok: false, error: `File download failed: ${formatOhosError(err as Object)}` };
      } finally {
        client.destroy();
      }
    } else if (b64.length > 0) {
      try {
        payloadBytes = this.base64Helper.decodeSync(b64);
      } catch (_err) {
        return { ok: false, error: 'Invalid base64 file payload' };
      }
    } else {
      return { ok: false, error: 'Missing url or base64 file payload' };
    }

    try {
      const dirPath = `${this.context.cacheDir}/bf_shared`;
      if (!fileIo.accessSync(dirPath)) {
        fileIo.mkdirSync(dirPath);
      }
      const filePath = `${dirPath}/${rawName}`;
      const file = fileIo.openSync(filePath, fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC | fileIo.OpenMode.WRITE_ONLY);
      try {
        fileIo.writeSync(file.fd, payloadBytes.buffer);
      } finally {
        fileIo.closeSync(file);
      }
      return { ok: true, path: filePath };
    } catch (err) {
      return { ok: false, error: `File stage failed: ${formatOhosError(err as Object)}` };
    }
  }

  triggerHaptic(style: string): boolean {
    try {
      const canonical = style.trim().toLowerCase();
      let duration = 22;
      switch (canonical) {
        case 'light':
        case 'soft':
        case 'selection':
          duration = 12;
          break;
        case 'heavy':
        case 'rigid':
          duration = 35;
          break;
        case 'success':
          duration = 28;
          break;
        case 'warning':
          duration = 40;
          break;
        case 'error':
          duration = 55;
          break;
        case 'medium':
        default:
          duration = 22;
          break;
      }
      vibrator.startVibration(
        { type: 'time', duration: duration },
        { id: 0, usage: 'touch' },
      );
      return true;
    } catch (_err) {
      return false;
    }
  }

  async systemShare(params: Record<string, Object>): Promise<OhosBridgeResult> {
    const rawUrl = String(params['fileUrl'] ?? params['url'] ?? '').trim();
    const hasFileName = String(params['fileName'] ?? params['file_name'] ?? '').trim().length > 0;
    if ((rawUrl.length > 0 && hasFileName) || String(params['base64'] ?? '').trim().length > 0) {
      const dl = await this.downloadAndShareFile(params);
      if (!dl.ok) {
        return { ok: false, error: dl.error ?? 'unsupported_on_host', fallback: 'clipboard_copy' };
      }
      return { ok: true, path: dl.path, kind: 'file' };
    }
    const title = String(params['title'] ?? '').trim();
    const text = String(params['text'] ?? '').trim();
    const shareUrl = String(params['shareUrl'] ?? rawUrl).trim();
    const body = [title, text, shareUrl].filter((s) => s.length > 0).join('\n');
    if (body.length === 0) {
      return { ok: false, error: 'invalid_share_payload' };
    }
    try {
      const want: Want = {
        action: 'ohos.want.action.sendData',
        type: 'text/plain',
        parameters: { 'ability.params.stream': body, subject: title, text: body },
      };
      await this.context.startAbility(want);
      return { ok: true, kind: 'bot_info' };
    } catch (err) {
      return {
        ok: false,
        error: 'unsupported_on_host',
        fallback: 'clipboard_copy',
        message: formatOhosError(err as Object),
      };
    }
  }

  async pickAndUploadMedia(params: Record<string, Object>): Promise<OhosBridgeResult> {
    const deliveryTarget = String(params['deliveryTarget'] ?? '').trim().toLowerCase();
    const isInline = deliveryTarget === 'inline_base64';
    const reqMax = Number(params['maxInlineBytes'] ?? MAX_INLINE_BYTES);
    const maxInlineBytes = Number.isFinite(reqMax) && reqMax > 0 ? Math.min(Math.trunc(reqMax), MAX_INLINE_BYTES) : MAX_INLINE_BYTES;
    let apiBaseUrl = '';
    let authToken = '';
    if (!isInline) {
      const metaRaw = await this.secureStorage?.readString('bf_paired_primary_v1') ?? '';
      try {
        const parsed = JSON.parse(metaRaw) as Record<string, Object>;
        apiBaseUrl = String(parsed['apiBaseUrl'] ?? '').trim().replace(/\/+$/, '');
      } catch (_err) {}
      if (apiBaseUrl.length === 0) {
        return { ok: false, error: 'not_paired', fallback: 'web_file_picker' };
      }
      authToken = await this.secureStorage?.readString('bf_auth_token') ?? '';
    }
    let selectedUri = '';
    try {
      const docPicker = new picker.DocumentViewPicker(this.context);
      const opts = new picker.DocumentSelectOptions();
      opts.maxSelectNumber = 1;
      const uris = await docPicker.select(opts);
      if (!Array.isArray(uris) || uris.length === 0) {
        return { ok: false, error: 'cancelled' };
      }
      selectedUri = String(uris[0] ?? '').trim();
    } catch (err) {
      return {
        ok: false,
        error: 'unsupported_on_host',
        fallback: 'web_file_picker',
        message: formatOhosError(err as Object),
      };
    }
    if (selectedUri.length === 0) {
      return { ok: false, error: 'cancelled' };
    }
    const fileName = (selectedUri.split('/').pop() ?? 'botflow_upload.bin').replace(/[^A-Za-z0-9._-]/g, '_') || 'botflow_upload.bin';
    let payload: ArrayBuffer;
    try {
      const f = fileIo.openSync(selectedUri, fileIo.OpenMode.READ_ONLY);
      try {
        const st = fileIo.statSync(f.fd);
        if (st.size <= 0 || st.size > MAX_UPLOAD_BYTES) return { ok: false, error: 'file_size_out_of_bounds' };
        if (isInline && st.size > maxInlineBytes) return { ok: false, code: ERR_ATTACH_REMOTE_LIMIT_16M, error: ERR_ATTACH_REMOTE_LIMIT_16M, maxInlineBytes: maxInlineBytes, sizeBytes: st.size };
        payload = new ArrayBuffer(st.size);
        fileIo.readSync(f.fd, payload);
      } finally {
        fileIo.closeSync(f);
      }
    } catch (err) {
      return { ok: false, error: 'permission_denied', fallback: 'web_file_picker', message: formatOhosError(err as Object) };
    }
    if (isInline) {
      const dataBase64 = this.base64Helper.encodeToStringSync(new Uint8Array(payload));
      const ext = fileName.includes('.') ? fileName.split('.').pop()!.toLowerCase() : '';
      const mime = this.resolveInlineMime(ext);
      return { ok: true, deliveryMode: 'inline_base64', deliveryTarget: 'inline_base64', dataBase64: dataBase64, name: fileName, fileName: fileName, mime: mime, mimeType: mime, sizeBytes: payload.byteLength, source: String(params['source'] ?? 'native_picker'), nativePickerUsed: true };
    }
    const client = http.createHttp();
    try {
      const headers: Record<string, string> = {
        'Content-Type': 'application/octet-stream',
        'X-File-Name': fileName,
      };
      if (authToken.length > 0) {
        headers['Authorization'] = `Bearer ${authToken}`;
      }
      const resp = await client.request(`${apiBaseUrl}/file/upload`, {
        method: http.RequestMethod.POST,
        connectTimeout: 10000,
        readTimeout: 120000,
        header: headers,
        extraData: payload,
        expectDataType: http.HttpDataType.STRING,
      });
      if (resp.responseCode < 200 || resp.responseCode >= 300) {
        return { ok: false, error: `upload_http_${resp.responseCode}` };
      }
      const bodyStr = typeof resp.result === 'string' ? resp.result : '';
      let uploadedPath = '';
      try {
        const parsed = JSON.parse(bodyStr) as Record<string, Object>;
        const nested = parsed['result'] as Record<string, Object> | undefined;
        uploadedPath = String(parsed['path'] ?? nested?.['path'] ?? '').trim();
      } catch (_err) {}
      if (uploadedPath.length === 0) {
        return { ok: false, error: 'upload_missing_path' };
      }
      return {
        ok: true,
        path: uploadedPath,
        name: fileName,
        fileName: fileName,
        sizeBytes: payload.byteLength,
        source: String(params['source'] ?? 'native_picker'),
        nativePickerUsed: true,
      };
    } catch (err) {
      return { ok: false, error: formatOhosError(err as Object) };
    } finally {
      client.destroy();
    }
  }

  async postLocalNotification(params: Record<string, Object>): Promise<OhosBridgeResult> {
    const title = String(params['title'] ?? 'BotFlow Approval').trim() || 'BotFlow Approval';
    const body = String(params['body'] ?? '').trim();
    const rawApproval = String(params['approvalId'] ?? '').trim();
    const rawTodo = String(params['todoId'] ?? '').trim();
    const rawId = String(params['id'] ?? '').trim();
    const approvalId = rawApproval || rawTodo || rawId;
    const todoId = rawTodo || approvalId;
    const notifIdStr = rawId || approvalId || `bf_${Date.now()}`;
    const rawRouteHint = String(params['routeHint'] ?? '').trim();
    const rawRoute = String(params['route'] ?? '').trim();
    const route = rawRouteHint || rawRoute || '/approvals';
    let notifId = 0;
    for (let i = 0; i < notifIdStr.length; i += 1) {
      notifId = ((notifId * 31) + notifIdStr.charCodeAt(i)) & 0x7fffffff;
    }
    if (notifId <= 0) notifId = Math.max(1, Math.trunc(Date.now() % 1000000));
    try {
      let enabled = await notificationManager.isNotificationEnabled();
      if (!enabled) {
        try {
          await notificationManager.requestEnableNotification(this.context);
          enabled = await notificationManager.isNotificationEnabled();
        } catch (_reqErr) {
          return { ok: false, error: 'permission_denied', fallback: 'in_app_bell' };
        }
      }
      if (!enabled) {
        return { ok: false, error: 'permission_denied', fallback: 'in_app_bell' };
      }
      const bundleName = this.context.abilityInfo?.bundleName ?? 'io.botflow.harmony';
      const abilityName = this.context.abilityInfo?.name ?? 'BotFlowAbility';
      const agent = await wantAgent.getWantAgent({
        wants: [{
          bundleName: bundleName,
          abilityName: abilityName,
          parameters: {
            bf_notif_id: notifIdStr,
            bf_approval_id: approvalId,
            bf_todo_id: todoId,
            bf_approval_route: route,
            bf_route_hint: route,
          },
        }],
        actionType: wantAgent.OperationType.START_ABILITY,
        requestCode: notifId,
        actionFlags: [wantAgent.WantAgentFlags.UPDATE_PRESENT_FLAG],
      });
      await notificationManager.publish({
        id: notifId,
        wantAgent: agent,
        content: {
          notificationContentType: notificationManager.ContentType.NOTIFICATION_CONTENT_BASIC_TEXT,
          normal: { title: title, text: body, additionalText: approvalId },
        },
        extraInfo: {
          id: notifIdStr,
          approvalId: approvalId,
          todoId: todoId,
          route: route,
          routeHint: route,
        },
      });
      return {
        ok: true,
        id: notifIdStr,
        approvalId: approvalId,
        todoId: todoId,
        route: route,
        routeHint: route,
      };
    } catch (err) {
      return {
        ok: false,
        error: 'unsupported_on_host',
        fallback: 'in_app_bell',
        message: formatOhosError(err as Object),
      };
    }
  }

  async setWindowTheme(theme: string): Promise<void> {
    if (this.mainWindow === null) {
      return;
    }
    const isDark = theme === 'dark';
    try {
      await this.mainWindow.setWindowSystemBarProperties({
        statusBarColor: '#00000000',
        navigationBarColor: '#00000000',
        statusBarContentColor: isDark ? '#FFFFFF' : '#111113',
        navigationBarContentColor: isDark ? '#FFFFFF' : '#111113',
      });
    } catch (_err) {}
  }
}
