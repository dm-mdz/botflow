import { mount } from 'svelte';
import { BF_ERRORS, RPC_LINK_IDS, SENSITIVE_LINK_IDS } from './gen/rpc.gen';
import { VENDORS, VENDORS_VERSION } from './gen/vendors.gen';
import { FRAME_FLAGS, WIRE_CURRENT_PROTO_VER } from './gen/wire.gen';
import { dismissBootSplash } from './lib/boot-splash';
import './view/tokens.css';
import './view/app.css';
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

const target = typeof document !== 'undefined' ? document.getElementById('app') : null;
if (target) {
  mount(App, { target });
  dismissBootSplash();
}
