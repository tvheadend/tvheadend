// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

import { describe, expect, it } from 'vitest'
import {
  buildTooltip,
  channelNumber,
  computeVisibleIndexRange,
  eventAriaLabel,
  eventOverlapsTimeRange,
} from '@/views/epg/epgGridShared'

describe('channelNumber', () => {
  it('renders an integer LCN', () => {
    expect(channelNumber({ uuid: 'a', number: 10 })).toBe('10')
  })

  it('renders an ATSC fractional LCN the server sends as a string', () => {
    /* Regression: fractional numbers arrive as a string, not a number,
     * and were previously dropped in the EPG channel column (#2190). */
    expect(channelNumber({ uuid: 'a', number: '10.1' })).toBe('10.1')
  })

  it('renders nothing for an absent or empty number', () => {
    expect(channelNumber({ uuid: 'a' })).toBe('')
    expect(channelNumber({ uuid: 'a', number: '' })).toBe('')
  })
})

describe('computeVisibleIndexRange', () => {
  it('returns first N items (plus overscan) at scrollPos 0', () => {
    /* clientExtent 600 / itemSize 50 = 12 fully-visible items.
     * lastVisible = ceil((0 + 600) / 50) = 12. With overscan 5:
     * start = max(0, 0 - 5) = 0, end = min(200, 12 + 5) = 17. */
    const r = computeVisibleIndexRange(0, 600, 50, 200, 5)
    expect(r.startIdx).toBe(0)
    expect(r.endIdx).toBe(17)
  })

  it('mid-scroll: shifts the window forward', () => {
    /* scrollPos 1000 / itemSize 50 → firstVisible = 20.
     * lastVisible = ceil((1000 + 600) / 50) = 32. With overscan 5:
     * start = 15, end = 37. */
    const r = computeVisibleIndexRange(1000, 600, 50, 200, 5)
    expect(r.startIdx).toBe(15)
    expect(r.endIdx).toBe(37)
  })

  it('end-of-list: clamps endIdx to totalItems', () => {
    /* 200 items × 50 px = 10 000 px total. scrollPos 9700,
     * extent 600 → lastVisible = ceil(10300 / 50) = 206. With
     * overscan 5: end candidate = 211, clamped to 200. */
    const r = computeVisibleIndexRange(9700, 600, 50, 200, 5)
    expect(r.startIdx).toBe(189) /* floor(9700 / 50) - 5 = 189 */
    expect(r.endIdx).toBe(200)
  })

  it('start clamp: never returns a negative startIdx', () => {
    /* scrollPos 50, clientExtent 600. firstVisible = 1.
     * Overscan 5 → start candidate = -4, clamped to 0. */
    const r = computeVisibleIndexRange(50, 600, 50, 200, 5)
    expect(r.startIdx).toBe(0)
  })

  it('itemSize that does not divide evenly into scrollPos', () => {
    /* itemSize 56 (Timeline default rowHeight). scrollPos 100.
     * firstVisible = floor(100 / 56) = 1.
     * lastVisible = ceil((100 + 600) / 56) = 13. With overscan 3:
     * start = max(0, 1 - 3) = 0, end = min(200, 13 + 3) = 16. */
    const r = computeVisibleIndexRange(100, 600, 56, 200, 3)
    expect(r.startIdx).toBe(0)
    expect(r.endIdx).toBe(16)
  })

  it('zero overscan: tight window', () => {
    const r = computeVisibleIndexRange(500, 600, 50, 200, 0)
    expect(r.startIdx).toBe(10) /* floor(500 / 50) */
    expect(r.endIdx).toBe(22) /* ceil(1100 / 50) */
  })

  it('totalItems = 0: returns empty range', () => {
    const r = computeVisibleIndexRange(0, 600, 50, 0, 5)
    expect(r.startIdx).toBe(0)
    expect(r.endIdx).toBe(0)
  })

  it('itemSize <= 0: defensive empty range', () => {
    /* Should not div-by-zero. Defensive guard returns zero
     * range so the caller's slice yields no rows / columns. */
    const r = computeVisibleIndexRange(500, 600, 0, 200, 5)
    expect(r.startIdx).toBe(0)
    expect(r.endIdx).toBe(0)
  })
})

