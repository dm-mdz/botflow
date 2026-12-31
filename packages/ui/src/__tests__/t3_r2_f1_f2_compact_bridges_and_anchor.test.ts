import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { chatStore, type ChatMessage } from '../bindings/chat.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { connStore } from '../bindings/conn.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { ChatPane, readingAnchorStore } from '../components/chat';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import CompactDevicesTab from '../shells/compact/CompactDevicesTab.svelte';
import CompactWorkbenchOverlay from '../shells/compact/CompactWorkbenchOverlay.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function makeSeededMessages(convId: number, count: number): ChatMessage[] {
  const out: ChatMessage[] = [];
  for (let i = 1; i <= count; i += 1) {
    out.push({
      id: i,
      convId,
      convSeq: i,
      senderRole: i % 2 === 1 ? 'user' : 'assistant',
      senderBotId: i % 2 === 0 ? 11 : undefined,
      senderName: i % 2 === 1 ? '我' : 'CompactBot',
      content: `Persisted message #${i} for Compact<->Wide reading anchor verification.`,
      status: 'SENT',
      queueState: 'SENT',
      msgStatus: 'done',
      createdAtMs: 1_760_000_000_000 + i * 1000,
    });
  }
  return out;
}

function seedWorkspaceAndConv(convId: number, msgCount = 40): void {
  workspaceStore.projects = [
    {
      id: 1,
      projUid: 'proj-1',
      name: 'BotFlow Mobile',
      description: '',
      workspacePath: '/tmp/bf-r2',
      managerBotId: 11,
      stages: [],
      homeModulesOrder: [],
      archived: false,
    },
  ];
  workspaceStore.bots = [
    {
      id: 11,
      botUid: 'bot-11',
      projId: 1,
      groupId: 0,
      name: 'CompactBot',
      role: 'worker',
      isManager: false,
      orgRole: 'worker',
      vendor: 'agy',
      model: 'gemini-2.5-pro',
      reasoningTier: 'high',
      permMode: 'standard',
      dmConvId: convId,
      execDeviceId: 'dev-mac',
      bindEpoch: 1,
      sortOrder: 0,
      hidden: false,
      pinned: false,
      handoffSummary: '',
      extraDirs: [],
    },
  ];
  chatStore.conversations = [
    {
      id: convId,
      projId: 1,
      title: 'CompactBot',
      isGroup: false,
      memberBotIds: [11],
      dissolved: false,
      unreadCount: 0,
    },
  ];
  chatStore.messagesByConv = {
    [convId]: makeSeededMessages(convId, msgCount),
  };
  routerStore.projId = 1;
  routerStore.convId = convId;
  routerStore.selectedBotId = 11;
  routerStore.activePane = 'chat';
}

