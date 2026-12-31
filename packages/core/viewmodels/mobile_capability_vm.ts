/**
 * L2 pure ViewModel for DM_ROLE_MOBILE 3-tier capability gating (ACT-20 / TC-BRD-03-R2)
 * and 6-bridge host capability policy (v3:201).
 * Accepts pure capability snapshot input from callers; ZERO host_bridge/DOM/RPC calls (BF-ARCH-22).
 */
import type {
  MobileBridgeCapabilitySnapshot,
  MobileBridgeOp,
  MobileBridgeRecoverableAction,
} from '../transport';

export type MobileCapabilityTier = 'positive' | 'conditional' | 'denied';

export interface MobileCapabilitySnapshot {
  isMobileRole: boolean;
  isAuthenticated: boolean;
  allowDesktopTakeover: boolean;
}

export interface MobileCapabilityDecision {
  allowed: boolean;
  tier: MobileCapabilityTier;
  reasonCode:
    | 'desktop_full_role'
    | 'mobile_positive_allowed'
    | 'mobile_conditional_allowed'
    | 'mobile_policy_read_only'
    | 'mobile_enroll_channel_or_action_denied'
    | 'mobile_takeover_disabled'
    | 'mobile_sensitive_channel_required'
    | 'mobile_dm_bot_human_send_denied'
    | 'mobile_non_mobile_rpc_denied';
}

export interface MobileRpcCheckInput {
  linkId: number;
  action?: string;
  viaSensitiveChannel?: boolean;
  targetConvKind?: string;
  senderType?: 'human' | 'bot';
}

/** Sole valid atomic exec-device switch RPC (DM_ROLE_MOBILE=YES, primary_only=YES). */
export const MOBILE_POSITIVE_EXEC_SWITCH_LINK_ID = 6427;

/** 0x04 sensitive-frame-only RPC link IDs (must use POST /rpc/sensitive). */
export const SENSITIVE_ONLY_LINK_IDS: ReadonlySet<number> = new Set([4612, 4613, 5721, 6436]);

/**
 * Exact 15 shared-UI non-MOBILE trap groups (PHONE_CONTRACT_R2 §2.1) + 5902 (chat.bot.bind_device):
 *  1) 4615                       sec.delegate.set
 *  2) 4866, 4867, 4868           acct.provider.{upsert,delete,activate}
 *  3) 4870                       acct.env.check
 *  4) 4878, 4879                 acct.proxy.{get,set}
 *  5) 5383                       agent.rules.set
 *  6) 5648, 5649, 5655           tool.browser.acl.{set,list,delete}
 *  7) 5652, 5653                 tool.browser.{autofill,lock}
 *  8) 5665                       tool.cu.lease.release (AUD-15 triple-blocked)
 *  9) 5701, 5703                 tool.attachment.{policy_set,cleanup}
 * 10) 5917, 5918, 5919           chat.session.{list,rebind,new} (use 5931 on mobile)
 * 11) 5920, 5924                 chat.{import,export}
 * 12) 5925                       chat.bot.extra_dirs.set
 * 13) 6403, 6405                 dev.node.update, dev.cluster.policy_set
 * 14) 6426, 6434                 dev.workspace.set, dev.bot_work_dir.set
 * 15) 6913..6919 (7 RPCs)        proxy.{status,config.set,upstream.*,health.reset}
 * +   5902                       chat.bot.bind_device
 */
export const MOBILE_DENIED_LINK_IDS: ReadonlySet<number> = new Set([
  4615,
  4866,
  4867,
  4868,
  4870,
  4878,
  4879,
  5383,
  5648,
  5649,
  5655,
  5652,
  5653,
  5665,
  5701,
  5703,
  5902,
  5917,
  5918,
  5919,
  5920,
  5924,
  5925,
  6403,
  6405,
  6426,
  6434,
  6913,
  6914,
  6915,
  6916,
  6917,
  6918,
  6919,
]);

export const MOBILE_TERM_GATED_METHODS: ReadonlySet<string> = new Set([
  'tool.term.open',
  'tool.term.write',
  'tool.term.resize',
  'tool.term.list',
  'tool.term.read',
]);

