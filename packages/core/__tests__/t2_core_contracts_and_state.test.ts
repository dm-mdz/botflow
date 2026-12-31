/**
 * L1 Pure-TS Unit Tests for Train-2 packages/core extractions & contracts:
 * - L2 ViewModels: wide_layout_vm, mobile_capability_vm (3 tiers + 15 trap groups), device_profiles.json
 * - L1 Cluster: exec_device_switch (6427 reject|wait_idle|stop_now, cancel=0 RPC, expected_bind_epoch CAS), primary_redirect_helpers, primary_switch_errors
 * - L1 Chat: send_message (3-stage upload/enqueue/turn, draftRev 6-case guard, 0 projects[0]||1, 5911 before_seq pagination), conv_normalizers, ordered_pipe_keys, post_send_probe
 * - L3 Contracts & L0 Transport & L1 Settings/Files: rpc_error, plush_look, host_bridge_validation, host_bridge_credentials, browser_acl, preview_url, catalog_normalizer
 */
import { describe, expect, it, vi } from 'vitest';
import {
  extractRpcErrorCode,
  isRpcErrorLike,
  parsePlushLookJson,
  serializePlushLook,
} from '../contracts';
import {
  RpcError,
  clampZoomFactor,
  isRpcError,
  mergeStoredPrimaryCredentials,
  normalizeClipboardPaths,
  resetRuntimeCoreCredentials,
  resolveCoreEndpoints,
  setRuntimeCoreCredentials,
  validateBrowserNavUrl,
  validateSafeOpenTarget,
  verifyPairQrPayload,
  buildPairQrCanonicalMessage,
} from '../transport';
import {
  DEVICE_PROFILES,
  LAYOUT_COLLAPSE_SIDEBAR_WIDTH,
  LAYOUT_COLLAPSE_WORKBENCH_WIDTH,
  LAYOUT_MIN_MAIN_WIDTH,
  MOBILE_DENIED_LINK_IDS,
  MOBILE_POSITIVE_EXEC_SWITCH_LINK_ID,
  SENSITIVE_ONLY_LINK_IDS,
  deriveResponsiveShellMode,
  evaluateMobileRpcCapability,
  evaluateMobileTerminalCapability,
  openWorkbenchWithMutualYield,
  resolveResponsivePaneState,
  toggleSidebarWithMutualYield,
  toggleWorkbenchWithMutualYield,
  type MobileCapabilitySnapshot,
} from '../viewmodels';
import {
  appendDraftAttachment,
  applyAttachmentUploadResult,
  buildChatHistoryRequest,
  buildSendMessageWireRequest,
  buildTurnFailureOutcome,
  canDispatchSendWithUploads,
  createDraftVersionState,
  findConfirmedMessageByClientMsgId,
  mergeHistoryPageAscending,
  normalizeNoticeKind,
  normalizeStepKind,
  parseSendMessageAck,
  settleInFlightSendAgainstDraft,
  tryParseQueueState,
  updateDraftText,
} from '../state/chat';
import {
  buildExecDeviceSwitchPayload,
  executeExecDeviceSwitch,
  isBindEpochConflictError,
  isFollowerClusterAttached,
  mapPrimarySwitchError,
  mergeRedirectCandidates,
  planExecDeviceSwitch,
} from '../state/cluster';
import { isCoreFilePreviewUrl, toCoreImageOriginalUrl, toCoreImageThumbUrl } from '../state/files';
import {
  normalizeBrowserAclRules,
  normalizeHarnessDiagItem,
  parseCatalogListPayload,
} from '../state/settings';

