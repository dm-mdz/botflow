import { BF_ERRORS } from '@botflow/core/protocol';
import { isRpcError } from '@botflow/core/transport';
import { isRpcEnglishLocale as isEn } from './rpc_diag_hooks';
import { isControlOnlyHost } from './host_bridge';

const BARE_CODE_RE = /\b(?:DM|BF)_[A-Z0-9_]+\b/;
const BARE_CODE_GLOBAL_RE = /\b(?:DM|BF)_[A-Z0-9_]+\b/g;
const PRINTABLE_ASCII_ENGLISH_RE = /^[\x20-\x7E]+$/;
const HAS_ENGLISH_WORD_RE = /[A-Za-z]{2,}/;
const HAS_CJK_RE = /[\u4e00-\u9fff]/;
const RAW_DIAG_ENGLISH_RE =
  /['"=\[\]]|\b(?:rc|errno|failed|failure|unreachable|offline|timeout|timed\s+out|refused|denied|forbidden|unauthorized|forward|socket|http\s+\d{3}|rpc|cluster|peer|primary|follower|aborted|closed|reset|econn\w*|etimedout)\b/i;

const PRIMARY_UNREACHABLE_PHRASE_RE =
  /\bprimary\s+(?:unreachable|offline|device\s+offline|forward\s+failed)\b|\bforward\b[^\n]*\bto\s+primary\s+failed\b/i;

function networkLostMessage(): string {
  if (isEn()) {
    return isControlOnlyHost()
      ? 'Connection to primary device lost. Attempting to reconnect.'
      : 'Connection to local core lost. Attempting to reconnect.';
  }
  return isControlOnlyHost()
    ? '与主设备通信中断，正在尝试恢复连接'
    : '与本地核心服务通信中断，正在尝试恢复连接';
}

function primaryUnreachableMessage(): string {
  return isEn()
    ? 'Cannot reach the cluster primary device from this follower node. Your draft is preserved.'
    : '无法连通集群主设备（当前连接在从机），消息草稿已保留';
}

function matchCrossDeviceErrorPhrase(rawMsg: string): string | null {
  const msg = rawMsg.trim();
  if (!msg) return null;
  if (PRIMARY_UNREACHABLE_PHRASE_RE.test(msg)) {
    return primaryUnreachableMessage();
  }
  if (/\bremote\s+exec\s+device\s+(?:unreachable|offline)\b/i.test(msg)) {
    return isEn()
      ? 'Target execution computer is unreachable or offline. Please check its network.'
      : '目标执行电脑当前不可达或已离线，请检查该电脑网络连接';
  }
  if (/\b(?:remote\s+device\s+unreachable|remote\s+peer\s+rpc\s+failed)\b/i.test(msg)) {
    return isEn()
      ? 'Remote device is currently unreachable. Please try again later.'
      : '远端设备当前不可达，请稍后重试';
  }
  if (/\bremote\s+turn\s+steer\s+unsupported\b/i.test(msg)) {
    return isEn()
      ? 'Mid-turn steer is not supported for cross-device execution. Wait for the current turn.'
      : '跨设备执行暂不支持轮中直接插队，请等待本轮结束';
  }
  if (/\b(?:chat\s+uid|conv_uid|bot_uid)\s+not\s+found\b|\breply_to_msg_uid\b/i.test(msg)) {
    return isEn()
      ? 'Cross-device sync is not ready yet. Refreshing conversation data, please resend shortly.'
      : '跨机同步尚未就绪，正在刷新会话数据，请稍后重发';
  }
  if (/\b(?:failed\s+to\s+fetch|network\s+error|load\s+failed)\b/i.test(msg)) {
    return networkLostMessage();
  }
  return null;
}

const NAMED_ERROR_MESSAGES: Readonly<Record<string, string>> = {
  BF_CHAT_E_ALREADY_DISPATCHED: '消息已开始处理，无需重复操作',
  BF_CHAT_E_DISSOLVED: '当前群聊已解散，无法发送消息',
  BF_CHAT_E_PAUSED: '当前会话已暂停，请恢复后再发送',
  BF_CHAT_E_EXEC_OFFLINE: '目标执行设备当前离线，请检查设备连接',
  BF_CHAT_E_QUEUE_FULL: '离线待发消息已达上限，请等待执行设备上线或撤回部分消息',
  BF_TOOL_E_TAKEOVER_ACTIVE: '桌面远程接管已暂停或正在由人工控制，请先恢复后再操作',
  BF_TOOL_E_ACL_DENIED: '当前操作被安全访问策略拦截',
  BF_TOOL_E_PATH_ESCAPE: '文件路径超出允许范围，请检查后重试',
  BF_TOOL_E_BROWSER_LOCKED: '内置浏览器当前正在人工接管中，请先交还控制权',
  BF_SEC_E_BAD_TOKEN: '身份凭证已失效，正在尝试重新认证',
  BF_SEC_E_VAULT_LOCKED: '安全密钥库已锁定，请先解锁后重试',
  BF_CLUSTER_E_STALE_EPOCH: '集群状态已变更，正在刷新最新设备列表',
  BF_CLUSTER_E_DEVICE_OFFLINE: '目标设备当前离线，请检查网络或集群状态',
  BF_CLUSTER_E_CAP_UNSUPPORTED: '该设备不支持此集群操作',
  BF_CLUSTER_E_REMOTE_EXEC_DENIED: '目标设备未开启远程执行权限',
  BF_CLUSTER_E_BOT_BUSY: '当前机器人正在执行任务，请稍后重试',
  BF_CLUSTER_E_NOT_MANAGED: '目标设备未在当前 Bot 纳管清单内',
  BF_AGENT_E_HARNESS_DOWN: '底层模型执行进程暂不可用，请检查运行环境',
  DM_FAILD: '核心操作未能完成，请稍后重试',
  DM_UNSUPPORTED: '当前模型不支持轮中直接插队，请等待本轮结束或重新发送',
  DM_BUSY: '当前会话正在处理中，请稍后重试',
  DM_TIMEOUT: '请求超时，请检查核心服务或网络连接后重试',
  RPC_TIMEOUT: '请求超时，请检查核心服务或网络连接后重试',
  DM_PERM: '当前操作权限不足或被安全策略拦截',
  DM_NOT_FOUND: '目标会话、设备或资源不存在，可能已离线或被移除',
  DM_INVALID: '请求参数无效，请检查后重试',
  DM_IO: '与本地核心服务通信中断，正在尝试恢复连接',
  RPC_NETWORK_ERROR: '与本地核心服务通信中断，正在尝试恢复连接',
};

const NUMERIC_ERROR_MESSAGES: Readonly<Record<number, string>> = {
  [BF_ERRORS.BF_CHAT_E_ALREADY_DISPATCHED]: NAMED_ERROR_MESSAGES.BF_CHAT_E_ALREADY_DISPATCHED,
  [BF_ERRORS.BF_CHAT_E_DISSOLVED]: NAMED_ERROR_MESSAGES.BF_CHAT_E_DISSOLVED,
  [BF_ERRORS.BF_CHAT_E_PAUSED]: NAMED_ERROR_MESSAGES.BF_CHAT_E_PAUSED,
  [BF_ERRORS.BF_CHAT_E_EXEC_OFFLINE]: NAMED_ERROR_MESSAGES.BF_CHAT_E_EXEC_OFFLINE,
  [BF_ERRORS.BF_CHAT_E_QUEUE_FULL]: NAMED_ERROR_MESSAGES.BF_CHAT_E_QUEUE_FULL,
  [BF_ERRORS.BF_TOOL_E_TAKEOVER_ACTIVE]: NAMED_ERROR_MESSAGES.BF_TOOL_E_TAKEOVER_ACTIVE,
  [BF_ERRORS.BF_TOOL_E_ACL_DENIED]: NAMED_ERROR_MESSAGES.BF_TOOL_E_ACL_DENIED,
  [BF_ERRORS.BF_TOOL_E_PATH_ESCAPE]: NAMED_ERROR_MESSAGES.BF_TOOL_E_PATH_ESCAPE,
  [BF_ERRORS.BF_TOOL_E_BROWSER_LOCKED]: NAMED_ERROR_MESSAGES.BF_TOOL_E_BROWSER_LOCKED,
  [BF_ERRORS.BF_SEC_E_BAD_TOKEN]: NAMED_ERROR_MESSAGES.BF_SEC_E_BAD_TOKEN,
  [BF_ERRORS.BF_SEC_E_VAULT_LOCKED]: NAMED_ERROR_MESSAGES.BF_SEC_E_VAULT_LOCKED,
  [BF_ERRORS.BF_CLUSTER_E_STALE_EPOCH]: NAMED_ERROR_MESSAGES.BF_CLUSTER_E_STALE_EPOCH,
  [BF_ERRORS.BF_CLUSTER_E_DEVICE_OFFLINE]: NAMED_ERROR_MESSAGES.BF_CLUSTER_E_DEVICE_OFFLINE,
  [BF_ERRORS.BF_CLUSTER_E_CAP_UNSUPPORTED]: NAMED_ERROR_MESSAGES.BF_CLUSTER_E_CAP_UNSUPPORTED,
  [BF_ERRORS.BF_CLUSTER_E_REMOTE_EXEC_DENIED]: NAMED_ERROR_MESSAGES.BF_CLUSTER_E_REMOTE_EXEC_DENIED,
  [BF_ERRORS.BF_CLUSTER_E_BOT_BUSY]: NAMED_ERROR_MESSAGES.BF_CLUSTER_E_BOT_BUSY,
  [BF_ERRORS.BF_CLUSTER_E_NOT_MANAGED]: NAMED_ERROR_MESSAGES.BF_CLUSTER_E_NOT_MANAGED,
  [BF_ERRORS.BF_AGENT_E_HARNESS_DOWN]: NAMED_ERROR_MESSAGES.BF_AGENT_E_HARNESS_DOWN,
  // Real DM_ERRNO_BASE negative codes (public/core/dm/include/dm/errno.h)
  [-100000]: NAMED_ERROR_MESSAGES.DM_FAILD,
  [-100001]: NAMED_ERROR_MESSAGES.DM_INVALID,
  [-100003]: NAMED_ERROR_MESSAGES.DM_NOT_FOUND,
  [-100005]: NAMED_ERROR_MESSAGES.DM_BUSY,
  [-100006]: NAMED_ERROR_MESSAGES.DM_IO,
  [-100007]: NAMED_ERROR_MESSAGES.DM_TIMEOUT,
  [-100008]: NAMED_ERROR_MESSAGES.DM_PERM,
  [-100017]: NAMED_ERROR_MESSAGES.DM_UNSUPPORTED,
  // Legacy / client transport codes
  [-17]: NAMED_ERROR_MESSAGES.DM_UNSUPPORTED,
  [-7]: NAMED_ERROR_MESSAGES.DM_BUSY,
  [-9]: NAMED_ERROR_MESSAGES.DM_TIMEOUT,
  [-10]: NAMED_ERROR_MESSAGES.DM_PERM,
  [-5]: NAMED_ERROR_MESSAGES.DM_NOT_FOUND,
  [-2]: NAMED_ERROR_MESSAGES.DM_INVALID,
  [-8]: NAMED_ERROR_MESSAGES.DM_IO,
  [-1000]: NAMED_ERROR_MESSAGES.RPC_NETWORK_ERROR,
  [-1001]: NAMED_ERROR_MESSAGES.RPC_TIMEOUT,
};

function lookupByName(raw?: string): string | null {
  if (!raw) return null;
  const trimmed = raw.trim();
  if (!trimmed) return null;
  if (trimmed === 'DM_IO' || trimmed === 'RPC_NETWORK_ERROR') return networkLostMessage();
  if (NAMED_ERROR_MESSAGES[trimmed]) return NAMED_ERROR_MESSAGES[trimmed];
  const matches = trimmed.match(BARE_CODE_GLOBAL_RE);
  if (matches) {
    for (const sym of matches) {
      if (sym === 'DM_IO' || sym === 'RPC_NETWORK_ERROR') return networkLostMessage();
      if (NAMED_ERROR_MESSAGES[sym]) return NAMED_ERROR_MESSAGES[sym];
    }
  }
  return null;
}

function lookupByCode(code: number): string | null {
  if (code === -100006 || code === -8 || code === -1000) return networkLostMessage();
  return NUMERIC_ERROR_MESSAGES[code] ?? null;
}

export function isPrimaryUnreachableError(
  err: unknown,
  opts?: { followerAttached?: boolean },
): boolean {
  if (typeof err === 'string') {
    return PRIMARY_UNREACHABLE_PHRASE_RE.test(err);
  }
  if (!err || typeof err !== 'object') return false;
  const rec = err as { errorName?: unknown; code?: unknown; message?: unknown };
  if (typeof rec.message === 'string' && PRIMARY_UNREACHABLE_PHRASE_RE.test(rec.message)) {
    return true;
  }
  if (
    opts?.followerAttached &&
    (rec.code === BF_ERRORS.BF_CLUSTER_E_DEVICE_OFFLINE ||
      rec.errorName === 'BF_CLUSTER_E_DEVICE_OFFLINE')
  ) {
    return true;
  }
  return false;
}

export function isDmBusyError(err: unknown): boolean {
  if (typeof err === 'string') return /\bDM_BUSY\b/.test(err);
  if (!err || typeof err !== 'object') return false;
  const rec = err as { errorName?: unknown; code?: unknown; name?: unknown; message?: unknown };
  if (rec.code === -7 || rec.code === -100005 || rec.code === 'DM_BUSY') return true;
  for (const val of [rec.errorName, rec.name, rec.message]) {
    if (typeof val === 'string' && /\bDM_BUSY\b/.test(val)) return true;
  }
  return false;
}

function guardRawFallbackMessage(msg: string, fallback: string, strictAsciiGuard: boolean): string {
  const trimmed = msg.trim();
  if (!trimmed || BARE_CODE_RE.test(trimmed)) return fallback;
  if (
    !isEn() &&
    PRINTABLE_ASCII_ENGLISH_RE.test(trimmed) &&
    HAS_ENGLISH_WORD_RE.test(trimmed) &&
    !HAS_CJK_RE.test(trimmed) &&
    (strictAsciiGuard || RAW_DIAG_ENGLISH_RE.test(trimmed))
  ) {
    return fallback;
  }
  return trimmed;
}

export function formatRpcError(err: unknown, fallback = '操作失败，请稍后重试'): string {
  if (err && typeof err === 'object') {
    const rec = err as { errorName?: unknown; code?: unknown; name?: unknown; message?: unknown };
    const isRpcLike =
      isRpcError(err) ||
      typeof rec.code === 'number' ||
      (typeof rec.errorName === 'string' && rec.errorName.trim().length > 0);
    // Step 1 (highest priority): match specific cross-device English phrases before generic code/errorName tables.
    if (typeof rec.message === 'string') {
      const phrase = matchCrossDeviceErrorPhrase(rec.message);
      if (phrase) return phrase;
    }
    // Step 2: named & numeric error tables (real DM_ERRNO_BASE + BF_CLUSTER/CHAT/TOOL/SEC codes).
    const fromErrorName = typeof rec.errorName === 'string' ? lookupByName(rec.errorName) : null;
    if (fromErrorName) return fromErrorName;
    if (typeof rec.code === 'number') {
      const fromNum = lookupByCode(rec.code);
      if (fromNum) return fromNum;
    }
    if (typeof rec.code === 'string') {
      const fromStrCode = lookupByName(rec.code);
      if (fromStrCode) return fromStrCode;
    }
    if (typeof rec.name === 'string') {
      const fromName = lookupByName(rec.name);
      if (fromName) return fromName;
    }
    if (typeof rec.message === 'string') {
      const fromMsgCode = lookupByName(rec.message);
      if (fromMsgCode) return fromMsgCode;
      return guardRawFallbackMessage(rec.message, fallback, isRpcLike);
    }
  } else if (typeof err === 'string') {
    const phrase = matchCrossDeviceErrorPhrase(err);
    if (phrase) return phrase;
    const fromCode = lookupByName(err);
    if (fromCode) return fromCode;
    return guardRawFallbackMessage(err, fallback, true);
  }
  return fallback;
}