describe('eventOverlapsTimeRange', () => {
  /* Anchor: a 1-hour event from 100 → 3700. */
  const ev = { start: 100, stop: 3700 }

  it('event fully inside the range', () => {
    expect(eventOverlapsTimeRange(ev, 0, 7200)).toBe(true)
  })

  it('event fully before the range', () => {
    expect(eventOverlapsTimeRange(ev, 4000, 7200)).toBe(false)
  })

  it('event fully after the range', () => {
    expect(eventOverlapsTimeRange(ev, 0, 50)).toBe(false)
  })

  it('event spans into the range from the left', () => {
    /* Long event started before, extends into visible window —
     * must render with its visible-portion clamped (downstream
     * positioning logic does the clamp). */
    expect(eventOverlapsTimeRange(ev, 1000, 5000)).toBe(true)
  })

  it('event spans out of the range to the right', () => {
    expect(eventOverlapsTimeRange(ev, 0, 1000)).toBe(true)
  })

  it('event spans the entire range', () => {
    /* Event 0..10000, range 1000..2000. Multi-day movie etc. */
    expect(eventOverlapsTimeRange({ start: 0, stop: 10_000 }, 1000, 2000)).toBe(true)
  })

  it('event ending at exactly rangeStart does not overlap (half-open)', () => {
    /* Boundary: stop === rangeStart. Stop is exclusive — the
     * event finished as the visible range begins, so it's not
     * overlapping. Without this check the predicate would emit
     * a zero-width box. */
    expect(eventOverlapsTimeRange({ start: 0, stop: 1000 }, 1000, 2000)).toBe(false)
  })

  it('event starting at exactly rangeEnd does not overlap (half-open)', () => {
    expect(eventOverlapsTimeRange({ start: 2000, stop: 3000 }, 1000, 2000)).toBe(false)
  })

  it('event with missing start is excluded', () => {
    expect(eventOverlapsTimeRange({ stop: 3700 }, 0, 7200)).toBe(false)
  })

  it('event with missing stop is excluded', () => {
    expect(eventOverlapsTimeRange({ start: 100 }, 0, 7200)).toBe(false)
  })

  it('event with non-numeric start / stop is excluded', () => {
    expect(eventOverlapsTimeRange(
      { start: 'foo', stop: 'bar' } as unknown as { start?: number; stop?: number },
      0,
      7200,
    )).toBe(false)
  })
})

describe('eventAriaLabel', () => {
  const start = 1_800_000_000
  const stop = start + 1800
  const hhmm = (t: number) =>
    new Date(t * 1000).toLocaleTimeString(undefined, { hour: '2-digit', minute: '2-digit' })
  const range = `${hhmm(start)} – ${hhmm(stop)}`

  it.each([
    ['title, time and channel', { ev: { title: 'News', start, stop }, channel: 'Nova HD' }, `News, ${range}, Nova HD`],
    ['the second line comes last', { ev: { title: 'Crime Stories', start, stop }, extra: 'Part 1', channel: 'CT 1' }, `Crime Stories, ${range}, CT 1, Part 1`],
    ['no channel', { ev: { title: 'News', start, stop } }, `News, ${range}`],
    ['no times', { ev: { title: 'News' }, channel: 'Nova HD' }, 'News, Nova HD'],
    ['no title', { ev: { start, stop }, channel: 'Nova HD' }, `${range}, Nova HD`],
    ['Kodi markup stays with label formatting off', { ev: { title: '[B]News[/B]' } }, '[B]News[/B]'],
    ['Kodi markup goes with label formatting on', { ev: { title: '[B]News[/B]' }, extra: '[I]late[/I]', labelFormatting: true }, 'News, late'],
  ])('%s', (_label, opts, expected) => {
    expect(eventAriaLabel({ labelFormatting: false, ...opts })).toBe(expected)
  })
})

describe('buildTooltip', () => {
  const start = 1_800_000_000
  const stop = start + 3600
  const hhmm = (t: number) =>
    new Date(t * 1000).toLocaleTimeString(undefined, { hour: '2-digit', minute: '2-digit' })
  const range = `${hhmm(start)} – ${hhmm(stop)}`
  const baseOpts = {
    quicktips: true,
    mode: 'always' as const,
    extraText: () => undefined,
    cssClass: 'epg-tip',
    labelFormatting: false,
  }

  it('appends formatted episode at the end of the first line separated by a space', () => {
    const tip = buildTooltip({
      ...baseOpts,
      ev: { title: 'Drama', start, stop, seasonNumber: 2, episodeNumber: 7 },
    })
    expect(tip?.value).toBe(`${range} — Drama (S02E07)`)
  })

  it('includes episode in compact mode', () => {
    const tip = buildTooltip({
      ...baseOpts,
      compact: true,
      ev: {
        title: 'Drama',
        start,
        stop,
        seasonNumber: 2,
        episodeNumber: 7,
        episodeCount: 12,
        description: 'Hidden in compact mode',
      },
    })
    expect(tip?.value).toBe(`${range} — Drama (S02E07/12)`)
  })

  it('falls back to episodeOnscreen and respects labelFormatting', () => {
    const raw = buildTooltip({
      ...baseOpts,
      ev: { title: 'Drama', start, stop, episodeOnscreen: '[B]s02.e07[/B]' },
    })
    expect(raw?.value).toBe(`${range} — Drama ([B]s02.e07[/B])`)

    const formatted = buildTooltip({
      ...baseOpts,
      labelFormatting: true,
      ev: { title: 'Drama', start, stop, episodeOnscreen: '[B]s02.e07[/B]' },
    })
    expect(formatted?.value).toBe(`${range} — Drama (s02.e07)`)
  })

  it('keeps the first line unchanged when no episode metadata is present', () => {
    const tip = buildTooltip({
      ...baseOpts,
      ev: { title: 'News', start, stop, description: 'Evening bulletin' },
    })
    expect(tip?.value).toBe(`${range} — News\n\nEvening bulletin`)
  })

  it('shows a tooltip when only episode metadata is present', () => {
    const tip = buildTooltip({
      ...baseOpts,
      ev: { start, stop, seasonNumber: 1, episodeNumber: 3 },
    })
    expect(tip?.value).toBe(`${range} (S01E03)`)
  })
})
