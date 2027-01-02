// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/*
 * Unified season / episode / part formatting shared by the EPG event
 * drawer, the DVR entry drawer, and the EPG Timeline/Magazine hover
 * tooltips.
 *
 * Numeric fields are formatted as `S02E07` (optional counts as
 * `S02/05`, `E07/12`, optional part as `P2` or `P2/3`). When no
 * season or episode number is present, prefers the trimmed
 * server-supplied display string (`episodeOnscreen` or `episode_disp`)
 * over a part-only label.
 */

export interface EpisodeFields {
  seasonNumber?: number
  seasonCount?: number
  episodeNumber?: number
  episodeCount?: number
  partNumber?: number
  partCount?: number
  fallback?: string
}

function isPositive(n: number | undefined): n is number {
  return typeof n === 'number' && Number.isFinite(n) && n > 0
}

function pad2(n: number): string {
  return String(n).padStart(2, '0')
}

function formatSegment(prefix: string, num: number | undefined, cnt: number | undefined, pad: boolean): string {
  if (!isPositive(num)) return ''
  const fmt = pad ? pad2 : String
  return isPositive(cnt) ? `${prefix}${fmt(num)}/${fmt(cnt)}` : `${prefix}${fmt(num)}`
}

export function formatEpisode(input: EpisodeFields): string {
  const season = formatSegment('S', input.seasonNumber, input.seasonCount, true)
  const episode = formatSegment('E', input.episodeNumber, input.episodeCount, true)
  const main = `${season}${episode}`
  const fallback = input.fallback?.trim() ?? ''
  if (!main && fallback) return fallback
  const part = formatSegment('P', input.partNumber, input.partCount, false)
  const structured = [main, part].filter(Boolean).join(' ')
  if (structured) return structured
  return fallback
}
