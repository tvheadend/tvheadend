// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/*
 * DvrOverlayBar — render-state tests. Covers the small set of
 * conditional class hooks the component exposes:
 *   - `--error` when sched_status is 'recordingError'
 *   - `--disabled` when entry.enabled === false
 *
 * The geometry math (segment offsets / lengths) is exercised
 * indirectly via the EPG view tests; this file focuses on the
 * class-toggle logic so future style changes don't silently
 * break the visual differentiation contract.
 */

import { afterEach, describe, expect, it } from 'vitest'
import { mount } from '@vue/test-utils'
import DvrOverlayBar from '../DvrOverlayBar.vue'
import { clearLocale, switchLocale } from '@/test/__helpers__/switchLocale'

afterEach(clearLocale)

interface OverlayEntry {
  uuid: string
  start: number
  stop: number
  start_real: number
  stop_real: number
  sched_status: string
  disp_title?: string
  enabled?: boolean
}

function buildEntry(overrides: Partial<OverlayEntry> = {}): OverlayEntry {
  return {
    uuid: 'entry-1',
    start: 1000,
    stop: 1000 + 60 * 60 /* 1-hour event */,
    start_real: 1000 - 60 /* 1-min pre-tail */,
    stop_real: 1000 + 60 * 60 + 60 /* 1-min post-tail */,
    sched_status: 'scheduled',
    ...overrides,
  }
}

function mountBar(entry: OverlayEntry) {
  return mount(DvrOverlayBar, {
    props: {
      entry,
      effectiveStart: 0,
      pxPerMinute: 4,
      orientation: 'horizontal',
    },
  })
}

describe('DvrOverlayBar render state', () => {
  it('default entry: neither error nor disabled class', () => {
    const w = mountBar(buildEntry())
    const cls = w.get('.epg-overlay-bar').classes()
    expect(cls).not.toContain('epg-overlay-bar--error')
    expect(cls).not.toContain('epg-overlay-bar--disabled')
  })

  it('sched_status=recordingError → --error class', () => {
    const w = mountBar(buildEntry({ sched_status: 'recordingError' }))
    expect(w.get('.epg-overlay-bar').classes()).toContain('epg-overlay-bar--error')
  })

  it('enabled=false → --disabled class', () => {
    const w = mountBar(buildEntry({ enabled: false }))
    expect(w.get('.epg-overlay-bar').classes()).toContain('epg-overlay-bar--disabled')
  })

  it('enabled=true → no --disabled class', () => {
    const w = mountBar(buildEntry({ enabled: true }))
    expect(w.get('.epg-overlay-bar').classes()).not.toContain('epg-overlay-bar--disabled')
  })

  it('enabled=undefined (legacy snapshots) → no --disabled class', () => {
    /* The store's DvrEntry type marks `enabled` optional; a
     * grid response that omits the field shouldn't trigger
     * the dimmed render. */
    const w = mountBar(buildEntry())
    expect(w.get('.epg-overlay-bar').classes()).not.toContain('epg-overlay-bar--disabled')
  })

  it('names the state in the tooltip instead of the raw token', () => {
    expect(mountBar(buildEntry()).get('.epg-overlay-bar').attributes('title')).toBe(
      'Scheduled for recording',
    )
    expect(
      mountBar(buildEntry({ sched_status: 'recordingError' }))
        .get('.epg-overlay-bar')
        .attributes('title'),
    ).toBe('Recording (errors)')
    /* An unknown token still says something. */
    expect(
      mountBar(buildEntry({ sched_status: 'unknown' })).get('.epg-overlay-bar').attributes('title'),
    ).toBe('unknown')
  })

  it('renames the state in the tooltip after a runtime language change', async () => {
    const w = mountBar(buildEntry({ sched_status: 'recording' }))
    expect(w.get('.epg-overlay-bar').attributes('title')).toBe('Recording')
    await switchLocale({ Recording: 'Nahrávání' })
    expect(w.get('.epg-overlay-bar').attributes('title')).toBe('Nahrávání')
  })

  it('disabled + error compose (both classes)', () => {
    const w = mountBar(buildEntry({ enabled: false, sched_status: 'recordingError' }))
    const cls = w.get('.epg-overlay-bar').classes()
    expect(cls).toContain('epg-overlay-bar--error')
    expect(cls).toContain('epg-overlay-bar--disabled')
  })
})

describe('DvrOverlayBar accessible name', () => {
  const hhmm = (t: number) =>
    new Date(t * 1000).toLocaleTimeString(undefined, { hour: '2-digit', minute: '2-digit' })
  const range = `${hhmm(1000)} – ${hhmm(1000 + 60 * 60)}`

  it.each([
    ['the state, the programme and its time', { disp_title: 'News' }, `Scheduled for recording: News, ${range}`],
    ['no title', {}, `Scheduled for recording: ${range}`],
    ['a disabled entry says so', { disp_title: 'News', enabled: false }, `Scheduled for recording (Disabled): News, ${range}`],
  ])('%s', (_label, overrides, expected) => {
    const bar = mountBar(buildEntry(overrides)).get('.epg-overlay-bar')
    expect(bar.attributes('aria-label')).toBe(expected)
    expect(bar.attributes('title')).toBe('Scheduled for recording')
  })
})
