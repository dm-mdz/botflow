<script lang="ts">
  import { resolveDeviceOsBrand, type DeviceIconInput, type OsBrandId } from '../../lib/device_icon';

  interface Props {
    brand?: OsBrandId;
    node?: DeviceIconInput | null;
    size?: number;
    class?: string;
    testId?: string;
  }

  let { brand, node = null, size = 14, class: className = '', testId }: Props = $props();
  const resolved = $derived<OsBrandId>(brand ?? resolveDeviceOsBrand(node));

  // Crisp offline-bundled CC0-1.0 / MIT OS brand mono glyphs (viewBox 0 0 24 24, 0 CDN, 0 <image>/<text>/<circle>).
  const OS_PATHS: Readonly<Record<OsBrandId, string>> = {
    apple:
      'M18.71 19.5c-.83 1.24-1.71 2.45-3.05 2.47-1.34.03-1.77-.79-3.29-.79-1.53 0-2 .77-3.27.82-1.31.05-2.3-1.32-3.14-2.53C4.25 17 2.94 12.45 4.7 9.39c.87-1.52 2.43-2.48 4.12-2.51 1.28-.02 2.5.87 3.29.87.78 0 2.26-1.07 3.81-.91.65.03 2.47.26 3.64 1.98-.09.06-2.17 1.28-2.15 3.81.03 3.02 2.65 4.03 2.68 4.04-.03.07-.42 1.44-1.38 2.83M15.96 6.33c.67-.81 1.12-1.94 1-3.08-.96.04-2.13.64-2.82 1.45-.61.71-1.15 1.86-1.01 2.97 1.08.08 2.17-.54 2.83-1.34z',
    windows:
      'M2 3.5l8.8-1.2v8.5H2V3.5zm9.9-1.35L22 1v9.8H11.9V2.15zM2 12.2h8.8v8.5L2 19.5v-7.3zm9.9 0H22V22l-10.1-1.35V12.2z',
    linux:
      'M12 2.2c-2.35 0-3.9 1.8-3.9 4.35 0 1.22.34 2.34.86 3.22-1.76 1.56-2.96 4.14-2.96 6.53 0 1.92.76 3.16 1.82 3.74-.46.32-.74.82-.58 1.32.22.72 1.34.84 2.52.54.82-.21 1.44-.56 2.24-.56s1.42.35 2.24.56c1.18.3 2.3.18 2.52-.54.16-.5-.12-1-.58-1.32 1.06-.58 1.82-1.82 1.82-3.74 0-2.39-1.2-4.97-2.96-6.53.52-.88.86-2 .86-3.22C15.9 4 14.35 2.2 12 2.2zm0 8.5c1.72 0 3.05 2.04 3.05 4.82 0 2.1-.98 3.28-3.05 3.28s-3.05-1.18-3.05-3.28c0-2.78 1.33-4.82 3.05-4.82zm-1.45-4.55a.75.75 0 100 1.5.75.75 0 000-1.5zm2.9 0a.75.75 0 100 1.5.75.75 0 000-1.5zM12 8.2c-.68 0-1.25.3-1.25.68 0 .37.57.74 1.25.74s1.25-.37 1.25-.74c0-.38-.57-.68-1.25-.68z',
    android:
      'M16.92 7.22l1.48-2.56a.55.55 0 10-.95-.55l-1.52 2.63a9.35 9.35 0 00-7.86 0L6.55 4.11a.55.55 0 10-.95.55l1.48 2.56A8.68 8.68 0 002.6 15h18.8a8.68 8.68 0 00-4.48-7.78zM8.2 12.1a1 1 0 110-2 1 1 0 010 2zm7.6 0a1 1 0 110-2 1 1 0 010 2zM3.2 16.5h17.6c.44 0 .8.36.8.8v1.2a1.5 1.5 0 01-1.5 1.5H3.9a1.5 1.5 0 01-1.5-1.5v-1.2c0-.44.36-.8.8-.8z',
    harmonyos:
      'M12 3a7.5 7.5 0 100 15 7.5 7.5 0 000-15zm0 2.6a4.9 4.9 0 110 9.8 4.9 4.9 0 010-9.8zM6 19.6h12a1 1 0 010 2H6a1 1 0 010-2z',
    generic:
      'M3 4.5h18A1.5 1.5 0 0122.5 6v10a1.5 1.5 0 01-1.5 1.5h-6.5v1.8h3a.9.9 0 010 1.8h-11a.9.9 0 010-1.8h3v-1.8H3A1.5 1.5 0 011.5 16V6A1.5 1.5 0 013 4.5zm.5 2v9h17v-9h-17z',
  };
</script>

<svg
  class="bf-os-logo bf-os-{resolved} {className}"
  width={size}
  height={size}
  viewBox="0 0 24 24"
  fill="none"
  aria-hidden="true"
  data-os-brand={resolved}
  data-testid={testId}
>
  <path d={OS_PATHS[resolved]} fill="currentColor" fill-rule="evenodd" clip-rule="evenodd" />
</svg>

<style>
  .bf-os-logo {
    display: inline-block;
    flex-shrink: 0;
    vertical-align: middle;
  }
  .bf-os-apple { color: var(--color-text-primary); }
  .bf-os-windows { color: var(--color-accent); }
  .bf-os-linux { color: var(--color-warning); }
  .bf-os-android { color: var(--color-success); }
  .bf-os-harmonyos { color: var(--voice-neon-sky); }
  .bf-os-generic { color: var(--color-text-secondary); }
</style>
