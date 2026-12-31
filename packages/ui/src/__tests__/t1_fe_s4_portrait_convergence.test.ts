import fs from 'node:fs';
import path from 'node:path';
import { cleanup, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import { formatBytes } from '../lib/format';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import {
  createTransientVoiceHintTimer,
  VoiceSessionController,
} from '../components/chat';
import { pushRouter, TOPICS } from '../rpc/push_router';
import {
  executeLightboxSaveOriginal,
  nextLightboxZoomStep,
  releaseVideoElement,
} from '../components/common';
import CompactDevicesTab from '../shells/compact/CompactDevicesTab.svelte';
import CompactMasterStage from '../shells/compact/CompactMasterStage.svelte';
import CompactShell from '../shells/compact/CompactShell.svelte';
import { DEFAULT_PHONE_METRICS, formatFileSizeShort } from '../shells/compact/compact_types';
import { mockRpcTransport, resetTestHarness } from './test_harness';

describe('T1-FE-S4 (T1-TC-18..22): Portrait Single-Source Convergence', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    vi.restoreAllMocks();
  });

  afterEach(() => {
    cleanup();
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('T1-TC-19: deletes CompactApprovalsTab.svelte and mounts single-source ApprovalsCenterPane(portraitMode=true)', async () => {
    const retiredPath = path.resolve(__dirname, '../shells/compact/CompactApprovalsTab.svelte');
    expect(fs.existsSync(retiredPath)).toBe(false);

    const view = render(CompactShell, {
      props: { metrics: DEFAULT_PHONE_METRICS, initialTab: 'approvals' },
    });
    await tick();
    const pane = screen.getByTestId('approvals-center-pane');
    expect(pane.classList.contains('is-portrait')).toBe(true);
    expect(pane.parentElement?.classList.contains('ph-stage')).toBe(true);
    view.unmount();
  });

  it('T1-TC-18: CompactShell switches to devices tab and exits fullscreen chat on botflow:portrait-select-tab event', async () => {
    routerStore.activePane = 'chat';
    routerStore.convId = 77;
    const view = render(CompactShell, {
      props: { metrics: DEFAULT_PHONE_METRICS, initialTab: 'master' },
    });
    await tick();

    window.dispatchEvent(new CustomEvent('botflow:portrait-select-tab', { detail: { tab: 'devices' } }));
    await tick();

    expect(routerStore.activePane).toBe('home');
    expect(screen.getByTestId('phone-devices-tab')).toBeTruthy();
    view.unmount();
  });

  it('T1-TC-20: 0-bound host shows exact 0 Bots (never workspace total), today=0 usage shows exact 0, and byte formatter is unified', () => {
    expect(formatFileSizeShort).toBe(formatBytes);

    workspaceStore.projects = [
      {
        id: 1, projUid: 'p1', name: 'BotFlow_C', description: '', workspacePath: '/tmp/bf',
        archived: false, managerBotId: 10, stages: [], homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [
      {
        id: 10, botUid: 'b10', projId: 1, groupId: 1, name: 'Director', role: 'director', vendor: 'agy',
        model: 'gemini-4-neon-high', reasoningTier: 'high', permMode: 'default', isManager: true,
        orgRole: 'worker', hidden: false, pinned: false, sortOrder: 0, bindEpoch: 1,
        handoffSummary: '', extraDirs: [], execDeviceId: 'dev-mac',
      },
      {
        id: 11, botUid: 'b11', projId: 1, groupId: 1, name: 'Worker', role: 'worker', vendor: 'agy',
        model: 'gemini-4-neon-high', reasoningTier: 'high', permMode: 'default', isManager: false,
        orgRole: 'worker', hidden: false, pinned: false, sortOrder: 1, bindEpoch: 1,
        handoffSummary: '', extraDirs: [], execDeviceId: 'dev-mac',
      },
    ];
    clusterStore.status = { ...clusterStore.status, primaryDeviceId: 'dev-mac' };
    clusterStore.nodes = [
      {
        deviceId: 'dev-mac', name: 'MacMini', osLabel: 'macos', deviceFormFactor: 'desktop',
        roleTier: ROLE_TIER.WORKSTATION, online: true, rttMs: 2, isLocal: false, isPrimary: true,
        remoteControlAllowed: true, canRunBot: true, addrLan: '192.168.50.3', harnessCaps: {},
      },
      {
        deviceId: 'dev-idle-win', name: 'IdleWin', osLabel: 'windows', deviceFormFactor: 'desktop',
        roleTier: ROLE_TIER.WORKSTATION, online: true, rttMs: 4, isLocal: false, isPrimary: false,
        remoteControlAllowed: true, canRunBot: true, addrLan: '192.168.50.9', harnessCaps: {},
      },
    ];

    const devView = render(CompactDevicesTab, {
      props: { onOpenRemoteDesk: vi.fn(), onOpenPairEnroll: vi.fn() },
    });
    expect(screen.getByTestId('phone-device-bots-dev-mac').textContent).toContain('2');
    expect(screen.getByTestId('phone-device-bots-dev-idle-win').textContent).toContain('0');
    expect(screen.getByTestId('phone-device-bots-dev-idle-win').textContent).not.toContain('2');
    devView.unmount();

    // Today usage = 0 even when historical records have 950,000 tokens
    acctUsageStore.usageRecords = [
      {
        date: '2020-01-01',
        vendor: 'agy',
        model: 'gemini',
        inputTokens: 500_000,
        outputTokens: 450_000,
        costUsd: 1.5,
      } as unknown as (typeof acctUsageStore.usageRecords)[number],
    ];
    const masterView = render(CompactMasterStage, {
      props: { activeProjId: 1, onSelectProject: vi.fn(), onOpenChat: vi.fn(), onOpenBotSpace: vi.fn() },
    });
    const summaryText = screen.getByTestId('phone-master-summary').textContent ?? '';
    expect(summaryText).toContain('今日 0');
    expect(summaryText).not.toContain('950K');
    masterView.unmount();
  });

  it('T1-TC-21: lightbox_media_ops & voice_session_controller converge video teardown, save ops, ordered ASR & 3.5s hint timer', async () => {
    // Video teardown clears src & calls load()
    const video = document.createElement('video');
    video.setAttribute('src', 'http://127.0.0.1/file/v1');
    const pauseSpy = vi.spyOn(video, 'pause').mockImplementation(() => undefined);
    const loadSpy = vi.spyOn(video, 'load').mockImplementation(() => undefined);
    releaseVideoElement(video);
    expect(pauseSpy).toHaveBeenCalledTimes(1);
    expect(loadSpy).toHaveBeenCalledTimes(1);
    expect(video.hasAttribute('src')).toBe(false);

    expect(nextLightboxZoomStep(1, [1, 1.5, 2, 3])).toBe(1.5);
    const missingSave = await executeLightboxSaveOriginal({
      tokenUrl: '',
      fileName: 'photo.png',
      canOpenLocalExternal: false,
      isVideo: false,
      isEn: true,
    });
    expect(missingSave.ok).toBe(false);
    expect(missingSave.errorText).toContain('unavailable');

    // Shared ordered voice session controller (BF-867: 5724 + TOPIC_VOICE=15)
    pushRouter.resetSeqs();
    mockRpcTransport(async (req) => {
      if (req.method === 'voice.session.start') {
        return { ok: true, result: { ok: true, session_id: 101, mode: 'desktop_mic', state: 'rec', effective_device: 'Mic' } };
      }
      return { ok: true, result: { ok: true, session_id: 101, state: 'idle' } };
    });
    const delivered: string[] = [];
    const ctrl = new VoiceSessionController({ onDeliver: (_cid, txt) => delivered.push(txt) });
    await ctrl.start({ convId: 9 });
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      seq: 1,
      payload: { session_id: 101, conv_id: 9, state: 'idle', level: 0, speech_active: false, seg_seq: 1, preview_text: '', final_text: 'hello world', warn_code: 0, err_code: 0, err_msg: '' },
    });
    expect(delivered).toEqual(['hello world']);
    ctrl.destroy();

    // BF-913 3.5s transient hint timer
    vi.useFakeTimers();
    const expired = vi.fn();
    const timer = createTransientVoiceHintTimer(3500);
    timer.schedule(expired);
    vi.advanceTimersByTime(3499);
    expect(expired).not.toHaveBeenCalled();
    vi.advanceTimersByTime(1);
    expect(expired).toHaveBeenCalledTimes(1);
  });
});
