// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

import { describe, expect, it } from 'vitest'
import { formatEpisode } from '../epgEpisode'

describe('formatEpisode', () => {
  it('formats season and episode with two-digit zero padding', () => {
    expect(formatEpisode({ seasonNumber: 2, episodeNumber: 7 })).toBe('S02E07')
    expect(formatEpisode({ seasonNumber: 12, episodeNumber: 10 })).toBe('S12E10')
  })

  it('does not truncate numbers with three or more digits', () => {
    expect(formatEpisode({ seasonNumber: 100, episodeNumber: 123 })).toBe('S100E123')
  })

  it('formats season only or episode only', () => {
    expect(formatEpisode({ seasonNumber: 2 })).toBe('S02')
    expect(formatEpisode({ episodeNumber: 7 })).toBe('E07')
  })

  it('includes season and episode counts when positive', () => {
    expect(formatEpisode({ seasonNumber: 2, episodeNumber: 7, episodeCount: 12 })).toBe('S02E07/12')
    expect(
      formatEpisode({ seasonNumber: 2, seasonCount: 5, episodeNumber: 7, episodeCount: 12 }),
    ).toBe('S02/05E07/12')
    expect(formatEpisode({ seasonNumber: 2, seasonCount: 5 })).toBe('S02/05')
  })

  it('ignores counts when their matching number is missing or zero', () => {
    expect(formatEpisode({ seasonCount: 5, episodeCount: 12, partCount: 3 })).toBe('')
    expect(formatEpisode({ seasonNumber: 0, seasonCount: 5, episodeNumber: 3 })).toBe('E03')
  })

  it('formats part number and count, alone or after season/episode', () => {
    expect(formatEpisode({ partNumber: 2 })).toBe('P2')
    expect(formatEpisode({ partNumber: 2, partCount: 3 })).toBe('P2/3')
    expect(formatEpisode({ seasonNumber: 2, episodeNumber: 7, partNumber: 2, partCount: 3 })).toBe(
      'S02E07 P2/3',
    )
    expect(formatEpisode({ seasonNumber: 1, episodeNumber: 4, partNumber: 1 })).toBe('S01E04 P1')
  })

  it('falls back to trimmed fallback text when no positive numbers exist', () => {
    expect(formatEpisode({ fallback: 's02.e07' })).toBe('s02.e07')
    expect(formatEpisode({ seasonNumber: 0, episodeNumber: 0, fallback: '  Season 2  ' })).toBe(
      'Season 2',
    )
  })

  it('ignores non-finite and negative numbers', () => {
    expect(
      formatEpisode({
        seasonNumber: -1,
        episodeNumber: Number.NaN,
        partNumber: Number.POSITIVE_INFINITY,
        fallback: 'Pilot',
      }),
    ).toBe('Pilot')
  })

  it('prefers fallback text over part-only metadata', () => {
    expect(formatEpisode({ partNumber: 1, partCount: 2, fallback: 'Pilot' })).toBe('Pilot')
    expect(formatEpisode({ partNumber: 1, partCount: 2, fallback: '   ' })).toBe('P1/2')
  })

  it('prefers structured numbers over fallback text', () => {
    expect(formatEpisode({ seasonNumber: 2, episodeNumber: 7, fallback: 'Season 2.Episode 7' })).toBe(
      'S02E07',
    )
  })

  it('returns empty string when nothing is set or fallback is whitespace', () => {
    expect(formatEpisode({})).toBe('')
    expect(formatEpisode({ fallback: '   ' })).toBe('')
  })
})
