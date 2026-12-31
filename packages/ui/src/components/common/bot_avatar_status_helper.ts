/** Presence-to-badge resolution and plush rig paint helpers for BotAvatar.svelte. */
import { resolveEffectiveHarnessDiagForBot } from '../../lib/bot_status';
import { presenceStore } from '../../bindings/presence.svelte';
import { resolveBotAvatarStatus, resolveBotLiveStatus, type BotAvatarStatus, type BotStatusDisplay } from './bot_poke_lines';
import { getPlushDataUrlSync, readPlushDataUrl, resolvePlushBakeCssPx, setPlushIdlePrebakeHandler, writePlushDataUrl } from './plush_avatar_cache';
import { bakePlushLayers, bakePlushStaticDataUrl, getCachedPlushLayers, type PlushRigLayers } from './plush_compositor';
import { getCachedPlushStaticDataUrl, getPlushStaticDataUrl } from './plush_motion';
import { plushLookKey, type PlushLook } from './plush_presets';

export interface BotAvatarStatusInput {
  showStatus: boolean;
  badge?: BotAvatarStatus | null;
  status?: BotAvatarStatus | null;
  numBotId: number;
  resolvedVendor?: string;
  execDeviceId?: string;
  effectivePaused: boolean;
}

export function resolveBotAvatarStatusInfo(input: BotAvatarStatusInput): BotStatusDisplay | null {
  if (!input.showStatus) return null;
  const explicit = input.badge !== undefined ? input.badge : input.status !== undefined ? input.status : undefined;
  if (explicit === null) return null;
  const pEntry = input.numBotId > 0 ? presenceStore.get(input.numBotId) : null;
  const effHarness = resolveEffectiveHarnessDiagForBot(input.resolvedVendor, input.execDeviceId);
  const rawState = pEntry ? pEntry.state : 'IDLE';
  const baseState = rawState === 'IDLE' && effHarness.remoteOffline ? 'OFFLINE' : rawState;
  const base = input.numBotId > 0 || input.resolvedVendor
    ? resolveBotAvatarStatus(baseState, input.effectivePaused, effHarness.diag, effHarness.hasProbed, pEntry ? { waitKind: pEntry.waitKind, errorSummary: pEntry.errorSummary } : undefined)
    : null;
  if (explicit !== undefined) {
    if ((explicit === 'idle' || explicit === 'online') && input.resolvedVendor && (effHarness.remoteOffline || !effHarness.diag || !effHarness.diag.ready)) return base;
    const live = resolveBotLiveStatus(input.numBotId || undefined, explicit);
    return live ? { status: live, title: base && base.status === live ? base.title : live } : null;
  }
  if (!base) return null;
  const live = resolveBotLiveStatus(input.numBotId || undefined, base.status);
  return live ? { status: live, title: base.title } : null;
}

export function loadStaticPlushImage(
  curLook: PlushLook,
  lookKey: string,
  curSize: number,
  onReady: (url: string, persist: boolean) => void,
  onClearBeforeAsync: () => void,
): (() => void) | undefined {
  const bakeCssPx = resolvePlushBakeCssPx(curSize);
  const hit = getPlushDataUrlSync(lookKey, curSize) ?? getCachedPlushStaticDataUrl(lookKey, bakeCssPx, 2);
  if (hit) {
    onReady(hit, false);
    return undefined;
  }
  const cachedRig = getCachedPlushLayers(curLook);
  const baked = cachedRig ? getPlushStaticDataUrl(lookKey, cachedRig.combined, bakeCssPx, 2) : null;
  if (baked) {
    onReady(baked, true);
    return undefined;
  }
  let alive = true;
  onClearBeforeAsync();
  void readPlushDataUrl(lookKey, curSize)
    .then((idbUrl) => idbUrl ?? bakePlushStaticDataUrl(curLook, bakeCssPx, 2))
    .then((url) => {
      if (alive && url) {
        onReady(url, true);
        void writePlushDataUrl(lookKey, curSize, url);
      }
    });
  return () => { alive = false; };
}

export function loadLivePlushRig(
  curLook: PlushLook,
  onReady: (rig: PlushRigLayers) => void,
  onClearBeforeAsync: () => void,
): (() => void) | undefined {
  const cached = getCachedPlushLayers(curLook);
  if (cached) {
    onReady(cached);
    return undefined;
  }
  let alive = true;
  onClearBeforeAsync();
  void bakePlushLayers(curLook).then((rig) => { if (alive && rig) onReady(rig); });
  return () => { alive = false; };
}

setPlushIdlePrebakeHandler((look) => {
  const key = plushLookKey(look);
  void bakePlushStaticDataUrl(look, resolvePlushBakeCssPx(36), 2).then((url) => {
    if (url) void writePlushDataUrl(key, 36, url);
  });
});
