import { afterEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { ROLE_TIER } from '@botflow/core/protocol';
import {
  AttachmentUploadPolicyError,
  decideAttachmentUploadRoute,
  MAX_INLINE_UPLOAD_BYTES,
  resolveConfirmedExecutorDeviceId,
  resolveMobilePickDeliveryTarget,
} from '@botflow/core/state/chat';
import {
  buildNativeMediaDraftAttachment,
  pickAndUploadNativeMedia,
} from '../bindings/actions/mobile_bridge_actions';
import { chatStore } from '../bindings/chat.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import {
  clearStreamingUploadFile,
  draftAttachmentFromComposerItem,
  getStreamingUploadFile,
  uploadPendingDraftAttachments,
} from '../components/chat/attachment_uploader';
import {
  isConfirmedLocalExecutionBot,
  isConfirmedRemoteExecutionBot,
  isRemoteExecutionBot,
  sendConvMessage,
} from '../components/chat/chat_actions';
import { runChatEnterResumeProbe } from '../components/chat/chat_pane_effects';
import { buildComposerAttachments } from '../components/chat/composer_attachments';
import type { RpcTransportRequest } from '../rpc/client';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function setWindowBfHost(host: Record<string, unknown> | undefined): void {
  (window as unknown as { bfHost?: Record<string, unknown> }).bfHost = host;
}

