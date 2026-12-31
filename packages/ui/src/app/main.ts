import { mount } from 'svelte';
import { BF_ERRORS, RPC_LINK_IDS, SENSITIVE_LINK_IDS } from '@botflow/core/protocol';
import { VENDORS, VENDORS_VERSION } from '@botflow/core/protocol';
import { FRAME_FLAGS, WIRE_CURRENT_PROTO_VER } from '@botflow/core/protocol';
import { dismissBootSplash } from '../lib/boot_splash';
import { installUiClockDriver } from './ui_clock_driver';
import '../styles/tokens.css';
import '../styles/app.css';
import App from './App.svelte';

export const desktopUiBootstrap = {
  vendorsVersion: VENDORS_VERSION,
  vendorCount: VENDORS.length,
  protoVer: WIRE_CURRENT_PROTO_VER,
  sensitiveFlag: FRAME_FLAGS.DM_FRAME_F_SENSITIVE,
  switchExecDeviceLinkId: RPC_LINK_IDS['bot.exec_device.switch'],
  sensitiveRpcCount: SENSITIVE_LINK_IDS.size,
  staleEpochErr: BF_ERRORS.BF_CLUSTER_E_STALE_EPOCH,
} as const;

if (import.meta.env?.VITE_PREVIEW_ELECTRON_SHELL === '1' && typeof document !== 'undefined') {
  document.documentElement.dataset.desktop = 'electron';
  if (!document.documentElement.dataset.desktopMaterial) {
    document.documentElement.dataset.desktopMaterial = 'solid';
  }
}

if (typeof window !== 'undefined' && typeof document !== 'undefined') {
  installUiClockDriver({ autoStartMinuteClock: true });
}

const target = typeof document !== 'undefined' ? document.getElementById('app') : null;
if (target) {
  mount(App, { target });
  dismissBootSplash();
}
