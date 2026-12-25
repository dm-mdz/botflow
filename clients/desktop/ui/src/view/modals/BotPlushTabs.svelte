<script lang="ts">
  import './bot-plush.css';
  import BotAvatar from '../common/BotAvatar.svelte';
  import MicaColorPicker from '../common/MicaColorPicker.svelte';
  import type { PlushAccessoryId, PlushAccessorySlot, PlushLook } from '../common/plush-presets';
  import {
    getAccessoryColor,
    getWornAccessory,
    PLUSH_ACCESSORY_SWATCHES,
    PLUSH_BODY_COLORS,
    PLUSH_EYES,
    PLUSH_EYEWEAR,
    PLUSH_HEAD_ACCESSORIES,
    PLUSH_NECK_ACCESSORIES,
    PLUSH_SHAPES,
    PLUSH_TORSO_ACCESSORIES,
    setSlotAccessory,
    type PlushOption,
  } from '../common/plush-catalog';

  type PlushTabId = 'body' | 'eyes' | 'eyewear' | 'accessories';

  interface Props {
    look: PlushLook;
    onChange: (next: PlushLook) => void;
  }

  let { look, onChange }: Props = $props();
  let activeTab = $state<PlushTabId>('body');

  const TABS: readonly { id: PlushTabId; label: string }[] = [
    { id: 'body', label: '本体' },
    { id: 'eyes', label: '眼睛' },
    { id: 'eyewear', label: '眼镜' },
    { id: 'accessories', label: '装饰' },
  ];

  interface AccessoryZoneDef {
    slot: PlushAccessorySlot;
    title: string;
    colorTitle: string;
    options: readonly PlushOption<PlushAccessoryId | null>[];
  }

  const ACCESSORY_ZONES: readonly AccessoryZoneDef[] = [
    { slot: 'head', title: '头顶', colorTitle: '头顶配色', options: PLUSH_HEAD_ACCESSORIES },
    { slot: 'neck', title: '颈饰', colorTitle: '颈饰配色', options: PLUSH_NECK_ACCESSORIES },
    { slot: 'torso', title: '衣服', colorTitle: '衣服配色', options: PLUSH_TORSO_ACCESSORIES },
  ];

  function updateLook(patch: Partial<PlushLook>): void {
    onChange({ ...look, ...patch });
  }

  function setAccColor(accId: PlushAccessoryId, hex: string): void {
    onChange({
      ...look,
      accessoryColors: { ...look.accessoryColors, [accId]: hex.toUpperCase() },
    });
  }
</script>

<div class="bf-bm-right" data-testid="bot-plush-tabs">
  <div class="bf-pt-tabs" role="tablist" aria-label="3D 形象自定义">
    {#each TABS as t (t.id)}
      <button
        type="button"
        role="tab"
        class="bf-pt-tab"
        class:is-active={activeTab === t.id}
        aria-selected={activeTab === t.id}
        data-testid="plush-tab-{t.id}"
        onclick={() => (activeTab = t.id)}
      >
        {t.label}
      </button>
    {/each}
  </div>

  <div class="bf-pt-panel" role="tabpanel">
    {#if activeTab === 'body'}
      <section>
        <h4 class="bf-pt-sec-title">本体形状</h4>
        <div class="bf-pt-shape-grid">
          {#each PLUSH_SHAPES as sh (sh.id)}
            <button
              type="button"
              class="bf-pt-card"
              class:is-selected={look.shape === sh.id}
              data-testid="plush-shape-{sh.id}"
              onclick={() => updateLook({ shape: sh.id })}
            >
              <BotAvatar look={{ ...look, shape: sh.id }} size={34} showStatus={false} />
              <span>{sh.label}</span>
            </button>
          {/each}
        </div>
      </section>

      <section>
        <h4 class="bf-pt-sec-title">本体配色</h4>
        <div class="bf-pt-swatches">
          {#each PLUSH_BODY_COLORS as sw (sw.hex)}
            <button
              type="button"
              class="bf-pt-swatch"
              class:is-selected={look.color.toUpperCase() === sw.hex.toUpperCase()}
              style:background-color={sw.hex}
              title={sw.label}
              aria-label={sw.label}
              data-testid="plush-color-{sw.hex.slice(1)}"
              onclick={() => updateLook({ color: sw.hex })}
            ></button>
          {/each}
          <MicaColorPicker
            value={look.color}
            showHex={true}
            testId="plush-body-color-picker"
            onChange={(hex) => updateLook({ color: hex })}
          />
        </div>
      </section>
    {:else if activeTab === 'eyes'}
      <section>
        <h4 class="bf-pt-sec-title">眼睛样式</h4>
        <div class="bf-pt-opt-grid">
          {#each PLUSH_EYES as eye (eye.id)}
            <button
              type="button"
              class="bf-pt-card"
              class:is-selected={look.eyes === eye.id}
              data-testid="plush-eye-{eye.id}"
              onclick={() => updateLook({ eyes: eye.id })}
            >
              <BotAvatar look={{ ...look, eyes: eye.id }} size={44} showStatus={false} />
              <span>{eye.label}</span>
            </button>
          {/each}
        </div>
      </section>
    {:else if activeTab === 'eyewear'}
      <section>
        <h4 class="bf-pt-sec-title">眼镜配饰</h4>
        <div class="bf-pt-opt-grid-3">
          {#each PLUSH_EYEWEAR as ew (ew.id ?? 'none')}
            <button
              type="button"
              class="bf-pt-card"
              class:is-selected={(look.eyewear ?? null) === ew.id}
              data-testid="plush-eyewear-{ew.id ?? 'none'}"
              onclick={() => updateLook({ eyewear: ew.id })}
            >
              <BotAvatar look={{ ...look, eyewear: ew.id }} size={44} showStatus={false} />
              <span>{ew.label}</span>
            </button>
          {/each}
        </div>
      </section>
    {:else}
      {#each ACCESSORY_ZONES as zone (zone.slot)}
        {@const worn = getWornAccessory(look, zone.slot)}
        <section data-testid="plush-zone-{zone.slot}">
          <h4 class="bf-pt-sec-title">{zone.title}</h4>
          <div class="bf-pt-acc-pills">
            {#each zone.options as acc (acc.id ?? 'none')}
              <button
                type="button"
                class="bf-pt-pill"
                class:is-selected={worn === acc.id}
                data-testid="plush-{zone.slot}-{acc.id ?? 'none'}"
                onclick={() => onChange(setSlotAccessory(look, zone.slot, acc.id))}
              >
                {acc.label}
              </button>
            {/each}
          </div>
          {#if worn}
            <div class="bf-pt-sub-colors">
              <span class="bf-pt-sub-label">{zone.colorTitle}</span>
              <div class="bf-pt-swatches">
                {#each PLUSH_ACCESSORY_SWATCHES as sw (sw.hex)}
                  <button
                    type="button"
                    class="bf-pt-swatch"
                    class:is-selected={getAccessoryColor(look, worn).toUpperCase() ===
                      sw.hex.toUpperCase()}
                    style:background-color={sw.hex}
                    title={sw.label}
                    aria-label="{zone.title}颜色 {sw.label}"
                    data-testid="plush-{zone.slot}-color-{sw.hex.slice(1)}"
                    onclick={() => setAccColor(worn, sw.hex)}
                  ></button>
                {/each}
                <MicaColorPicker
                  value={getAccessoryColor(look, worn)}
                  testId="plush-{zone.slot}-color-picker"
                  onChange={(hex) => setAccColor(worn, hex)}
                />
              </div>
            </div>
          {/if}
        </section>
      {/each}
    {/if}
  </div>
</div>