describe('T2 L2 ViewModels (BF-ARCH-22 pure)', () => {
  it('layout_responsive_vm routes compact phone landscape 844x390 & 874x402 to three_pane while keeping portrait/folded/narrow phone_portrait (TC-PH-01-R2)', () => {
    expect(deriveResponsiveShellMode({ width: 390, height: 844, sizeClass: 'compact', orientation: 'portrait' }, false)).toBe('three_pane');
    expect(deriveResponsiveShellMode({ width: 390, height: 844, formFactor: 'phone', sizeClass: 'compact', orientation: 'portrait' }, true)).toBe('phone_portrait');
    expect(deriveResponsiveShellMode({ width: 820, height: 1180, formFactor: 'tablet', sizeClass: 'regular', orientation: 'portrait' }, true)).toBe('phone_portrait');
    expect(deriveResponsiveShellMode({ width: 844, height: 390, formFactor: 'phone', sizeClass: 'compact', orientation: 'landscape' }, true)).toBe('three_pane');
    expect(deriveResponsiveShellMode({ width: 874, height: 402, formFactor: 'phone', sizeClass: 'compact', orientation: 'landscape' }, true)).toBe('three_pane');
    expect(deriveResponsiveShellMode({ width: 844, height: 390, formFactor: 'phone', sizeClass: 'regular', orientation: 'landscape' }, true)).toBe('three_pane');
    expect(deriveResponsiveShellMode({ width: 560, height: 360, formFactor: 'phone', sizeClass: 'compact', orientation: 'landscape' }, true)).toBe('phone_portrait');
    expect(deriveResponsiveShellMode({ width: 844, height: 390, formFactor: 'foldable', sizeClass: 'regular', orientation: 'landscape', folded: true }, true)).toBe('phone_portrait');
  });

  it('wide_layout_vm enforces 960/640/280 breakpoints and mutual-yield rules (dual-fold 840/900 auto-collapse vs tri-fold 1080/iPad 1180 3-pane)', () => {
    expect(LAYOUT_COLLAPSE_WORKBENCH_WIDTH).toBe(960);
    expect(LAYOUT_COLLAPSE_SIDEBAR_WIDTH).toBe(640);
    expect(LAYOUT_MIN_MAIN_WIDTH).toBe(280);

    for (const w of [960, 1080, 1180]) {
      expect(resolveResponsivePaneState(w, { sidebarOpen: true, workbenchOpen: true })).toEqual({
        sidebarOpen: true,
        workbenchOpen: true,
      });
    }
    for (const w of [959, 900, 840, 780]) {
      expect(resolveResponsivePaneState(w, { sidebarOpen: true, workbenchOpen: true })).toEqual({
        sidebarOpen: true,
        workbenchOpen: false,
      });
    }
    expect(resolveResponsivePaneState(500, { sidebarOpen: true, workbenchOpen: true })).toEqual({
      sidebarOpen: false,
      workbenchOpen: false,
    });

    for (const w of [900, 840, 780]) {
      expect(toggleSidebarWithMutualYield(w, { sidebarOpen: false, workbenchOpen: true })).toEqual({
        sidebarOpen: true,
        workbenchOpen: false,
      });
      expect(toggleWorkbenchWithMutualYield(w, { sidebarOpen: true, workbenchOpen: false })).toEqual({
        sidebarOpen: false,
        workbenchOpen: true,
      });
      expect(openWorkbenchWithMutualYield(w, { sidebarOpen: true, workbenchOpen: false })).toEqual({
        sidebarOpen: false,
        workbenchOpen: true,
      });
    }
  });

  it('mobile_capability_vm enforces 3-tier DM_ROLE_MOBILE contract (6427 Positive, 6412/6421/term Conditional, 15 trap groups + 5902 + dm_bot Denied)', () => {
    const mobileAuthed: MobileCapabilitySnapshot = {
      isMobileRole: true,
      isAuthenticated: true,
      allowDesktopTakeover: false,
    };
    const mobileUnauthed: MobileCapabilitySnapshot = {
      isMobileRole: true,
      isAuthenticated: false,
      allowDesktopTakeover: false,
    };
    const desktopSnap: MobileCapabilitySnapshot = {
      isMobileRole: false,
      isAuthenticated: true,
      allowDesktopTakeover: false,
    };

    expect(evaluateMobileRpcCapability(mobileAuthed, { linkId: MOBILE_POSITIVE_EXEC_SWITCH_LINK_ID }).allowed).toBe(true);
    expect(evaluateMobileRpcCapability(desktopSnap, { linkId: MOBILE_POSITIVE_EXEC_SWITCH_LINK_ID }).allowed).toBe(true);

    expect(evaluateMobileRpcCapability(mobileAuthed, { linkId: 6412, action: 'get' }).allowed).toBe(true);
    expect(evaluateMobileRpcCapability(mobileAuthed, { linkId: 6412, action: 'set' }).allowed).toBe(false);
    expect(evaluateMobileRpcCapability(mobileAuthed, { linkId: 6412, action: 'disconnect_all' }).allowed).toBe(false);

    expect(evaluateMobileRpcCapability(mobileUnauthed, { linkId: 6421, action: 'join_qr', viaSensitiveChannel: true }).allowed).toBe(true);
    expect(evaluateMobileRpcCapability(mobileUnauthed, { linkId: 6421, action: 'login', viaSensitiveChannel: true }).allowed).toBe(true);
    expect(evaluateMobileRpcCapability(mobileUnauthed, { linkId: 6421, action: 'join_qr', viaSensitiveChannel: false }).allowed).toBe(false);
    expect(evaluateMobileRpcCapability(mobileAuthed, { linkId: 6421, action: 'logout', viaSensitiveChannel: true }).allowed).toBe(true);
    expect(evaluateMobileRpcCapability(mobileAuthed, { linkId: 6421, action: 'create_qr', viaSensitiveChannel: true }).allowed).toBe(false);

    expect(evaluateMobileTerminalCapability(mobileAuthed, 'tool.term.close').allowed).toBe(true);
    expect(evaluateMobileTerminalCapability(mobileAuthed, 'tool.term.open').allowed).toBe(false);
    expect(
      evaluateMobileTerminalCapability({ ...mobileAuthed, allowDesktopTakeover: true }, 'tool.term.open').allowed,
    ).toBe(true);

    expect(MOBILE_DENIED_LINK_IDS.size).toBe(34);
    for (const id of MOBILE_DENIED_LINK_IDS) {
      const dec = evaluateMobileRpcCapability(mobileAuthed, { linkId: id });
      expect(dec.allowed, `linkId=${id} must be denied on DM_ROLE_MOBILE`).toBe(false);
      expect(dec.tier).toBe('denied');
    }

    for (const id of SENSITIVE_ONLY_LINK_IDS) {
      expect(evaluateMobileRpcCapability(mobileAuthed, { linkId: id, viaSensitiveChannel: false }).allowed).toBe(false);
      expect(evaluateMobileRpcCapability(mobileAuthed, { linkId: id, viaSensitiveChannel: true }).allowed).toBe(true);
    }

    expect(
      evaluateMobileRpcCapability(mobileAuthed, { linkId: 5910, targetConvKind: 'dm_bot', senderType: 'human' }).allowed,
    ).toBe(false);
  });

  it('device_profiles.json exposes valid profiles for compact & wide shells', () => {
    expect(DEVICE_PROFILES.schema_version).toBe(1);
    expect(DEVICE_PROFILES.wide_min_width_px).toBe(600);
    expect(DEVICE_PROFILES.profiles.length).toBeGreaterThanOrEqual(4);
    expect(DEVICE_PROFILES.profiles.some((p) => p.shell === 'compact')).toBe(true);
    expect(DEVICE_PROFILES.profiles.some((p) => p.shell === 'wide')).toBe(true);
  });
});