describe('BF-826 authoritative executor attachment upload & mobile_bridge_actions facade', () => {
  afterEach(() => {
    cleanup();
    setWindowBfHost(undefined);
    mockRpcTransport(null);
    resetTestHarness();
    vi.restoreAllMocks();
  });

  it('enforces the 4-row authoritative executor truth table without defaulting empty execDeviceId to Primary A', () => {
    expect(resolveConfirmedExecutorDeviceId({ execDeviceId: 'dev_A' })).toBe('dev_A');
    expect(resolveConfirmedExecutorDeviceId({ execDeviceId: '' })).toBe('');
    expect(resolveConfirmedExecutorDeviceId({ execDeviceId: '   ' })).toBe('');
    expect(resolveConfirmedExecutorDeviceId(null)).toBe('');

    // Row 1: A === A -> primary_http
    expect(resolveMobilePickDeliveryTarget('dev_A', 'dev_A')).toBe('primary_http');
    // Row 2: B !== A -> inline_base64
    expect(resolveMobilePickDeliveryTarget('dev_B', 'dev_A')).toBe('inline_base64');
    // Row 3: empty + Primary A -> MUST be inline_base64 (0 POST to Primary A!)
    expect(resolveMobilePickDeliveryTarget('', 'dev_A')).toBe('inline_base64');
    // Row 4: empty + unknown -> inline_base64
    expect(resolveMobilePickDeliveryTarget('', '')).toBe('inline_base64');
  });

  it('composer-boundary Case 1 (A===A): preserves primary_http with uploadUrl and reuses uploaded_remote at send with 0 duplicate 5700', async () => {
    const receivedReqs: Array<Record<string, unknown>> = [];
    setWindowBfHost({
      hostPlatform: 'ios',
      isControlOnly: true,
      apiBaseUrl: 'http://127.0.0.1:41689',
      authToken: 'tok_a',
      mediaPickAndUpload: vi.fn(async (req: Record<string, unknown>) => {
        receivedReqs.push(req);
        return {
          ok: true,
          path: '/var/botflow/uploads/same_host.png',
          sha256: 'abc123',
          attachment_id: 'att_primary_1',
          name: 'same_host.png',
          mimeType: 'image/png',
          sizeBytes: 2048,
          nativePickerUsed: true,
        };
      }),
    });

    const rpcSpy = vi.fn(async () => ({ ok: true, result: {} }));
    mockRpcTransport(rpcSpy);

    const deliveryTarget = resolveMobilePickDeliveryTarget(
      resolveConfirmedExecutorDeviceId({ execDeviceId: 'dev_A' }),
      'dev_A',
    );
    const pickRes = await pickAndUploadNativeMedia({
      projId: 7,
      accept: 'image',
      deliveryTarget,
      maxInlineBytes: MAX_INLINE_UPLOAD_BYTES,
    });

    expect(pickRes.ok).toBe(true);
    expect(receivedReqs[0]?.deliveryTarget).toBe('primary_http');
    expect(receivedReqs[0]?.maxInlineBytes).toBe(MAX_INLINE_UPLOAD_BYTES);
    expect(receivedReqs[0]?.uploadUrl).toBe('http://127.0.0.1:41689/file/upload?proj_id=7');

    if (!pickRes.ok) throw new Error('expected ok');
    const draft = buildNativeMediaDraftAttachment(pickRes.data, { uploadedHostDeviceId: 'dev_A' });
    expect(draft.origin).toBe('uploaded_remote');

    const saved = await uploadPendingDraftAttachments({
      projId: 7,
      convId: 101,
      attachments: [draft],
      botId: 42,
      targetDeviceId: 'dev_A',
      confirmedExecDeviceId: 'dev_A',
      connectedPrimaryDeviceId: 'dev_A',
      remoteExecution: true,
      isControlOnly: true,
    });

    expect(rpcSpy).not.toHaveBeenCalled();
    expect(saved[0]).toMatchObject({
      attachment_id: 'att_primary_1',
      path: '/var/botflow/uploads/same_host.png',
      sha256: 'abc123',
    });
  });

  it('composer-boundary Cases 2 & 3 (B!=A and empty+Primary A): omits uploadUrl, preserves deliveryTarget=inline_base64 & maxInlineBytes, sends non-empty 5700', async () => {
    const receivedReqs: Array<Record<string, unknown>> = [];
    const payloadB64 = Buffer.from('cross-host-real-bytes').toString('base64');
    setWindowBfHost({
      hostPlatform: 'android',
      isControlOnly: true,
      apiBaseUrl: 'http://127.0.0.1:41689',
      authToken: 'tok_a',
      mediaPickAndUpload: vi.fn(async (req: Record<string, unknown>) => {
        receivedReqs.push(req);
        return {
          ok: true,
          path: '',
          name: 'report.pdf',
          mimeType: 'application/pdf',
          sizeBytes: 21,
          dataBase64: payloadB64,
          deliveryTarget: 'inline_base64',
          nativePickerUsed: true,
        };
      }),
    });

    const rpcPayloads: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req: RpcTransportRequest) => {
      const rawJson = req.bodyJson ?? (req.bodyBytes ? new TextDecoder().decode(req.bodyBytes) : '{}');
      const body = JSON.parse(rawJson) as { params?: Record<string, unknown> };
      rpcPayloads.push({ method: req.method, params: body.params ?? {} });
      return {
        ok: true,
        result: {
          attachment_id: 'att_b_1',
          path: '/remote/B/report.pdf',
          name: 'report.pdf',
          mime_type: 'application/pdf',
          size_bytes: 21,
        },
      };
    });

    // Case 2: Confirmed B != A -> inline_base64, uploadUrl omitted, 5700 sends target_device_id=dev_B
    const crossTarget = resolveMobilePickDeliveryTarget(
      resolveConfirmedExecutorDeviceId({ execDeviceId: 'dev_B' }),
      'dev_A',
    );
    expect(crossTarget).toBe('inline_base64');
    const pickCross = await pickAndUploadNativeMedia({
      projId: 9,
      accept: 'file',
      deliveryTarget: crossTarget,
      maxInlineBytes: MAX_INLINE_UPLOAD_BYTES,
    });
    expect(pickCross.ok).toBe(true);
    if (!pickCross.ok) throw new Error('expected ok');
    const crossDraft = buildNativeMediaDraftAttachment(pickCross.data);
    await uploadPendingDraftAttachments({
      projId: 9,
      convId: 202,
      attachments: [crossDraft],
      botId: 99,
      botUid: 'bot_uid_99',
      targetDeviceId: 'dev_B',
      confirmedExecDeviceId: 'dev_B',
      connectedPrimaryDeviceId: 'dev_A',
      remoteExecution: true,
      isControlOnly: true,
    });
    expect(rpcPayloads[0]?.params.target_device_id).toBe('dev_B');
    expect(rpcPayloads[0]?.params.content_b64).toBe(payloadB64);

    // Case 3: Empty client execDeviceId with known Primary A -> MUST use inline_base64 & omit uploadUrl
    const emptyTarget = resolveMobilePickDeliveryTarget(
      resolveConfirmedExecutorDeviceId({ execDeviceId: '' }),
      'dev_A',
    );
    expect(emptyTarget).toBe('inline_base64');

    const pickRes = await pickAndUploadNativeMedia({
      projId: 9,
      accept: 'file',
      deliveryTarget: emptyTarget,
      maxInlineBytes: MAX_INLINE_UPLOAD_BYTES,
    });
    expect(pickRes.ok).toBe(true);
    expect(receivedReqs[1]?.deliveryTarget).toBe('inline_base64');
    expect(receivedReqs[1]?.maxInlineBytes).toBe(MAX_INLINE_UPLOAD_BYTES);
    expect(receivedReqs[1]?.uploadUrl).toBeUndefined();
    expect(receivedReqs[1]?.authToken).toBeUndefined();

    if (!pickRes.ok) throw new Error('expected ok');
    const draft = buildNativeMediaDraftAttachment(pickRes.data);
    expect(draft.origin).toBe('inline_memory');
    expect(draft.dataBase64).toBe(payloadB64);

    const saved = await uploadPendingDraftAttachments({
      projId: 9,
      convId: 202,
      attachments: [draft],
      botId: 99,
      botUid: 'bot_uid_99',
      confirmedExecDeviceId: '',
      connectedPrimaryDeviceId: 'dev_A',
      remoteExecution: true,
      isControlOnly: true,
    });

    expect(rpcPayloads).toHaveLength(2);
    expect(rpcPayloads[1]?.method).toBe('tool.attachment.save');
    expect(rpcPayloads[1]?.params.content_b64).toBe(payloadB64);
    expect(rpcPayloads[1]?.params.bot_id).toBe(99);
    expect(rpcPayloads[1]?.params.bot_uid).toBe('bot_uid_99');
    expect(rpcPayloads[1]?.params.target_device_id).toBeUndefined();
    expect(saved[0]?.path).toBe('/remote/B/report.pdf');
  });

  it('fails closed on post-pick A->B or A->empty host switch, >16MiB cross-host, and empty payload (0 5700 calls)', async () => {
    const rpcSpy = vi.fn(async () => ({ ok: true, result: {} }));
    mockRpcTransport(rpcSpy);

    const pickedOnA = {
      id: 'att_a_1',
      name: 'photo.png',
      mime: 'image/png',
      sizeBytes: 1024,
      localPath: '/var/botflow/A/photo.png',
      deliveryMode: 'path_ref' as const,
      origin: 'uploaded_remote' as const,
      uploadedHostDeviceId: 'dev_A',
    };

    // Host switched A -> B after pick -> BF_ATTACH_HOST_CHANGED_REPICK
    await expect(
      uploadPendingDraftAttachments({
        projId: 1,
        convId: 1,
        attachments: [pickedOnA],
        targetDeviceId: 'dev_B',
        confirmedExecDeviceId: 'dev_B',
        connectedPrimaryDeviceId: 'dev_A',
        remoteExecution: true,
        isControlOnly: true,
      }),
    ).rejects.toMatchObject({ code: 'BF_ATTACH_HOST_CHANGED_REPICK' });

    // Host became empty/unknown after pick -> BF_ATTACH_HOST_CHANGED_REPICK
    await expect(
      uploadPendingDraftAttachments({
        projId: 1,
        convId: 1,
        attachments: [pickedOnA],
        confirmedExecDeviceId: '',
        connectedPrimaryDeviceId: 'dev_A',
        remoteExecution: true,
        isControlOnly: true,
      }),
    ).rejects.toMatchObject({ code: 'BF_ATTACH_HOST_CHANGED_REPICK' });

    // 16 MiB exact passes policy; 16 MiB + 1 byte fails fast
    const ok16m = decideAttachmentUploadRoute({
      att: { id: 'ok16', name: 'ok.bin', mime: 'application/octet-stream', sizeBytes: MAX_INLINE_UPLOAD_BYTES, dataBase64: 'AA==' },
      remoteExecution: true,
      preferPathRef: false,
      hasStreamFile: false,
      hasHostLocalFileReader: false,
    });
    expect(ok16m).toEqual({ route: 'rpc_5700_b64', source: 'draft_b64' });

    const over16m = decideAttachmentUploadRoute({
      att: { id: 'over16', name: 'over.bin', mime: 'application/octet-stream', sizeBytes: MAX_INLINE_UPLOAD_BYTES + 1, dataBase64: 'AA==' },
      remoteExecution: true,
      preferPathRef: false,
      hasStreamFile: false,
      hasHostLocalFileReader: false,
    });
    expect(over16m).toMatchObject({ route: 'fail_fast', errorCode: 'BF_ATTACH_REMOTE_LIMIT_16M' });

    // Empty content_b64 fails fast before 5700
    await expect(
      uploadPendingDraftAttachments({
        projId: 1,
        convId: 1,
        attachments: [{ id: 'empty_1', name: 'x.txt', mime: 'text/plain', sizeBytes: 12, origin: 'inline_memory' }],
        remoteExecution: true,
      }),
    ).rejects.toBeInstanceOf(AttachmentUploadPolicyError);

    expect(rpcSpy).not.toHaveBeenCalled();
  });

  it('desktop retains rawFile alongside localPath, falls back to Electron readLocalFileBase64(filePath, 16MiB) IPC, and preserves streamFile on retry', async () => {
    const readLocalFileBase64 = vi.fn(async (filePath: string, maxBytes?: number) => {
      if (filePath === '/etc/passwd') {
        return { ok: false, code: 'DM_PERM', error: 'path not allowlisted' };
      }
      if (filePath === '/tmp/bf-fixture/huge.bin') {
        return { ok: false, code: 'EXCEEDS_INLINE_LIMIT', sizeBytes: (maxBytes ?? MAX_INLINE_UPLOAD_BYTES) + 1 };
      }
      return { ok: true, sizeBytes: 5, mimeType: 'text/plain', base64: Buffer.from('hello').toString('base64') };
    });
    setWindowBfHost({
      hostPlatform: 'desktop',
      isControlOnly: false,
      getPathForFile: (f: File) => `/tmp/bf-fixture/${f.name}`,
      readLocalFileBase64,
    });

    // Dragged file keeps BOTH path and rawFile -> streamFile registered even with localPath
    const f = new File(['hello-drag'], 'notes.md', { type: 'text/markdown' });
    const built = buildComposerAttachments([f]);
    expect(built[0]?.path).toBe('/tmp/bf-fixture/notes.md');
    expect(built[0]?.rawFile).toBe(f);
    const draftWithPath = await draftAttachmentFromComposerItem(built[0]!);
    expect(getStreamingUploadFile(draftWithPath.id)).toBe(f);
    clearStreamingUploadFile(draftWithPath.id);

    // Path-only openFileDialog attachment reads via positional IPC readLocalFileBase64(filePath, 16_777_216)
    let callCount = 0;
    mockRpcTransport(async () => {
      callCount += 1;
      if (callCount === 1) return { ok: false, error: { code: -1000, name: 'RPC_NETWORK_ERROR', message: 'transient' } };
      return { ok: true, result: { attachment_id: 'att_ipc', path: '/remote/dialog.txt', name: 'dialog.txt', mime_type: 'text/plain', size_bytes: 5 } };
    });

    const dialogDraft = { id: 'dlg_1', name: 'dialog.txt', mime: 'text/plain', sizeBytes: 0, localPath: '/tmp/bf-fixture/dialog.txt', origin: 'local_file' as const };
    await expect(
      uploadPendingDraftAttachments({ projId: 1, convId: 2, attachments: [dialogDraft], remoteExecution: true, targetDeviceId: 'dev_B' }),
    ).rejects.toThrow(/transient/);

    // Retry succeeds using same draft & positional IPC reader
    const retrySaved = await uploadPendingDraftAttachments({ projId: 1, convId: 2, attachments: [dialogDraft], remoteExecution: true, targetDeviceId: 'dev_B' });
    expect(retrySaved[0]?.path).toBe('/remote/dialog.txt');
    expect(readLocalFileBase64).toHaveBeenNthCalledWith(1, '/tmp/bf-fixture/dialog.txt', MAX_INLINE_UPLOAD_BYTES);
    expect(readLocalFileBase64).toHaveBeenNthCalledWith(2, '/tmp/bf-fixture/dialog.txt', MAX_INLINE_UPLOAD_BYTES);

    // >16 MiB returned by IPC fails fast with BF_ATTACH_REMOTE_LIMIT_16M
    await expect(
      uploadPendingDraftAttachments({
        projId: 1,
        convId: 2,
        attachments: [{ id: 'huge_1', name: 'huge.bin', mime: 'application/octet-stream', sizeBytes: 0, localPath: '/tmp/bf-fixture/huge.bin', origin: 'local_file' }],
        remoteExecution: true,
        targetDeviceId: 'dev_B',
      }),
    ).rejects.toMatchObject({ code: 'BF_ATTACH_REMOTE_LIMIT_16M' });

    // Non-allowlisted path rejected with DM_PERM (0 5700 call)
    await expect(
      uploadPendingDraftAttachments({
        projId: 1,
        convId: 2,
        attachments: [{ id: 'bad_1', name: 'passwd', mime: 'text/plain', sizeBytes: 0, localPath: '/etc/passwd', origin: 'local_file' }],
        remoteExecution: true,
        targetDeviceId: 'dev_B',
      }),
    ).rejects.toMatchObject({ code: 'BF_ATTACH_LOCAL_READ_FAILED' });

    // Zero-byte attachment via stream_file or host IPC fails closed with BF_ATTACH_EMPTY_PAYLOAD (0 5700 call)
    const zeroRpcSpy = vi.fn(async () => ({ ok: true, result: {} }));
    mockRpcTransport(zeroRpcSpy);
    const zeroFile = new File([], 'zero.txt', { type: 'text/plain' });
    const zeroDraft = await draftAttachmentFromComposerItem(buildComposerAttachments([zeroFile])[0]!);
    await expect(
      uploadPendingDraftAttachments({
        projId: 1,
        convId: 2,
        attachments: [zeroDraft],
        remoteExecution: true,
        targetDeviceId: 'dev_B',
      }),
    ).rejects.toMatchObject({ code: 'BF_ATTACH_EMPTY_PAYLOAD' });
    clearStreamingUploadFile(zeroDraft.id);

    readLocalFileBase64.mockResolvedValueOnce({ ok: true, sizeBytes: 0, mimeType: 'text/plain', base64: '' });
    await expect(
      uploadPendingDraftAttachments({
        projId: 1,
        convId: 2,
        attachments: [{ id: 'zero_ipc', name: 'zero.txt', mime: 'text/plain', sizeBytes: 0, localPath: '/tmp/bf-fixture/zero.txt', origin: 'local_file' }],
        remoteExecution: true,
        targetDeviceId: 'dev_B',
      }),
    ).rejects.toMatchObject({ code: 'BF_ATTACH_EMPTY_PAYLOAD' });
    expect(zeroRpcSpy).not.toHaveBeenCalled();
  });

  it('requires nonempty uploadedHostDeviceId provenance for uploaded_remote reuse and never permits desktop local_path_ref when confirmedExecDeviceId is empty', () => {
    const noHostAtt = buildNativeMediaDraftAttachment({
      deliveryTarget: resolveMobilePickDeliveryTarget('dev_A', 'dev_A'),
      path: '/A/file.txt',
      name: 'file.txt',
      mimeType: 'text/plain',
      sizeBytes: 39,
      nativePickerUsed: true,
    });
    expect(noHostAtt.origin).toBe('uploaded_remote');
    expect(noHostAtt.uploadedHostDeviceId).toBeUndefined();
    expect(
      decideAttachmentUploadRoute({
        att: noHostAtt,
        preferPathRef: true,
        hasStreamFile: false,
        hasHostLocalFileReader: false,
        isControlOnly: true,
        confirmedExecDeviceId: 'dev_A',
        connectedPrimaryDeviceId: 'dev_A',
        remoteExecution: false,
      }),
    ).toMatchObject({ route: 'fail_fast', errorCode: 'BF_ATTACH_HOST_CHANGED_REPICK' });

    const withHostAtt = buildNativeMediaDraftAttachment(
      {
        deliveryTarget: resolveMobilePickDeliveryTarget('dev_A', 'dev_A'),
        path: '/A/file.txt',
        name: 'file.txt',
        mimeType: 'text/plain',
        sizeBytes: 39,
        nativePickerUsed: true,
      },
      'dev_A',
    );
    expect(withHostAtt.uploadedHostDeviceId).toBe('dev_A');
    expect(
      decideAttachmentUploadRoute({
        att: withHostAtt,
        preferPathRef: true,
        hasStreamFile: false,
        hasHostLocalFileReader: false,
        isControlOnly: true,
        confirmedExecDeviceId: 'dev_A',
        connectedPrimaryDeviceId: 'dev_A',
        remoteExecution: false,
      }),
    ).toEqual({ route: 'reuse_uploaded_remote' });

    // Unknown desktop executor MUST NEVER get local_path_ref
    expect(
      decideAttachmentUploadRoute({
        att: { ...withHostAtt, origin: 'local_file' },
        preferPathRef: true,
        hasStreamFile: false,
        hasHostLocalFileReader: true,
        isControlOnly: false,
        confirmedExecDeviceId: '',
        remoteExecution: false,
      }),
    ).toEqual({ route: 'rpc_5700_b64', source: 'host_ipc_read' });
  });

  it('real CompactChatView -> sendConvMessage: persists pick-time primary host, reuses A===A with 0 duplicate 5700, fails closed on A->B / A->unknown / primary switch, and proxies B / unknown rows with identical bytes', async () => {
    const seedBotAndConv = (convId: number, execDeviceId: string) => {
      workspaceStore.projects = [
        {
          id: 1, projUid: 'proj-bf826', name: 'BF826', description: '',
          workspacePath: '/tmp/bf826', managerBotId: 51, stages: [], homeModulesOrder: [], archived: false,
        },
      ];
      workspaceStore.bots = [
        {
          id: 51, botUid: 'bot_uid_51', projId: 1, groupId: 0, name: 'Bot51', role: 'worker',
          isManager: false, orgRole: 'worker', vendor: 'agy', model: 'gemini-2.5-pro',
          reasoningTier: 'high', permMode: 'standard', dmConvId: convId, execDeviceId,
          bindEpoch: 1, sortOrder: 0, hidden: false, pinned: false, handoffSummary: '', extraDirs: [],
        },
      ];
      chatStore.conversations = [
        { id: convId, projId: 1, title: 'Bot51', isGroup: false, memberBotIds: [51], dissolved: false, unreadCount: 0 },
      ];
      chatStore.messagesByConv = { [convId]: [] };
    };

    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req: RpcTransportRequest) => {
      const rawJson = req.bodyJson ?? (req.bodyBytes ? new TextDecoder().decode(req.bodyBytes) : '{}');
      const body = JSON.parse(rawJson) as { params?: Record<string, unknown> };
      rpcCalls.push({ method: req.method, params: body.params ?? {} });
      if (req.method === 'chat.msg.history') return { ok: true, result: { messages: [], has_more: false } };
      if (req.method === 'tool.attachment.save') {
        return {
          ok: true,
          result: {
            attachment_id: 'att_saved_b',
            path: '/remote/B/payload.bin',
            name: String(body.params?.file_name ?? 'payload.bin'),
            mime_type: String(body.params?.mime_type ?? 'application/octet-stream'),
            size_bytes: Number(body.params?.size_bytes ?? 0),
          },
        };
      }
      return { ok: true, result: { msg_id: 901, conv_seq: 1, status: 'SENT' } };
    });

    // 1. Confirmed A === A: CompactChatView pick captures pick-time primaryDeviceId='dev_A', sendConvMessage reuses with 0 duplicate 5700
    seedBotAndConv(8261, 'dev_A');
    clusterStore.status = { ...clusterStore.status, primaryDeviceId: 'dev_A', localDeviceId: 'phone_1' };
    const mediaSpy = vi.fn().mockResolvedValue({
      ok: true,
      path: '/A/uploads/same_host.txt',
      sha256: 'sha_a_1',
      attachment_id: 'att_a_1',
      name: 'same_host.txt',
      mimeType: 'text/plain',
      sizeBytes: 39,
      nativePickerUsed: true,
    });
    setWindowBfHost({
      hostPlatform: 'ios',
      isControlOnly: true,
      apiBaseUrl: 'http://127.0.0.1:41689',
      authToken: 'tok_a',
      mediaPickAndUpload: mediaSpy,
    });

    const view = render(CompactChatView, {
      props: {
        convId: 8261, projId: 1, botId: 51,
        onBack: vi.fn(), onOpenBotSpace: vi.fn(), onOpenPreviewUrl: vi.fn(),
      },
    });
    await fireEvent.click(screen.getByTestId('phone-composer-attach-btn'));
    await fireEvent.click(screen.getByTestId('phone-add-ctx-file'));
    await tick();

    const picked = draftsStore.get(8261).attachments[0];
    expect(picked?.origin).toBe('uploaded_remote');
    expect(picked?.uploadedHostDeviceId).toBe('dev_A');

    await sendConvMessage({ projId: 1, convId: 8261, botId: 51, text: 'hello A', vendor: 'agy', model: 'gemini-2.5-pro', tier: 'high' });
    expect(rpcCalls.filter((c) => c.method === 'tool.attachment.save')).toHaveLength(0);
    const sendCall = rpcCalls.find((c) => c.method === 'chat.msg.send');
    expect(sendCall).toBeTruthy();

    // 2. Same draft picked on A, then bot switches A -> B before send -> fail closed BF_ATTACH_HOST_CHANGED_REPICK (0 5700)
    if (draftsStore.get(8261).attachments.length === 0 && picked) draftsStore.addAttachment(8261, picked);
    workspaceStore.bots = [{ ...workspaceStore.bots[0]!, execDeviceId: 'dev_B' }];
    await expect(
      sendConvMessage({ projId: 1, convId: 8261, botId: 51, text: 'switched B', vendor: 'agy', model: 'gemini-2.5-pro', tier: 'high' }),
    ).rejects.toMatchObject({ code: 'BF_ATTACH_HOST_CHANGED_REPICK' });

    // 3. Same draft picked on A, then bot becomes unknown ('') before send -> fail closed BF_ATTACH_HOST_CHANGED_REPICK
    if (draftsStore.get(8261).attachments.length === 0 && picked) draftsStore.addAttachment(8261, picked);
    workspaceStore.bots = [{ ...workspaceStore.bots[0]!, execDeviceId: '' }];
    await expect(
      sendConvMessage({ projId: 1, convId: 8261, botId: 51, text: 'unknown exec', vendor: 'agy', model: 'gemini-2.5-pro', tier: 'high' }),
    ).rejects.toMatchObject({ code: 'BF_ATTACH_HOST_CHANGED_REPICK' });

    // 4. Same draft picked on A, then primary AND bot switch to B -> provenance 'dev_A' != 'dev_B' fails closed!
    if (draftsStore.get(8261).attachments.length === 0 && picked) draftsStore.addAttachment(8261, picked);
    clusterStore.status = { ...clusterStore.status, primaryDeviceId: 'dev_B' };
    workspaceStore.bots = [{ ...workspaceStore.bots[0]!, execDeviceId: 'dev_B' }];
    await expect(
      sendConvMessage({ projId: 1, convId: 8261, botId: 51, text: 'primary switched', vendor: 'agy', model: 'gemini-2.5-pro', tier: 'high' }),
    ).rejects.toMatchObject({ code: 'BF_ATTACH_HOST_CHANGED_REPICK' });
    expect(rpcCalls.filter((c) => c.method === 'tool.attachment.save')).toHaveLength(0);

    // 5. Mobile unknown exec + unknown primary ('', '') -> inline_base64 (0 uploadUrl), 5700 receives identical bytes
    draftsStore.clear(8261);
    clusterStore.status = { ...clusterStore.status, primaryDeviceId: '' };
    workspaceStore.bots = [{ ...workspaceStore.bots[0]!, execDeviceId: '' }];
    await tick();
    const rawBytes = 'exact-binary-bytes-verified-on-B';
    const rawB64 = Buffer.from(rawBytes, 'utf8').toString('base64');
    mediaSpy.mockResolvedValueOnce({
      ok: true,
      path: '',
      name: 'exact.txt',
      mimeType: 'text/plain',
      sizeBytes: rawBytes.length,
      dataBase64: rawB64,
      deliveryTarget: 'inline_base64',
      nativePickerUsed: true,
    });
    await fireEvent.click(screen.getByTestId('phone-composer-attach-btn'));
    await fireEvent.click(screen.getByTestId('phone-add-ctx-file'));
    await tick();
    expect(mediaSpy.mock.calls[1]?.[0]?.deliveryTarget).toBe('inline_base64');
    expect(mediaSpy.mock.calls[1]?.[0]?.uploadUrl).toBeUndefined();

    await sendConvMessage({ projId: 1, convId: 8261, botId: 51, text: 'both unknown', vendor: 'agy', model: 'gemini-2.5-pro', tier: 'high' });
    const saveCalls = rpcCalls.filter((c) => c.method === 'tool.attachment.save');
    expect(saveCalls).toHaveLength(1);
    expect(Buffer.from(String(saveCalls[0]?.params.content_b64 ?? ''), 'base64').toString('utf8')).toBe(rawBytes);
    expect(saveCalls[0]?.params.bot_id).toBe(51);
    expect(saveCalls[0]?.params.bot_uid).toBe('bot_uid_51');
    expect(saveCalls[0]?.params.target_device_id).toBeUndefined();
    view.unmount();
  });

  it('real Desktop sendConvMessage: unknown/absent executor routes via 5700 IPC bytes (NEVER local_path_ref), confirmed local uses local_path_ref', async () => {
    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req: RpcTransportRequest) => {
      const rawJson = req.bodyJson ?? (req.bodyBytes ? new TextDecoder().decode(req.bodyBytes) : '{}');
      const body = JSON.parse(rawJson) as { params?: Record<string, unknown> };
      rpcCalls.push({ method: req.method, params: body.params ?? {} });
      if (req.method === 'tool.attachment.save') {
        return {
          ok: true,
          result: { attachment_id: 'att_desk_b', path: '/remote/B/desk.txt', name: 'desk.txt', mime_type: 'text/plain', size_bytes: 11 },
        };
      }
      return { ok: true, result: { msg_id: 902, conv_seq: 1, status: 'SENT' } };
    });

    const exactDesktopBytes = 'desktop-ipc';
    const readLocalFileBase64 = vi.fn(async () => ({
      ok: true,
      sizeBytes: exactDesktopBytes.length,
      mimeType: 'text/plain',
      base64: Buffer.from(exactDesktopBytes, 'utf8').toString('base64'),
    }));
    setWindowBfHost({
      hostPlatform: 'desktop',
      isControlOnly: false,
      readLocalFileBase64,
    });

    workspaceStore.projects = [
      {
        id: 1, projUid: 'proj-d', name: 'Desk', description: '',
        workspacePath: '/tmp/desk', managerBotId: 61, stages: [], homeModulesOrder: [], archived: false,
      },
    ];
    workspaceStore.bots = [
      {
        id: 61, botUid: 'bot_uid_61', projId: 1, groupId: 0, name: 'UnknownExecBot', role: 'worker',
        isManager: false, orgRole: 'worker', vendor: 'agy', model: 'gemini-2.5-pro',
        reasoningTier: 'high', permMode: 'standard', dmConvId: 8262, execDeviceId: '',
        bindEpoch: 1, sortOrder: 0, hidden: false, pinned: false, handoffSummary: '', extraDirs: [],
      },
      {
        id: 62, botUid: 'bot_uid_62', projId: 1, groupId: 0, name: 'LocalExecBot', role: 'worker',
        isManager: false, orgRole: 'worker', vendor: 'agy', model: 'gemini-2.5-pro',
        reasoningTier: 'high', permMode: 'standard', dmConvId: 8263, execDeviceId: 'dev_local_A',
        bindEpoch: 1, sortOrder: 1, hidden: false, pinned: false, handoffSummary: '', extraDirs: [],
      },
    ];
    clusterStore.status = { ...clusterStore.status, localDeviceId: 'dev_local_A', primaryDeviceId: 'dev_local_A' };
    clusterStore.nodes = [
      {
        deviceId: 'dev_local_A', name: 'LocalPC', osLabel: 'Windows', deviceFormFactor: 'desktop',
        roleTier: ROLE_TIER.LAPTOP, online: true, rttMs: 1, isLocal: true, isPrimary: true,
        remoteControlAllowed: true, canRunBot: true, harnessCaps: {},
      },
    ];

    // Unknown/absent desktop executor MUST evaluate as remote (NOT confirmed local)
    expect(isConfirmedLocalExecutionBot(workspaceStore.bots[0])).toBe(false);
    expect(isRemoteExecutionBot(workspaceStore.bots[0])).toBe(true);
    expect(isRemoteExecutionBot(null)).toBe(true);
    expect(isConfirmedLocalExecutionBot(workspaceStore.bots[1])).toBe(true);
    expect(isRemoteExecutionBot(workspaceStore.bots[1])).toBe(false);

    // Send with unknown desktop executor -> MUST read bytes via IPC & call 5700 (NEVER local_path_ref!)
    draftsStore.addAttachment(8262, {
      id: 'desk_att_1', name: 'desk.txt', mime: 'text/plain', sizeBytes: 11,
      localPath: 'C:/tmp/desk.txt', deliveryMode: 'path_ref', origin: 'local_file',
    });
    await sendConvMessage({ projId: 1, convId: 8262, botId: 61, text: 'send unknown desktop', vendor: 'agy', model: 'gemini-2.5-pro', tier: 'high' });
    const deskSaveCalls = rpcCalls.filter((c) => c.method === 'tool.attachment.save');
    expect(deskSaveCalls).toHaveLength(1);
    expect(readLocalFileBase64).toHaveBeenCalledWith('C:/tmp/desk.txt', MAX_INLINE_UPLOAD_BYTES);
    expect(Buffer.from(String(deskSaveCalls[0]?.params.content_b64 ?? ''), 'base64').toString('utf8')).toBe(exactDesktopBytes);
    expect(deskSaveCalls[0]?.params.target_device_id).toBeUndefined();

    // Send with confirmed local desktop executor -> uses local_path_ref (0 additional 5700 calls)
    draftsStore.addAttachment(8263, {
      id: 'desk_att_2', name: 'local.txt', mime: 'text/plain', sizeBytes: 11,
      localPath: 'C:/tmp/local.txt', deliveryMode: 'path_ref', origin: 'local_file',
    });
    await sendConvMessage({ projId: 1, convId: 8263, botId: 62, text: 'send local desktop', vendor: 'agy', model: 'gemini-2.5-pro', tier: 'high' });
    expect(rpcCalls.filter((c) => c.method === 'tool.attachment.save')).toHaveLength(1);
    const localSend = rpcCalls.filter((c) => c.method === 'chat.msg.send')[1];
    expect((localSend?.params.attachments as Array<{ path?: string }>)?.[0]?.path).toBe('C:/tmp/local.txt');
  });

  it('BF-638 vs BF-826 separation: unknown/empty exec triggers 0 enter-resume probes while still routing desktop uploads to 5700 (rpc_5700_b64)', async () => {
    clusterStore.status = { ...clusterStore.status, localDeviceId: 'dev_local_A', primaryDeviceId: 'dev_local_A' };
    clusterStore.nodes = [
      {
        deviceId: 'dev_local_A', name: 'LocalPC', osLabel: 'Windows', deviceFormFactor: 'desktop',
        roleTier: ROLE_TIER.LAPTOP, online: true, rttMs: 1, isLocal: true, isPrimary: true,
        remoteControlAllowed: true, canRunBot: true, harnessCaps: {},
      },
      {
        deviceId: 'dev_remote_B', name: 'RemoteMac', osLabel: 'macOS', deviceFormFactor: 'desktop',
        roleTier: ROLE_TIER.LAPTOP, online: true, rttMs: 12, isLocal: false, isPrimary: false,
        remoteControlAllowed: true, canRunBot: true, harnessCaps: {},
      },
    ];

    const unknownExecBot = {
      id: 71, botUid: 'bot_uid_71', projId: 1, groupId: 0, name: 'IdleUnknownBot', role: 'worker' as const,
      isManager: false, orgRole: 'worker' as const, vendor: 'agy' as const, model: 'gemini-2.5-pro',
      reasoningTier: 'high', permMode: 'standard', dmConvId: 8271, execDeviceId: '',
      bindEpoch: 1, sortOrder: 0, hidden: false, pinned: false, handoffSummary: '', extraDirs: [],
    };
    const confirmedLocalBot = { ...unknownExecBot, id: 72, botUid: 'bot_uid_72', name: 'LocalBot', dmConvId: 8272, execDeviceId: 'dev_local_A' };
    const explicitRemoteBot = { ...unknownExecBot, id: 73, botUid: 'bot_uid_73', name: 'RemoteBot', dmConvId: 8273, execDeviceId: 'dev_remote_B' };

    // (a) Unknown/null bot: conservative upload remote === true, confirmed remote === false
    expect(isRemoteExecutionBot(unknownExecBot)).toBe(true);
    expect(isRemoteExecutionBot(null)).toBe(true);
    expect(isConfirmedRemoteExecutionBot(unknownExecBot)).toBe(false);
    expect(isConfirmedRemoteExecutionBot(null)).toBe(false);

    // (b) Explicit remote vs confirmed local
    expect(isConfirmedRemoteExecutionBot(explicitRemoteBot)).toBe(true);
    expect(isConfirmedRemoteExecutionBot(confirmedLocalBot)).toBe(false);
    expect(isConfirmedLocalExecutionBot(confirmedLocalBot)).toBe(true);

    // (c) runChatEnterResumeProbe: 0 resumeActiveStreams calls for idle unknown-exec bot, >=1 for confirmed remote bot
    const resumeSpy = vi.spyOn(streamStore, 'resumeActiveStreams').mockResolvedValue(0);
    const probeMap = new Map<number, number>();
    runChatEnterResumeProbe({
      perspective: 'dialog',
      activePerspectiveBot: null,
      primaryBot: unknownExecBot,
      effectiveConvId: 8271,
      botConvIdsKey: '',
      activeBotSendTargets: [],
      lastEnterProbeKey: '',
      enterResumeProbeAt: probeMap,
    });
    expect(resumeSpy).toHaveBeenCalledTimes(0);

    runChatEnterResumeProbe({
      perspective: 'dialog',
      activePerspectiveBot: null,
      primaryBot: explicitRemoteBot,
      effectiveConvId: 8273,
      botConvIdsKey: '',
      activeBotSendTargets: [],
      lastEnterProbeKey: '',
      enterResumeProbeAt: probeMap,
    });
    expect(resumeSpy).toHaveBeenCalledTimes(1);
    expect(resumeSpy).toHaveBeenCalledWith(8273, { dedup: true });

    // BF-826 Probe A invariant still holds: unknown desktop exec -> rpc_5700_b64 (NEVER local_path_ref)
    expect(
      decideAttachmentUploadRoute({
        att: { id: 'u1', name: 'f.txt', mime: 'text/plain', sizeBytes: 39, localPath: '/A/f.txt', origin: 'local_file' },
        preferPathRef: true,
        hasStreamFile: false,
        hasHostLocalFileReader: true,
        isControlOnly: false,
        confirmedExecDeviceId: '',
        remoteExecution: isRemoteExecutionBot(unknownExecBot),
      }),
    ).toEqual({ route: 'rpc_5700_b64', source: 'host_ipc_read' });
  });
});
