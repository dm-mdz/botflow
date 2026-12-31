/**
 * @botflow/core L2 pure viewmodels barrel: responsive shell routing, wide layout,
 * mobile 3-tier capability gating, dock, task board, takeover, vault VMs.
 * Dependency boundary: pure TypeScript only; zero DOM, RPC, host bridge, or Svelte runtime imports.
 */
import deviceProfilesJson from './device_profiles.json' with { type: 'json' };

export const DEVICE_PROFILES = deviceProfilesJson;
export * from './device_profiles_vm';
export * from './home_task_board_vm';
export * from './layout_responsive_vm';
export * from './wide_layout_vm';
export * from './mobile_capability_vm';
export * from './mobile_takeover_vm';
export * from './compact_dock_vm';
export * from './vault_auth_vm';
export * from './vault_grant_vm';
