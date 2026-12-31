/**
 * @botflow/core L1 state aggregate barrel across all 10 vertical domains + shared.
 * Dependency boundary: L0 transport and protocol types only; zero L2/L3/UI/DOM imports.
 */
export * from './shared';
export * from './chat';
export * from './workspace';
export * from './cluster';
export * from './tasks';
export * from './approvals';
export * from './files';
export * from './vault';
export * from './voice';
export * from './remote';
export * from './settings';
