import { describe, expect, it } from 'vitest';
import {
  buildAtomicHandBackReq,
  createIdleMobileTakeoverState,
  isTakeoverTodoKind,
  reduceMobileTakeoverState,
} from '../../state/remote';
import { BF_AFAR_VIEWER_UNAVAILABLE } from '../../transport';
import { deriveMobileTakeoverHudVm } from '../mobile_takeover_vm';

describe('BF-823 W1-Core: mobile_takeover_vm Production Audit (0 CUA Canvas, Afar mini<->full, 5657 Preserved)', () => {
  it('transitions cleanly across mini_centered <-> fullscreen keeping identical afarSessionId with zero CUA canvas path', () => {
    let st = createIdleMobileTakeoverState();
    expect(st.transport).toBe('idle');
    expect(st.presentation).toBe('mini_centered');
    expect(st.viewProfile).toBe('mini');
    expect(st.clipboardSync).toBe(false);

    st = reduceMobileTakeoverState(st, {
      type: 'start_afar_standalone',
      targetDeviceId: 'mac-mini-01',
      hostDeviceName: 'Mac Mini',
    });
    expect(st.transport).toBe('escalating_afar');
    expect(st.presentation).toBe('mini_centered');

    st = reduceMobileTakeoverState(st, {
      type: 'afar_opened',
      sessionId: 'af6_live_99',
      inputMode: 'shared_yield',
      presentation: 'mini_centered',
      viewProfile: 'mini',
      clipboardSync: false,
      transportMode: 'direct_udp',
    });
    const miniVm = deriveMobileTakeoverHudVm(st, { allowDesktopTakeover: true });
    expect(miniVm.active).toBe(true);
    expect(miniVm.isAfarMode).toBe(true);
    expect(miniVm.isCdpMode).toBe(false);
    expect(miniVm.isMiniCentered).toBe(true);
    expect(miniVm.isFullscreen).toBe(false);
    expect(miniVm.canTogglePresentation).toBe(true);
    expect(miniVm.viewProfile).toBe('mini');
    expect(miniVm.showAtomicHandBack).toBe(false);

    // Expand to 1:1 fullscreen keeping identical afarSessionId
    st = reduceMobileTakeoverState(st, { type: 'set_presentation', presentation: 'fullscreen' });
    st = reduceMobileTakeoverState(st, { type: 'clipboard_sync_updated', clipboardSync: true });
    expect(st.afarSessionId).toBe('af6_live_99');
    const fullVm = deriveMobileTakeoverHudVm(st, { allowDesktopTakeover: true });
    expect(fullVm.isFullscreen).toBe(true);
    expect(fullVm.isMiniCentered).toBe(false);
    expect(fullVm.viewProfile).toBe('full');
    expect(fullVm.clipboardSync).toBe(true);
    expect(fullVm.canTogglePresentation).toBe(true);

    // Shrink back to centered mini-window without dropping session
    st = reduceMobileTakeoverState(st, { type: 'set_presentation', presentation: 'mini_centered' });
    expect(st.afarSessionId).toBe('af6_live_99');
    expect(st.viewProfile).toBe('mini');
  });

  it('fails closed on BF_AFAR_VIEWER_UNAVAILABLE with explicit danger banner and zero CUA canvas fallback', () => {
    let st = reduceMobileTakeoverState(createIdleMobileTakeoverState(), {
      type: 'start_afar_standalone',
      targetDeviceId: 'linux-box-01',
      hostDeviceName: 'Linux Dev',
    });
    st = reduceMobileTakeoverState(st, { type: 'viewer_unavailable', reason: 'missing_afar_viewer' });
    expect(st.transport).toBe('idle');
    expect(st.afarSessionId).toBeNull();
    expect(st.errorCode).toBe(BF_AFAR_VIEWER_UNAVAILABLE);

    const vm = deriveMobileTakeoverHudVm(st, { allowDesktopTakeover: true });
    expect(vm.active).toBe(true);
    expect(vm.isViewerUnavailable).toBe(true);
    expect(vm.isAfarMode).toBe(false);
    expect(vm.isCdpMode).toBe(false);
    expect(vm.canTogglePresentation).toBe(false);
    expect(vm.banner.visible).toBe(true);
    expect(vm.banner.tone).toBe('danger');
    expect(vm.banner.canReconnect).toBe(false);
    expect(vm.banner.textEn).toContain('afar-viewer');
  });

  it('explicitly preserves BF-666 Track B 5657 isolated-browser CAPTCHA hand-back across CDP & Afar escalation', () => {
    expect(isTakeoverTodoKind('takeover')).toBe(true);
    expect(isTakeoverTodoKind('browser_takeover')).toBe(true);

    let st = reduceMobileTakeoverState(createIdleMobileTakeoverState(), {
      type: 'start_cdp',
      projId: 42,
      tabId: 'tab_captcha_1',
      todoId: 'td_captcha_9',
      peerId: 'mac-mini-01',
      hostDeviceName: 'Mac Mini',
      reason: 'captcha',
    });
    const cdpVm = deriveMobileTakeoverHudVm(st, { allowDesktopTakeover: true });
    expect(cdpVm.isCdpMode).toBe(true);
    expect(cdpVm.canEscalateToAfar).toBe(true);
    expect(cdpVm.showAtomicHandBack).toBe(true);
    expect(cdpVm.showBrowserCaptchaHandBack).toBe(true);

    const handBackReq = buildAtomicHandBackReq({
      projId: st.projId,
      tabId: st.tabId,
      todoId: st.todoId,
      note: 'captcha_solved',
    });
    expect(handBackReq).toEqual({
      proj_id: 42,
      tab_id: 'tab_captcha_1',
      todo_id: 'td_captcha_9',
      action: 'hand_back',
      note: 'captcha_solved',
      origin: 'mobile_takeover_hud',
      is_human: true,
    });

    st = reduceMobileTakeoverState(st, { type: 'afar_opened', sessionId: 'af6_cap_1', inputMode: 'human_exclusive' });
    const afarVm = deriveMobileTakeoverHudVm(st, { allowDesktopTakeover: true });
    expect(afarVm.isAfarMode).toBe(true);
    expect(afarVm.showBrowserCaptchaHandBack).toBe(true);
  });
});