describe('T3-R2-S3: F1 Compact 6-Bridge Wiring & F2 Deterministic Non-Tail Reading Anchor', () => {
  const origBfHost = (window as unknown as { bfHost?: unknown }).bfHost;

  beforeEach(() => {
    resetTestHarness();
    readingAnchorStore.reset();
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.history') {
        const rawBody = req.bodyJson || new TextDecoder().decode(req.bodyBytes);
        const parsed = rawBody
          ? (JSON.parse(rawBody) as { conv_id?: unknown; params?: { conv_id?: unknown } })
          : {};
        const cid = Number(parsed.params?.conv_id ?? parsed.conv_id ?? 0);
        const existing = chatStore.getMessages(cid);
        return {
          ok: true,
          result: {
            messages: existing.map((m) => ({
              id: m.id,
              msg_id: m.id,
              conv_id: m.convId,
              conv_seq: m.convSeq,
              sender_type: m.senderRole === 'user' ? 'human' : 'bot',
              sender_role: m.senderRole,
              sender_bot_id: m.senderBotId,
              sender_name: m.senderName,
              content: m.content,
              status: m.status,
              queue_state: m.queueState ?? m.status,
              msg_status: m.msgStatus,
              created_at_ms: m.createdAtMs,
            })),
            has_more: false,
          },
        };
      }
      return { ok: true, result: {} };
    });
    (window as unknown as { bfHost?: unknown }).bfHost = undefined;
  });

  afterEach(() => {
    cleanup();
    readingAnchorStore.reset();
    (window as unknown as { bfHost?: unknown }).bfHost = origBfHost;
    vi.restoreAllMocks();
  });

  describe('F1-a: CompactChatView / CompactChatComposer media.pickAndUpload', () => {
    it('invokes flat shim bfHost.mediaPickAndUpload FIRST on mobile host (Case 1 same-host primary_http & Case 3 unknown exec inline_base64)', async () => {
      seedWorkspaceAndConv(71, 4);
      // BF-826 (R1227-035814-POWERPC, BF821_833_FE_FIX_LLD_R3.md §2.1): Case 1 primary_http requires confirmed same-host execDeviceId === primaryDeviceId
      clusterStore.status = { ...clusterStore.status, primaryDeviceId: 'dev-mac' };
      const mediaSpy = vi.fn().mockResolvedValue({
        ok: true,
        path: '/uploads/native_photo.png',
        name: 'native_photo.png',
        mimeType: 'image/png',
        sizeBytes: 42_000,
        nativePickerUsed: true,
      });
      (window as unknown as { bfHost?: unknown }).bfHost = {
        isControlOnly: true,
        hostPlatform: 'ios',
        apiBaseUrl: 'http://127.0.0.1:41689',
        authToken: 'tok-native',
        mediaPickAndUpload: mediaSpy,
      };

      const { container, unmount } = render(CompactChatView, {
        props: {
          convId: 71,
          projId: 1,
          botId: 11,
          onBack: vi.fn(),
          onOpenBotSpace: vi.fn(),
          onOpenPreviewUrl: vi.fn(),
          onOpenVoiceSheet: vi.fn(),
        },
      });

      const webInput = container.querySelector<HTMLInputElement>('input[type="file"][accept="image/*"]');
      expect(webInput).toBeTruthy();
      const webClickSpy = vi.spyOn(webInput!, 'click');

      await fireEvent.click(screen.getByTestId('phone-composer-attach-btn'));
      await fireEvent.click(screen.getByTestId('phone-add-ctx-image'));
      await tick();

      expect(mediaSpy).toHaveBeenCalledTimes(1);
      expect(mediaSpy.mock.calls[0]?.[0]).toMatchObject({
        accept: 'image',
        deliveryTarget: 'primary_http',
        uploadUrl: 'http://127.0.0.1:41689/file/upload?proj_id=1',
        authToken: 'tok-native',
      });
      expect(webClickSpy).not.toHaveBeenCalled();
      expect(draftsStore.get(71).attachments).toHaveLength(1);
      expect(draftsStore.get(71).attachments[0]).toMatchObject({
        name: 'native_photo.png',
        localPath: '/uploads/native_photo.png',
        deliveryMode: 'path_ref',
      });
      expect(screen.getByTestId('phone-composer-attachments').textContent).toContain('native_photo.png');

      // Case 3 (BF-826 R3): empty client execDeviceId with known Primary A MUST use inline_base64 and omit uploadUrl
      workspaceStore.bots = [{ ...workspaceStore.bots[0]!, execDeviceId: '' }];
      mediaSpy.mockResolvedValueOnce({
        ok: true,
        name: 'cross_host.png',
        mimeType: 'image/png',
        sizeBytes: 128,
        dataBase64: 'AQID',
        nativePickerUsed: true,
      });
      await tick();
      await fireEvent.click(screen.getByTestId('phone-composer-attach-btn'));
      await fireEvent.click(screen.getByTestId('phone-add-ctx-image'));
      await tick();
      expect(mediaSpy).toHaveBeenCalledTimes(2);
      expect(mediaSpy.mock.calls[1]?.[0]).toMatchObject({
        accept: 'image',
        deliveryTarget: 'inline_base64',
        maxInlineBytes: 16 * 1024 * 1024,
      });
      expect(mediaSpy.mock.calls[1]?.[0]?.uploadUrl).toBeUndefined();
      unmount();
    });

    it('shows visible degraded notice and falls back to web <input type="file"> ONLY on unsupported_on_host', async () => {
      seedWorkspaceAndConv(72, 4);
      (window as unknown as { bfHost?: unknown }).bfHost = {
        isControlOnly: true,
        hostPlatform: 'web',
        apiBaseUrl: 'http://127.0.0.1:41689',
      };

      const { container } = render(CompactChatView, {
        props: {
          convId: 72,
          projId: 1,
          botId: 11,
          onBack: vi.fn(),
          onOpenBotSpace: vi.fn(),
          onOpenPreviewUrl: vi.fn(),
          onOpenVoiceSheet: vi.fn(),
        },
      });

      const fileInput = container.querySelector<HTMLInputElement>('input[type="file"]:not([accept])');
      expect(fileInput).toBeTruthy();
      const webClickSpy = vi.spyOn(fileInput!, 'click');

      await fireEvent.click(screen.getByTestId('phone-composer-attach-btn'));
      await fireEvent.click(screen.getByTestId('phone-add-ctx-file'));
      await tick();

      const notice = screen.getByTestId('phone-composer-bridge-notice');
      expect(notice.getAttribute('data-bridge-status')).toBe('unsupported_on_host');
      expect(webClickSpy).toHaveBeenCalledTimes(1);
    });

    it('shows OS settings hint on permission_denied without clicking web picker or spoofing success', async () => {
      seedWorkspaceAndConv(73, 4);
      const deniedSpy = vi.fn().mockResolvedValue({
        ok: false,
        errorCode: 'permission_denied',
        message: 'Photos permission_denied',
      });
      (window as unknown as { bfHost?: unknown }).bfHost = {
        isControlOnly: true,
        hostPlatform: 'ios',
        apiBaseUrl: 'http://127.0.0.1:41689',
        mobileSixBridges: {
          pickAndUploadMedia: deniedSpy,
        },
      };

      const { container } = render(CompactChatView, {
        props: {
          convId: 73,
          projId: 1,
          botId: 11,
          onBack: vi.fn(),
          onOpenBotSpace: vi.fn(),
          onOpenPreviewUrl: vi.fn(),
          onOpenVoiceSheet: vi.fn(),
        },
      });

      const imgInput = container.querySelector<HTMLInputElement>('input[type="file"][accept="image/*"]');
      const webClickSpy = vi.spyOn(imgInput!, 'click');

      await fireEvent.click(screen.getByTestId('phone-composer-attach-btn'));
      await fireEvent.click(screen.getByTestId('phone-add-ctx-image'));
      await tick();

      expect(deniedSpy).toHaveBeenCalledTimes(1);
      expect(webClickSpy).not.toHaveBeenCalled();
      expect(draftsStore.get(73).attachments).toHaveLength(0);
      const notice = screen.getByTestId('phone-composer-bridge-notice');
      expect(notice.getAttribute('data-bridge-status')).toBe('permission_denied');
    });
  });

  describe('F1-b: CompactWorkbenchOverlay -> Wide BotLibraryTab system.share', () => {
    it('wires Share button in reused Wide BotLibraryTab to native systemShare, copy-summary fallback on unsupported_on_host, and OS hint on permission_denied', async () => {
      seedWorkspaceAndConv(74, 2);
      connStore.status = 'connected';
      mockRpcTransport(async (req) => {
        if (req.method === 'tool.file.attach.list') {
          return {
            ok: true,
            result: {
              items: [
                {
                  id: 740,
                  proj_id: 1,
                  bot_id: 11,
                  name: 'brief.md',
                  mime_type: 'text/markdown',
                  size_bytes: 512,
                  file_path: '/tmp/bf-r2/brief.md',
                  created_ms: 1_760_000_000_000,
                },
              ],
            },
          };
        }
        return { ok: true, result: {} };
      });

      const shareSpy = vi.fn().mockResolvedValue({ ok: true });
      (window as unknown as { bfHost?: unknown }).bfHost = {
        isControlOnly: true,
        hostPlatform: 'ios',
        systemShare: shareSpy,
      };

      const r1 = render(CompactWorkbenchOverlay, {
        props: { open: true, botId: 11, projId: 1, onClose: vi.fn() },
      });
      await fireEvent.click(screen.getByTestId('wb-pill-library'));
      await vi.waitFor(() => expect(screen.getByTestId('bot-library-share-btn')).toBeTruthy());
      await fireEvent.click(screen.getByTestId('bot-library-share-btn'));
      await tick();
      expect(shareSpy).toHaveBeenCalledWith(
        expect.objectContaining({ kind: 'file', title: 'brief.md' }),
      );
      expect(screen.getByTestId('bot-library-share-notice').textContent).toMatch(/系统分享|Shared/);
      r1.unmount();

      // unsupported_on_host -> copy fallback + visible notice
      const writeText = vi.fn().mockResolvedValue(undefined);
      Object.defineProperty(navigator, 'clipboard', {
        configurable: true,
        value: { writeText },
      });
      (window as unknown as { bfHost?: unknown }).bfHost = {
        isControlOnly: true,
        hostPlatform: 'web',
      };
      const r2 = render(CompactWorkbenchOverlay, {
        props: { open: true, botId: 11, projId: 1, onClose: vi.fn() },
      });
      await fireEvent.click(screen.getByTestId('wb-pill-library'));
      await vi.waitFor(() => expect(screen.getByTestId('bot-library-share-btn')).toBeTruthy());
      await fireEvent.click(screen.getByTestId('bot-library-share-btn'));
      await tick();
      expect(writeText).toHaveBeenCalledWith(expect.stringContaining('brief.md'));
      expect(screen.getByTestId('bot-library-share-notice').textContent).toMatch(/复制|copied/i);
      r2.unmount();

      // permission_denied -> OS settings hint
      (window as unknown as { bfHost?: unknown }).bfHost = {
        isControlOnly: true,
        hostPlatform: 'android',
        systemShare: vi.fn().mockResolvedValue({ ok: false, errorCode: 'permission_denied' }),
      };
      render(CompactWorkbenchOverlay, {
        props: { open: true, botId: 11, projId: 1, onClose: vi.fn() },
      });
      await fireEvent.click(screen.getByTestId('wb-pill-library'));
      await vi.waitFor(() => expect(screen.getByTestId('bot-library-share-btn')).toBeTruthy());
      await fireEvent.click(screen.getByTestId('bot-library-share-btn'));
      await tick();
      expect(screen.getByTestId('bot-library-share-notice').textContent).toMatch(/拒绝|denied/i);
    });
  });

  describe('F1-c: CompactDevicesTab qr.scan', () => {
    it('invokes qrScan first, supports native success, unsupported_on_host manual fallback, and permission_denied OS hint', async () => {
      clusterStore.nodes = [];
      const onOpenPairEnroll = vi.fn();
      const qrSpy = vi.fn().mockResolvedValue({
        ok: true,
        rawText: 'http://192.168.50.7:41689',
        expiresAtMs: Date.now() + 60_000,
      });
      (window as unknown as { bfHost?: unknown }).bfHost = {
        isControlOnly: true,
        hostPlatform: 'ios',
        qrScan: qrSpy,
      };

      const r1 = render(CompactDevicesTab, {
        props: { onOpenRemoteDesk: vi.fn(), onOpenPairEnroll },
      });
      await fireEvent.click(screen.getByTestId('phone-devices-enroll-btn'));
      await tick();
      expect(qrSpy).toHaveBeenCalledTimes(1);
      expect(screen.getByTestId('phone-devices-qr-notice').getAttribute('data-qr-status')).toBe('scanned');
      expect(routerStore.pairGuideOpen).toBe(true);
      expect(routerStore.pairGuidePrefill).toEqual({ host: '192.168.50.7', port: 41689 });
      r1.unmount();

      // unsupported_on_host -> degraded notice + manual pair callback
      const onFallbackPair = vi.fn();
      (window as unknown as { bfHost?: unknown }).bfHost = {
        isControlOnly: true,
        hostPlatform: 'web',
      };
      const r2 = render(CompactDevicesTab, {
        props: { onOpenRemoteDesk: vi.fn(), onOpenPairEnroll: onFallbackPair },
      });
      await fireEvent.click(screen.getByTestId('phone-devices-enroll-btn'));
      await tick();
      expect(screen.getByTestId('phone-devices-qr-notice').getAttribute('data-qr-status')).toBe(
        'unsupported_on_host',
      );
      expect(onFallbackPair).toHaveBeenCalledTimes(1);
      r2.unmount();

      // permission_denied -> OS settings hint, manual button available, no auto-spoof
      const onPermManual = vi.fn();
      (window as unknown as { bfHost?: unknown }).bfHost = {
        isControlOnly: true,
        hostPlatform: 'android',
        mobileSixBridges: {
          scanQr: vi.fn().mockResolvedValue({
            ok: false,
            errorCode: 'permission_denied',
            message: 'camera_denied',
          }),
        },
      };
      render(CompactDevicesTab, {
        props: { onOpenRemoteDesk: vi.fn(), onOpenPairEnroll: onPermManual },
      });
      await fireEvent.click(screen.getByTestId('phone-devices-enroll-btn'));
      await tick();
      expect(screen.getByTestId('phone-devices-qr-notice').getAttribute('data-qr-status')).toBe(
        'permission_denied',
      );
      expect(onPermManual).not.toHaveBeenCalled();
      await fireEvent.click(screen.getByTestId('phone-devices-manual-pair-btn'));
      expect(onPermManual).toHaveBeenCalledTimes(1);
    });
  });

  describe('F2: Deterministic Compact <-> Wide Non-Tail Reading Anchor Handoff', () => {
    it('persists non-tail reading anchor from CompactChatView and restores & holds exact msgId in Wide ChatPane and back to Compact', async () => {
      seedWorkspaceAndConv(77, 40);

      // 1. Mount CompactChatView (simulating 390x844 portrait)
      const compactMount = render(CompactChatView, {
        props: {
          convId: 77,
          projId: 1,
          botId: 11,
          onBack: vi.fn(),
          onOpenBotSpace: vi.fn(),
          onOpenPreviewUrl: vi.fn(),
          onOpenVoiceSheet: vi.fn(),
        },
      });
      await tick();

      const compactList = screen.getByTestId('phone-chat-messages');
      Object.defineProperty(compactList, 'clientHeight', { configurable: true, value: 600 });
      Object.defineProperty(compactList, 'scrollHeight', { configurable: true, value: 4000 });
      compactList.getBoundingClientRect = () =>
        ({ top: 0, bottom: 600, left: 0, right: 390, width: 390, height: 600, x: 0, y: 0, toJSON: () => ({}) }) as DOMRect;

      // Scroll up via authentic upward wheel + scroll so CompactChatView enters reading mode on non-tail msg:8
      // (strictly outside tail-25 pinned window msg:16..msg:40!)
      await fireEvent.wheel(compactList, { deltaY: -240 });
      compactList.scrollTop = 640;
      const rows = Array.from(compactList.querySelectorAll<HTMLElement>('[data-msg-key]'));
      for (const r of rows) {
        const key = r.getAttribute('data-msg-key');
        const idNum = key ? Number(key.replace('msg:', '')) : 0;
        const top = idNum === 8 ? 90 : idNum < 8 ? -200 : 240;
        r.getBoundingClientRect = () =>
          ({ top, bottom: top + 80, left: 0, right: 390, width: 390, height: 80, x: 0, y: top, toJSON: () => ({}) }) as DOMRect;
      }
      await fireEvent.scroll(compactList);
      await tick();

      expect(compactList.getAttribute('data-pinned')).toBe('false');
      // Wait for BF-1060#1 scroll-settle (180ms) to persist reading anchor without hot-scroll localStorage thrash
      await waitFor(() => {
        const saved = readingAnchorStore.getReadingAnchor(77);
        expect(saved?.mode).toBe('reading');
        expect(saved?.anchorMsgId).toBe(8);
        expect(saved?.anchorMsgKey).toBe('msg:8');
      });

      // Unmount CompactChatView (390x844 -> 844x390 rotation) without manual store overrides
      compactMount.unmount();

      // 2. Mount Wide ChatPane (simulating 844x390 landscape)
      const wideMount = render(ChatPane, {
        props: { projId: 1, convId: 77, paneVisible: true },
      });
      await tick();
      await tick();

      const wideList = wideMount.container.querySelector<HTMLElement>('.bf-virtual-list');
      expect(wideList).toBeTruthy();
      expect(wideList?.getAttribute('data-pinned')).toBe('false');
      // msg:8 is outside tail-25 window -> only present in DOM if VirtualMessageList honored saved reading anchor!
      expect(wideMount.container.querySelector('[data-msg-key="msg:8"]')).toBeTruthy();

      // Verify anchor survives Wide unmount -> Compact remount (844x390 -> 390x844)
      wideMount.unmount();
      const savedAfterWide = readingAnchorStore.getReadingAnchor(77);
      expect(savedAfterWide?.mode).toBe('reading');
      expect(savedAfterWide?.anchorMsgKey).toBe('msg:8');

      const compactReturn = render(CompactChatView, {
        props: {
          convId: 77,
          projId: 1,
          botId: 11,
          onBack: vi.fn(),
          onOpenBotSpace: vi.fn(),
          onOpenPreviewUrl: vi.fn(),
          onOpenVoiceSheet: vi.fn(),
        },
      });
      await tick();
      await tick();

      const returnList = screen.getByTestId('phone-chat-messages');
      expect(returnList.getAttribute('data-pinned')).toBe('false');
      expect(compactReturn.container.querySelector('[data-msg-key="msg:8"]')).toBeTruthy();
    });

    it('keeps QUEUED messages addressable without timeline double-render across CompactChatView -> Wide ChatPane rotation (BF-918)', async () => {
      seedWorkspaceAndConv(78, 3);
      chatStore.messagesByConv = {
        78: [
          ...makeSeededMessages(78, 3),
          {
            id: 62,
            convId: 78,
            convSeq: 4,
            senderRole: 'user',
            senderName: '我',
            content: 'Queued row remains addressable by data-msg-id across shell rotation',
            status: 'QUEUED',
            queueState: 'QUEUED',
            msgStatus: 'done',
            createdAtMs: 1_760_000_010_000,
          },
        ],
      };
      chatStore.queuedByConv = {
        78: [chatStore.messagesByConv[78]![3]!],
      };

      const compact = render(CompactChatView, {
        props: {
          convId: 78,
          projId: 1,
          botId: 11,
          onBack: vi.fn(),
          onOpenBotSpace: vi.fn(),
          onOpenPreviewUrl: vi.fn(),
          onOpenVoiceSheet: vi.fn(),
        },
      });
      await tick();
      // BF-918: CompactChatView converges onto buildCombinedConvMessages (0 duplicate QUEUED row in timeline);
      // queued row 62 is addressable in the composer queued strip by id.
      expect(screen.getByTestId('phone-queued-expand-62').textContent).toContain('Queued row remains addressable');
      compact.unmount();

      const wide = render(ChatPane, {
        props: { projId: 1, convId: 78, paneVisible: true },
      });
      await tick();
      expect(wide.container.querySelector('[data-msg-id="62"]')).toBeTruthy();
    });
  });
});
