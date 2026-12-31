<script lang="ts">
  import type { VendorId } from '@botflow/core/protocol';
  import { BotAvatar } from '../common';
  import type { PlushLook } from '../common';
  import { parsePlushStyleJson } from './bot_modal_actions';

  interface Props {
    look: PlushLook;
    name: string;
    vendor: VendorId;
    onLookChange: (next: PlushLook) => void;
    onError: (msg: string | null) => void;
  }

  let { look, name, vendor, onLookChange, onError }: Props = $props();
  let styleFileEl: HTMLInputElement | undefined = $state();

  async function handleImportStyle(ev: Event): Promise<void> {
    const input = ev.currentTarget as HTMLInputElement;
    const file = input.files?.[0];
    input.value = '';
    if (!file) return;
    const res = parsePlushStyleJson(await file.text(), look);
    if (res.ok) {
      onLookChange(res.look);
      onError(null);
    } else {
      onError(res.error);
    }
  }
</script>

<div class="bf-bm-preview">
  <BotAvatar {look} name={name || 'Bot'} {vendor} size={112} showStatus={false} animated={false} />
  <p class="bf-bm-hint">本体、眼睛、眼镜和装饰可在造型面板中调整。</p>
  <input
    bind:this={styleFileEl}
    type="file"
    accept=".json,application/json"
    class="bf-bm-hidden"
    data-testid="bot-import-style-input"
    onchange={(ev) => void handleImportStyle(ev)}
  />
  <button
    type="button"
    class="bf-bm-import-btn"
    data-testid="bot-import-style-btn"
    onclick={() => styleFileEl?.click()}
  >
    导入造型 JSON
  </button>
</div>