describe('T2 L1 Cluster: full 6427 exec_device_switch (TC-PH-10-R2)', () => {
  it('plans idle dispatch, busy confirm (reject|wait_idle|stop_now|cancel), and noops cleanly', () => {
    expect(
      planExecDeviceSwitch({ botId: 0, targetDeviceId: 'dev-b', currentDeviceId: 'dev-a', expectedBindEpoch: 2, isBotBusy: false }),
    ).toEqual({ kind: 'noop', reason: 'invalid_bot' });

    expect(
      planExecDeviceSwitch({ botId: 7, targetDeviceId: 'dev-a', currentDeviceId: 'dev-a', expectedBindEpoch: 2, isBotBusy: false }),
    ).toEqual({ kind: 'noop', reason: 'already_bound' });

    expect(
      planExecDeviceSwitch({ botId: 7, targetDeviceId: 'dev-b', currentDeviceId: 'dev-a', expectedBindEpoch: 2, isBotBusy: false }),
    ).toEqual({ kind: 'dispatch', botId: 7, targetDeviceId: 'dev-b', mode: 'reject', expectedBindEpoch: 2 });

    const busyPlan = planExecDeviceSwitch({
      botId: 7,
      targetDeviceId: 'dev-b',
      currentDeviceId: 'dev-a',
      expectedBindEpoch: 2,
      isBotBusy: true,
    });
    expect(busyPlan.kind).toBe('confirm_busy');
    if (busyPlan.kind === 'confirm_busy') {
      expect(busyPlan.choices).toEqual(['reject', 'wait_idle', 'stop_now', 'cancel']);
    }
  });

  it('dispatches 0 RPC on cancel, sends exact wire keys for reject/wait_idle/stop_now, and handles CAS epoch conflict', async () => {
    const rpcSpy = vi.fn();

    const cancelRes = await executeExecDeviceSwitch(rpcSpy, 7, 'dev-b', 'cancel', 3);
    expect(cancelRes.cancelled).toBe(true);
    expect(cancelRes.rpcDispatched).toBe(false);
    expect(rpcSpy).not.toHaveBeenCalled();

    rpcSpy.mockResolvedValueOnce({
      ok: true,
      bot_id: 7,
      exec_device_id: 'dev-b',
      bind_epoch: 4,
      state: 'committed',
      dispatched_queued: 1,
    });
    const waitRes = await executeExecDeviceSwitch(rpcSpy, 7, 'dev-b', 'wait_idle', 3);
    expect(rpcSpy).toHaveBeenCalledWith('bot.exec_device.switch', {
      bot_id: 7,
      target_device_id: 'dev-b',
      mode: 'wait_idle',
      expected_bind_epoch: 3,
    });
    expect(waitRes.ok).toBe(true);
    expect(waitRes.bindEpoch).toBe(4);
    expect(waitRes.dispatchedQueued).toBe(1);

    const casErr = new RpcError('bot.exec_device.switch', {
      code: -209004,
      name: 'BF_CLUSTER_E_STALE_EPOCH',
      message: 'bind_epoch mismatch',
    });
    rpcSpy.mockRejectedValueOnce(casErr);
    const conflictRes = await executeExecDeviceSwitch(rpcSpy, 7, 'dev-b', 'stop_now', 3);
    expect(conflictRes.ok).toBe(false);
    expect(conflictRes.conflict).toBe(true);
    expect(conflictRes.shouldRefreshBinding).toBe(true);
    expect(isBindEpochConflictError(casErr)).toBe(true);
    expect(buildExecDeviceSwitchPayload(7, 'dev-b', 'reject', 5)).toEqual({
      bot_id: 7,
      target_device_id: 'dev-b',
      mode: 'reject',
      expected_bind_epoch: 5,
    });
  });

  it('primary_redirect_helpers & primary_switch_errors map roles and stale epochs cleanly', () => {
    expect(isFollowerClusterAttached(true, 'FOLLOWER', 'pri-1', 'fol-1')).toBe(true);
    expect(isFollowerClusterAttached(true, 'PRIMARY', 'pri-1', 'pri-1')).toBe(false);
    const merged = mergeRedirectCandidates(
      '127.0.0.1:18080',
      'pri-1',
      'PrimaryMac',
      [{ deviceId: 'pri-1', name: 'PrimaryMac', isPrimary: true, addrLan: '192.168.1.5:18080' }],
      [{ host: '192.168.1.5', port: 18080, deviceId: 'pri-1', role: 'primary' }],
      (raw) => {
        const [host, portStr] = raw.split(':');
        return { host: host!, port: Number(portStr), scheme: 'http' };
      },
    );
    expect(merged.length).toBe(1);
    const errInfo = mapPrimarySwitchError(
      new RpcError('dev.primary.handover', {
        code: -209004,
        name: 'BF_CLUSTER_E_STALE_EPOCH',
        message: 'stale',
      }),
    );
    expect(errInfo.isStaleEpoch).toBe(true);
  });
});

