import { fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import UsageVisualCharts from '../components/settings/usage/UsageVisualCharts.svelte';

async function readSrc(relPathFromTestFile: string): Promise<string> {
  const fsId = 'node:fs';
  const fsMod = (await import(/* @vite-ignore */ fsId)) as {
    readFileSync: (p: URL, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync(new URL(relPathFromTestFile, import.meta.url), 'utf-8');
}

function todayIso(): string {
  const now = new Date();
  return `${now.getFullYear()}-${String(now.getMonth() + 1).padStart(2, '0')}-${String(now.getDate()).padStart(2, '0')}`;
}

describe('BF-735 (iPad usage chart tooltip dismiss) & BF-738 (Linux blank rail guards)', () => {
  afterEach(() => {
    vi.restoreAllMocks();
  });

  it('BF-735: touch tap opens daily tooltip, ignores synthetic WebKit hover/focus, and dismisses cleanly on outside pointerdown with 0 idle listeners', async () => {
    const addSpy = vi.spyOn(document, 'addEventListener');
    const removeSpy = vi.spyOn(document, 'removeEventListener');
    const day = todayIso();

    const outside = document.createElement('div');
    outside.setAttribute('data-testid', 'outside-usage-area');
    document.body.appendChild(outside);

    const view = render(UsageVisualCharts, {
      range: '7d',
      turns: [],
      byVendor: [],
      dailyBuckets: [
        {
          date: day,
          turns: 12,
          inputTokens: 1000,
          outputTokens: 500,
          cacheReadTokens: 2500,
          cacheCreationTokens: 0,
          reasoningTokens: 0,
          costUsd: 0.12,
        },
      ],
    });
    await tick();

    // Zero idle document capture pointerdown listener when tooltip is closed
    expect(addSpy.mock.calls.filter(([t, , cap]) => t === 'pointerdown' && cap === true)).toHaveLength(0);

    const barBtn = screen.getByTestId(`usage-bar-${day}`);
    // Simulate iPadOS WebKit touch tap sequence: pointerenter(touch) -> pointerdown(touch) -> focus -> mouseenter -> click
    await fireEvent.pointerEnter(barBtn, { pointerType: 'touch' });
    await fireEvent.pointerDown(barBtn, { pointerType: 'touch' });
    await fireEvent.focus(barBtn);
    await fireEvent.mouseEnter(barBtn);
    await tick();
    // Synthetic touch hover/focus alone MUST NOT stick tooltip open
    expect(screen.queryByTestId('usage-bar-tooltip')).toBeNull();

    await fireEvent.click(barBtn);
    await tick();
    expect(screen.getByTestId('usage-bar-tooltip')).toBeTruthy();
    expect(barBtn.getAttribute('aria-pressed')).toBe('true');
    expect(addSpy.mock.calls.filter(([t, , cap]) => t === 'pointerdown' && cap === true)).toHaveLength(1);

    // Tapping outside .bf-chart-stage immediately dismisses tooltip & removes document listener
    await fireEvent.pointerDown(outside, { pointerType: 'touch' });
    await tick();
    expect(screen.queryByTestId('usage-bar-tooltip')).toBeNull();
    expect(barBtn.getAttribute('aria-pressed')).toBe('false');
    expect(removeSpy.mock.calls.filter(([t, , cap]) => t === 'pointerdown' && cap === true)).toHaveLength(1);

    view.unmount();
    outside.remove();
  });

  it('BF-735: same-bar touch tap toggles off BOTH selected & hover states on daily and hourly charts', async () => {
    const day = todayIso();
    const nowMs = new Date(`${day}T09:15:00`).getTime();
    const view = render(UsageVisualCharts, {
      range: '1d',
      turns: [
        {
          turn_id: 1,
          proj_id: 1,
          bot_id: 1,
          created_ms: nowMs,
          vendor: 'agy',
          model: 'gemini-4',
          input_tokens: 400,
          output_tokens: 200,
          cache_read_tokens: 800,
          cache_creation_tokens: 0,
          reasoning_tokens: 0,
          cost_usd: 0.01,
        },
      ],
      byVendor: [],
      dailyBuckets: [
        {
          date: day,
          turns: 1,
          inputTokens: 400,
          outputTokens: 200,
          cacheReadTokens: 800,
          cacheCreationTokens: 0,
          reasoningTokens: 0,
          costUsd: 0.01,
        },
      ],
    });
    await tick();

    // Daily bar: tap open -> tap same bar closes completely (even if mouseenter fired)
    const dailyBtn = screen.getByTestId(`usage-bar-${day}`);
    await fireEvent.pointerDown(dailyBtn, { pointerType: 'touch' });
    await fireEvent.click(dailyBtn);
    await tick();
    expect(screen.getByTestId('usage-bar-tooltip')).toBeTruthy();

    await fireEvent.pointerDown(dailyBtn, { pointerType: 'touch' });
    await fireEvent.click(dailyBtn);
    await tick();
    expect(screen.queryByTestId('usage-bar-tooltip')).toBeNull();

    // Hourly bar: tap open -> tap same bar closes completely
    const hourBtn = screen.getByTestId('usage-hour-bar-09');
    await fireEvent.pointerDown(hourBtn, { pointerType: 'touch' });
    await fireEvent.focus(hourBtn);
    await fireEvent.click(hourBtn);
    await tick();
    expect(screen.getByTestId('usage-bar-tooltip')).toBeTruthy();
    expect(hourBtn.getAttribute('aria-pressed')).toBe('true');

    await fireEvent.pointerDown(hourBtn, { pointerType: 'touch' });
    await fireEvent.click(hourBtn);
    await tick();
    expect(screen.queryByTestId('usage-bar-tooltip')).toBeNull();
    expect(hourBtn.getAttribute('aria-pressed')).toBe('false');

    view.unmount();
  });

  it('BF-735: desktop mouse hover & leave stay 100% intact', async () => {
    const day = todayIso();
    const view = render(UsageVisualCharts, {
      range: '7d',
      turns: [],
      byVendor: [],
      dailyBuckets: [
        {
          date: day,
          turns: 5,
          inputTokens: 500,
          outputTokens: 300,
          cacheReadTokens: 1000,
          cacheCreationTokens: 0,
          reasoningTokens: 0,
          costUsd: 0.05,
        },
      ],
    });
    await tick();

    const barBtn = screen.getByTestId(`usage-bar-${day}`);
    await fireEvent.pointerEnter(barBtn, { pointerType: 'mouse' });
    await tick();
    expect(screen.getByTestId('usage-bar-tooltip')).toBeTruthy();

    await fireEvent.pointerLeave(barBtn, { pointerType: 'mouse' });
    await tick();
    expect(screen.queryByTestId('usage-bar-tooltip')).toBeNull();

    view.unmount();
  });

  it('BF-738: activity-rail.css restricts brand portal clip-path to .is-switching so idle rail creates zero permanent clip layer', async () => {
    const railCss = await readSrc('../shells/wide/sidebar/activity_rail.css');
    expect(railCss).toContain('.bf-brand-stage.is-switching .bf-brand-clip');
    const bareClipMatch = railCss.match(/\.bf-brand-clip\s*\{[^}]*\}/);
    expect(bareClipMatch?.[0] ?? '').not.toContain('clip-path');
  });
});
