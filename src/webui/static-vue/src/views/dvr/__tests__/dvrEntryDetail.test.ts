// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/*
 * dvrEntryDetail — the entry the recording details drawer shows.
 *
 * The reply shapes are the ones a server sends: `idnode/load` with a
 * `list` nests the values in `params: [{ id, value }]`, the credits
 * are a name to role map and the content types a list of numbers.
 */
import { beforeEach, describe, expect, it, vi } from 'vitest'
import { DVR_DETAIL_FIELDS, loadDvrEntryDetail, parseDvrEntryDetail } from '../dvrEntryDetail'

const apiMock = vi.fn()
vi.mock('@/api/client', () => ({
  apiCall: (...args: unknown[]) => apiMock(...args),
}))

beforeEach(() => {
  apiMock.mockReset()
})

/* An upcoming entry made by an autorec, as the server returns it. */
const UPCOMING = [
  { id: 'disp_title', value: 'The Lighthouse Keepers' },
  { id: 'disp_subtitle', value: 'Northern Lights' },
  { id: 'disp_summary', value: '' },
  { id: 'disp_description', value: 'The northern lights bring visitors.' },
  { id: 'episode_disp', value: 'Season 2.Episode 7' },
  { id: 'season_number', value: 2 },
  { id: 'season_count', value: 5 },
  { id: 'episode_number', value: 7 },
  { id: 'episode_count', value: 12 },
  { id: 'part_number', value: 0 },
  { id: 'part_count', value: 0 },
  { id: 'channelname', value: 'Demo SD' },
  { id: 'channel_icon', value: 'imagecache/1' },
  { id: 'start_real', value: 1796495370 },
  { id: 'stop_real', value: 1796498100 },
  { id: 'duration', value: 2700 },
  { id: 'sched_status', value: 'scheduled' },
  { id: 'status', value: 'Scheduled for recording' },
  { id: 'filesize', value: 0 },
  { id: 'filename', value: '' },
  { id: 'comment', value: 'Auto recording: Every episode on Demo SD' },
  { id: 'autorec_caption', value: 'The Lighthouse Keepers (Every episode on Demo SD)' },
  { id: 'timerec_caption', value: '' },
  { id: 'duplicate', value: 0 },
  { id: 'image', value: 'imagecache/6' },
  { id: 'fanart_image', value: '' },
  { id: 'copyright_year', value: 2025 },
  { id: 'first_aired', value: 0 },
  { id: 'age_rating', value: 12 },
  { id: 'rating_label', value: '' },
  { id: 'rating_icon', value: '' },
  { id: 'genre', value: [16] },
  { id: 'category', value: ['movie / drama'] },
  { id: 'keyword', value: [] },
  { id: 'credits', value: { 'Jonas Berg': 'director', 'Eleanor Price': 'actor' } },
  { id: 'broadcast', value: 101 },
]