describe('T2 L1 Chat: send_message 3-stage separation, draftRev guard & 5911 before_seq (TC-BRD-01/02-R2, TC-PH-17-R2)', () => {
  it('enforces positive projId/convId (0 projects[0]||1), 3-stage upload/enqueue/turn & unknown per-image read', () => {
    expect(() =>
      buildSendMessageWireRequest({ projId: 0, convId: 10, text: 'hi', clientMsgId: 'c1' }),
    ).toThrow(/projId/);

    let draft = createDraftVersionState(1, 42, 100);
    draft = updateDraftText(draft, 'inspect image');
    draft = appendDraftAttachment(draft, {
      localId: 'att-1',
      name: 'shot.png',
      mimeType: 'image/png',
      sizeBytes: 4096,
      uploadState: 'uploading',
    });
    expect(canDispatchSendWithUploads(draft.text, draft.attachments)).toEqual({
      ok: false,
      reason: 'upload_pending',
    });

    draft = applyAttachmentUploadResult(draft, 'att-1', {
      ok: true,
      attachmentId: 'srv-att-1',
      path: '/tmp/shot.png',
      sha256: 'abc123',
    });
    expect(canDispatchSendWithUploads(draft.text, draft.attachments)).toEqual({ ok: true });

    const req = buildSendMessageWireRequest({
      projId: 42,
      convId: 100,
      text: draft.text,
      clientMsgId: 'cmid-1',
      attachments: draft.attachments,
    });
    expect(req.delivery_mode).toBe('auto');
    expect(req.attachments_json).toContain('srv-att-1');

    const ack = parseSendMessageAck({
      msg_id: 501,
      conv_seq: 12,
      turn_id: 88,
      turn_uid: 't-88',
      queue_state: 'SENT',
      actual_delivery_mode: 'immediate',
      client_msg_id: 'cmid-1',
    });
    const failedTurn = buildTurnFailureOutcome(draft.attachments, ack, '400 unsupported image format');
    expect(failedTurn.uploadStage).toBe('uploaded');
    expect(failedTurn.enqueueStage).toBe('acked');
    expect(failedTurn.turnStage).toBe('failed');
    expect(failedTurn.attachments[0]?.modelReadStatus).toBe('unknown');
  });

  it('guards draft across 6 concurrency cases (draftRev advanced, new attachment, epoch rotate, conv switch)', () => {
    let draft = createDraftVersionState(2, 42, 100);
    draft = updateDraftText(draft, 'first');
    const inFlight = {
      kind: 'send' as const,
      connEpoch: 2,
      projId: 42,
      convId: 100,
      reqVersion: 1,
      draftRev: draft.draftRev,
      clientMsgId: 'cmid-a',
    };

    const cleanAck = settleInFlightSendAgainstDraft(draft, inFlight, { ok: true });
    expect(cleanAck.clearDraft).toBe(true);
    expect(cleanAck.nextState.text).toBe('');

    const edited = updateDraftText(draft, 'second message while in flight');
    const lateAckEdited = settleInFlightSendAgainstDraft(edited, inFlight, { ok: true });
    expect(lateAckEdited.clearDraft).toBe(false);
    expect(lateAckEdited.preserveNewDraft).toBe(true);
    expect(lateAckEdited.nextState.text).toBe('second message while in flight');

    const withAtt = appendDraftAttachment(draft, {
      localId: 'att-new',
      name: 'doc.pdf',
      mimeType: 'application/pdf',
      sizeBytes: 100,
      uploadState: 'uploaded',
    });
    const lateFailAtt = settleInFlightSendAgainstDraft(withAtt, inFlight, { ok: false, error: 'timeout' });
    expect(lateFailAtt.preserveNewDraft).toBe(true);
    expect(lateFailAtt.nextState.attachments.length).toBe(1);

    const rotated = { ...draft, connEpoch: 3 };
    const staleEpoch = settleInFlightSendAgainstDraft(rotated, inFlight, { ok: false, error: 'ws closed' });
    expect(staleEpoch.appliedToCurrentConv).toBe(false);
    expect(staleEpoch.staleReason).toBe('conn_epoch_mismatch');

    const otherConv = createDraftVersionState(2, 42, 200);
    const staleConv = settleInFlightSendAgainstDraft(otherConv, inFlight, { ok: true });
    expect(staleConv.appliedToCurrentConv).toBe(false);
    expect(staleConv.staleReason).toBe('conv_mismatch');
  });

  it('builds 5911 before_seq requests, merges ascending dedup pages, and reconciles client_msg_id', () => {
    expect(buildChatHistoryRequest(100, [], 'latest', 50)).toEqual({
      conv_id: 100,
      before_seq: 0,
      limit: 50,
    });
    expect(
      buildChatHistoryRequest(100, [{ id: 51, convSeq: 51 }, { id: 60, convSeq: 60 }], 'older', 50),
    ).toEqual({
      conv_id: 100,
      before_seq: 51,
      limit: 50,
    });
    const merged = mergeHistoryPageAscending(
      [{ id: 20, convSeq: 20 }, { id: 21, convSeq: 21 }],
      [{ id: 18, convSeq: 18 }, { id: 19, convSeq: 19 }, { id: 20, convSeq: 20 }],
    );
    expect(merged.map((m) => m.convSeq)).toEqual([18, 19, 20, 21]);
    expect(
      findConfirmedMessageByClientMsgId(
        [{ id: 5, convSeq: 5, clientMsgId: 'cm-9' }],
        'cm-9',
      )?.id,
    ).toBe(5);
    expect(tryParseQueueState('queued')).toBe('QUEUED');
    expect(normalizeNoticeKind('batch_rollup')).toBe('batch_rollup');
    expect(normalizeStepKind('tool_read')).toBe('tool_read');
    const authAck = parseSendMessageAck({
      msg_id: 901,
      conv_seq: 99,
      effective_queue_state: 'DISPATCHED',
      actual_delivery_mode: 'coalesced_unread',
      can_withdraw: false,
      can_promote: false,
    });
    expect(authAck.effectiveQueueState).toBe('DISPATCHED');
    expect(authAck.actualDeliveryMode).toBe('coalesced_unread');
    expect(authAck.canWithdraw).toBe(false);
    expect(authAck.canPromote).toBe(false);
  });
});

