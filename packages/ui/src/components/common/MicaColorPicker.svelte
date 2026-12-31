<script lang="ts">
  import { untrack } from 'svelte';
  import './mica_color_picker.css';
  import { isEn } from '../../lib/i18n/index.svelte';
  import {
    DEFAULT_PICKER_HEX,
    drawHueBar,
    drawSvPad,
    hexToHsv,
    hsvToHex,
    normalizeHex,
  } from './color_hsv';
  import { attachPopoverDismiss } from './popover_dismiss';

  interface Props {
    value: string;
    label?: string;
    showHex?: boolean;
    testId?: string;
    onChange: (hex: string) => void;
  }

  let { value, label, showHex = false, testId, onChange }: Props = $props();

  let open = $state(false);
  let wrapEl: HTMLDivElement | undefined = $state();
  let hsv = $state(hexToHsv(DEFAULT_PICKER_HEX));
  let hexDraft = $state(DEFAULT_PICKER_HEX);
  let svCanvas = $state<HTMLCanvasElement | null>(null);
  let hueCanvas = $state<HTMLCanvasElement | null>(null);
  let dragging = $state<'sv' | 'hue' | null>(null);

  $effect(() => {
    if (!open) return;
    return attachPopoverDismiss({
      id: 'mica-color-picker',
      getInsideElements: () => [wrapEl],
      onClose: () => (open = false),
      shouldIgnore: () => dragging !== null,
    });
  });

  $effect(() => {
    const norm = normalizeHex(value);
    if (norm && !dragging) {
      untrack(() => { hsv = hexToHsv(norm); });
      untrack(() => { hexDraft = norm; });
    }
  });

  $effect(() => {
    if (open && svCanvas) drawSvPad(svCanvas, hsv.h);
  });

  $effect(() => {
    if (open && hueCanvas) drawHueBar(hueCanvas);
  });

  function emitColor(h: number, s: number, v: number): void {
    hsv = { h, s, v };
    const next = hsvToHex(h, s, v);
    hexDraft = next;
    onChange(next);
  }

  function pickSv(ev: PointerEvent): void {
    if (!svCanvas) return;
    const rect = svCanvas.getBoundingClientRect();
    const s = Math.max(0, Math.min(1, (ev.clientX - rect.left) / rect.width));
    const v = Math.max(0, Math.min(1, 1 - (ev.clientY - rect.top) / rect.height));
    emitColor(hsv.h, s, v);
  }

  function pickHue(ev: PointerEvent): void {
    if (!hueCanvas) return;
    const rect = hueCanvas.getBoundingClientRect();
    const ratio = Math.max(0, Math.min(1, (ev.clientX - rect.left) / rect.width));
    emitColor(Math.round(ratio * 359), hsv.s, hsv.v);
  }

  function handleHexInput(ev: Event): void {
    const raw = (ev.currentTarget as HTMLInputElement).value;
    hexDraft = raw;
    const norm = normalizeHex(raw);
    if (norm) {
      hsv = hexToHsv(norm);
      onChange(norm);
    }
  }
</script>

<svelte:window
  onpointermove={(e) => {
    if (dragging === 'sv') pickSv(e);
    else if (dragging === 'hue') pickHue(e);
  }}
  onpointerup={() => (dragging = null)}
/>

<div class="bf-mcp-wrap" bind:this={wrapEl}>
  <button
    type="button"
    class="bf-mcp-trigger"
    class:is-open={open}
    data-testid={testId}
    aria-expanded={open}
    onclick={() => (open = !open)}
  >
    <span class="bf-mcp-dot" style:background-color={value}></span>
    <span>
      {label ?? (isEn() ? 'Custom' : '自定义')}{showHex ? ` ${value.toUpperCase()}` : ''}
    </span>
  </button>

  {#if open}
    <div
      class="bf-mcp-pop"
      role="dialog"
      aria-label={isEn() ? 'Color Picker' : '自定义调色盘'}
      data-testid="mica-color-popover"
    >
      <div
        class="bf-mcp-sv-wrap"
        role="slider"
        tabindex="0"
        aria-label={isEn() ? 'Saturation and brightness' : '饱和度与明度'}
        aria-valuemin={0}
        aria-valuemax={100}
        aria-valuenow={Math.round(hsv.s * 100)}
        onpointerdown={(e) => {
          dragging = 'sv';
          pickSv(e);
        }}
      >
        <canvas bind:this={svCanvas} width="220" height="124" class="bf-mcp-canvas"></canvas>
        <span
          class="bf-mcp-thumb"
          style:left="{hsv.s * 100}%"
          style:top="{(1 - hsv.v) * 100}%"
          style:background-color={value}
        ></span>
      </div>

      <div
        class="bf-mcp-hue-wrap"
        role="slider"
        tabindex="0"
        aria-label={isEn() ? 'Hue' : '色相'}
        aria-valuemin={0}
        aria-valuemax={359}
        aria-valuenow={hsv.h}
        onpointerdown={(e) => {
          dragging = 'hue';
          pickHue(e);
        }}
      >
        <canvas bind:this={hueCanvas} width="220" height="12" class="bf-mcp-canvas"></canvas>
        <span
          class="bf-mcp-hue-thumb"
          style:left="{(hsv.h / 360) * 100}%"
          style:background-color={hsvToHex(hsv.h, 1, 1)}
        ></span>
      </div>

      <div class="bf-mcp-foot">
        <span class="bf-mcp-preview" style:background-color={value}></span>
        <input
          type="text"
          class="bf-mcp-hex"
          maxlength="7"
          aria-label="HEX"
          value={hexDraft}
          oninput={handleHexInput}
        />
        <button type="button" class="bf-mcp-done" onclick={() => (open = false)}>
          {isEn() ? 'Done' : '确定'}
        </button>
      </div>
    </div>
  {/if}
</div>