describe('parseDvrEntryDetail', () => {
  it('maps the properties of an entry', () => {
    expect(parseDvrEntryDetail('u1', UPCOMING)).toEqual({
      uuid: 'u1',
      title: 'The Lighthouse Keepers',
      subtitle: 'Northern Lights',
      summary: '',
      description: 'The northern lights bring visitors.',
      episode: 'Season 2.Episode 7',
      seasonNumber: 2,
      seasonCount: 5,
      episodeNumber: 7,
      episodeCount: 12,
      partNumber: 0,
      partCount: 0,
      channelName: 'Demo SD',
      channelIcon: 'imagecache/1',
      start: 1796495370,
      stop: 1796498100,
      duration: 2700,
      schedStatus: 'scheduled',
      status: 'Scheduled for recording',
      fileSize: 0,
      fileName: '',
      comment: 'Auto recording: Every episode on Demo SD',
      autorecCaption: 'The Lighthouse Keepers (Every episode on Demo SD)',
      timerecCaption: '',
      duplicateOf: 0,
      image: 'imagecache/6',
      fanartImage: '',
      copyrightYear: 2025,
      firstAired: 0,
      ageRating: 12,
      ratingLabel: '',
      ratingIcon: '',
      genre: [16],
      category: ['movie / drama'],
      keyword: [],
      credits: { 'Jonas Berg': 'director', 'Eleanor Price': 'actor' },
      broadcast: 101,
    })
  })

  it('reads by id, whatever the order of the reply', () => {
    const reversed = [...UPCOMING].reverse()
    expect(parseDvrEntryDetail('u1', reversed)).toEqual(parseDvrEntryDetail('u1', UPCOMING))
  })

  it('falls back to empty values for properties the reply lacks', () => {
    const d = parseDvrEntryDetail('u2', [{ id: 'disp_title', value: 'Only a title' }])
    expect(d.title).toBe('Only a title')
    expect(d.description).toBe('')
    expect(d.seasonNumber).toBe(0)
    expect(d.episodeNumber).toBe(0)
    expect(d.partNumber).toBe(0)
    expect(d.fileSize).toBe(0)
    expect(d.genre).toEqual([])
    expect(d.category).toEqual([])
    expect(d.credits).toEqual({})
  })

  it('ignores values of the wrong type', () => {
    const d = parseDvrEntryDetail('u3', [
      { id: 'disp_title', value: 42 },
      { id: 'filesize', value: '15474468' },
      { id: 'genre', value: [16, 'x', null] },
      { id: 'category', value: ['drama', 7, ''] },
      { id: 'keyword', value: 'not a list' },
      { id: 'credits', value: ['Jonas Berg'] },
      { id: 'duration' },
    ])
    expect(d.title).toBe('')
    expect(d.fileSize).toBe(0)
    expect(d.genre).toEqual([16])
    expect(d.category).toEqual(['drama'])
    expect(d.keyword).toEqual([])
    expect(d.credits).toEqual({})
    expect(d.duration).toBe(0)
  })

  it('keeps only the credits whose role is a string', () => {
    const d = parseDvrEntryDetail('u4', [
      { id: 'credits', value: { 'Jonas Berg': 'director', Nobody: 3 } },
    ])
    expect(d.credits).toEqual({ 'Jonas Berg': 'director' })
  })
})

describe('loadDvrEntryDetail', () => {
  it('loads the entry by uuid with the list of detail properties', async () => {
    apiMock.mockResolvedValue({ entries: [{ uuid: 'u1', params: UPCOMING }] })
    const d = await loadDvrEntryDetail('u1')
    expect(apiMock).toHaveBeenCalledWith('idnode/load', {
      uuid: 'u1',
      list: DVR_DETAIL_FIELDS.join(','),
    })
    expect(d?.title).toBe('The Lighthouse Keepers')
    expect(d?.uuid).toBe('u1')
  })

  it('asks for every property it maps', () => {
    /* The server leaves PO_NOUI properties out unless they are named. */
    for (const id of [
      'filename',
      'autorec_caption',
      'timerec_caption',
      'credits',
      'channel_icon',
      'season_number',
      'season_count',
      'episode_number',
      'episode_count',
      'part_number',
      'part_count',
    ]) {
      expect(DVR_DETAIL_FIELDS).toContain(id)
    }
    expect(new Set(DVR_DETAIL_FIELDS).size).toBe(DVR_DETAIL_FIELDS.length)
    expect(DVR_DETAIL_FIELDS.length).toBe(UPCOMING.length)
  })

  it('returns null when the server knows no such entry', async () => {
    apiMock.mockResolvedValue({ entries: [] })
    expect(await loadDvrEntryDetail('gone')).toBeNull()
  })

  it('lets a failed request reach the caller', async () => {
    apiMock.mockRejectedValue(new Error('403 Forbidden'))
    await expect(loadDvrEntryDetail('u1')).rejects.toThrow('403 Forbidden')
  })
})