describe('T2 Contracts, Transport, Files & Settings Pure Modules', () => {
  it('validates contracts, host_bridge helpers, preview_url, browser_acl, and catalog_normalizer', () => {
    const err = new RpcError('chat.msg.send', {
      code: -207012,
      name: 'BF_CHAT_E_QUEUE_FULL',
      message: 'queue full',
    });
    expect(isRpcError(err)).toBe(true);
    const parsedLook = parsePlushLookJson('{"shape":"cloud","color":"#336699","eyes":"sparkle"}');
    expect(parsedLook).not.toBeNull();
    expect(serializePlushLook(parsedLook!)).toContain('cloud');

    expect(validateSafeOpenTarget('https://example.com').ok).toBe(true);
    expect(validateSafeOpenTarget('javascript:alert(1)').ok).toBe(false);
    expect(validateBrowserNavUrl('https://botflow.local').ok).toBe(true);
    expect(normalizeClipboardPaths([' /a/b ', '', ' /c/d '])).toEqual(['/a/b', '/c/d']);
    expect(clampZoomFactor(9)).toBeLessThanOrEqual(3);

    setRuntimeCoreCredentials({ apiBaseUrl: 'http://127.0.0.1:9999', authToken: 'tok-1' });
    const resolved = resolveCoreEndpoints({ apiBaseUrl: 'http://127.0.0.1:18080', wsUrl: 'ws://127.0.0.1:18080/ws', authToken: 'old' });
    expect(resolved.authToken).toBe('tok-1');
    expect(resolved.apiBaseUrl).toBe('http://127.0.0.1:9999');
    const persisted = JSON.parse(
      mergeStoredPrimaryCredentials('{}', {
        apiBaseUrl: 'http://127.0.0.1:9999',
        wsUrl: 'ws://127.0.0.1:9999/ws',
        authToken: 'tok-1',
      }),
    ) as { authToken?: string };
    expect(persisted.authToken).toBe('tok-1');
    resetRuntimeCoreCredentials();

    expect(isCoreFilePreviewUrl('/file/tok123')).toBe(true);
    expect(toCoreImageThumbUrl('/file/tok123')).toContain('thumb=1');
    expect(toCoreImageOriginalUrl('/file/tok123?thumb=1&max=640')).not.toContain('thumb=1');

    expect(normalizeBrowserAclRules([{ id: 1, pattern: 'example.com', mode: 'whitelist' }], 42)[0]).toMatchObject({
      projId: 42,
      pattern: 'example.com',
      action: 'allow',
    });
    expect(normalizeHarnessDiagItem({ vendor: 'claude', status: 'ok', path: '/usr/bin/claude' }).ready).toBe(true);
    const parsedCat = parseCatalogListPayload(
      { models: [{ vendor: 'claude', id: 'claude-4' }], vendors: [{ id: 'claude', models_live: true }] },
      '',
      {},
    );
    expect(parsedCat.modelCount).toBe(1);
    expect(parsedCat.modelsLiveByVendor.claude).toBe(true);
  });
});
