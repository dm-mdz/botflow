/**
 * Modals domain barrel exports: workspace creation/editing, group setup, pairing, and account dialogs.
 */
export { default as AccountAvatarEditorModal } from './AccountAvatarEditorModal.svelte';
export { default as AccountLoginModal } from './AccountLoginModal.svelte';
export { default as BotModal } from './BotModal.svelte';
export { default as ControlOnlyPairModal } from './ControlOnlyPairModal.svelte';
export { default as GroupModal } from './GroupModal.svelte';
export { default as ProjectCopyModal } from './ProjectCopyModal.svelte';
export { default as ProjectModal } from './ProjectModal.svelte';
export { default as ProjectStructureModal } from './ProjectStructureModal.svelte';
export { default as SecureStoreModal } from './SecureStoreModal.svelte';
export { parseManualPairCode, runNativeQrPairScan } from './control_only_pair_qr';