export function evaluateMobileRpcCapability(
  snapshot: MobileCapabilitySnapshot,
  input: MobileRpcCheckInput,
): MobileCapabilityDecision {
  if (!snapshot.isMobileRole) {
    return { allowed: true, tier: 'positive', reasonCode: 'desktop_full_role' };
  }
  if (input.linkId === MOBILE_POSITIVE_EXEC_SWITCH_LINK_ID) {
    return { allowed: true, tier: 'positive', reasonCode: 'mobile_positive_allowed' };
  }
  if (MOBILE_DENIED_LINK_IDS.has(input.linkId)) {
    return { allowed: false, tier: 'denied', reasonCode: 'mobile_non_mobile_rpc_denied' };
  }
  if (SENSITIVE_ONLY_LINK_IDS.has(input.linkId) && input.viaSensitiveChannel !== true) {
    return { allowed: false, tier: 'denied', reasonCode: 'mobile_sensitive_channel_required' };
  }
  if (input.linkId === 5910 && input.targetConvKind === 'dm_bot' && (input.senderType ?? 'human') === 'human') {
    return { allowed: false, tier: 'denied', reasonCode: 'mobile_dm_bot_human_send_denied' };
  }
  if (input.linkId === 6412) {
    const ok = input.action === 'get';
    return {
      allowed: ok,
      tier: 'conditional',
      reasonCode: ok ? 'mobile_conditional_allowed' : 'mobile_policy_read_only',
    };
  }
  if (input.linkId === 6421) {
    return evaluateEnroll6421(snapshot, input);
  }
  return { allowed: true, tier: 'positive', reasonCode: 'mobile_positive_allowed' };
}

function evaluateEnroll6421(
  snapshot: MobileCapabilitySnapshot,
  input: MobileRpcCheckInput,
): MobileCapabilityDecision {
  if (input.viaSensitiveChannel !== true) {
    return { allowed: false, tier: 'conditional', reasonCode: 'mobile_enroll_channel_or_action_denied' };
  }
  const act = (input.action ?? '').trim();
  const unauthAllowed = !snapshot.isAuthenticated && (act === 'join_qr' || act === 'login');
  const authAllowed = snapshot.isAuthenticated && act === 'logout';
  if (unauthAllowed || authAllowed) {
    return { allowed: true, tier: 'conditional', reasonCode: 'mobile_conditional_allowed' };
  }
  return { allowed: false, tier: 'conditional', reasonCode: 'mobile_enroll_channel_or_action_denied' };
}

export function evaluateMobileTerminalCapability(
  snapshot: MobileCapabilitySnapshot,
  method: string,
): MobileCapabilityDecision {
  if (!snapshot.isMobileRole) {
    return { allowed: true, tier: 'positive', reasonCode: 'desktop_full_role' };
  }
  if (method === 'tool.term.close') {
    return { allowed: true, tier: 'conditional', reasonCode: 'mobile_conditional_allowed' };
  }
  if (MOBILE_TERM_GATED_METHODS.has(method) && !snapshot.allowDesktopTakeover) {
    return { allowed: false, tier: 'conditional', reasonCode: 'mobile_takeover_disabled' };
  }
  return { allowed: true, tier: 'conditional', reasonCode: 'mobile_conditional_allowed' };
}

export type MobileBridgeAvailabilityStatus =
  | 'available'
  | 'unsupported_on_host'
  | 'permission_denied';

export interface MobileBridgeUiPolicy {
  readonly op: MobileBridgeOp;
  readonly status: MobileBridgeAvailabilityStatus;
  readonly allowed: boolean;
  readonly fallbackAction: MobileBridgeRecoverableAction | null;
  readonly noticeCode:
    | 'bridge_ready'
    | 'bridge_unsupported_on_host'
    | 'bridge_permission_denied';
}

const BRIDGE_FALLBACK_ACTIONS: Readonly<Record<MobileBridgeOp, MobileBridgeRecoverableAction>> = {
  'qr.scan': 'manual_pair_code',
  'media.pickAndUpload': 'web_file_picker',
  'system.share': 'copy_or_save',
  'notif.local': 'in_app_banner',
  'system.networkType': 'in_app_banner',
  'lifecycle.state': 'in_app_banner',
};

/**
 * Pure L2 evaluator for the 6 canonical mobile host bridges (`v3:201`).
 * Never conflates `unsupported_on_host` with `permission_denied`, and performs 0 direct host calls.
 */
export function evaluateMobileBridgeCapability(
  snapshot: MobileBridgeCapabilitySnapshot,
  op: MobileBridgeOp,
  opts?: { readonly permissionDenied?: boolean },
): MobileBridgeUiPolicy {
  if (opts?.permissionDenied === true) {
    return {
      op,
      status: 'permission_denied',
      allowed: false,
      fallbackAction: 'open_os_settings',
      noticeCode: 'bridge_permission_denied',
    };
  }
  if (snapshot.supportedOps[op] !== true) {
    return {
      op,
      status: 'unsupported_on_host',
      allowed: false,
      fallbackAction: BRIDGE_FALLBACK_ACTIONS[op],
      noticeCode: 'bridge_unsupported_on_host',
    };
  }
  return {
    op,
    status: 'available',
    allowed: true,
    fallbackAction: null,
    noticeCode: 'bridge_ready',
  };
}
