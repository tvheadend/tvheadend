// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/*
 * DvrEntryDrawer — the recording details drawer.
 *
 * Covers what it shows for an upcoming, a finished and a bare entry,
 * its actions and steps, the loading, missing and failed states, and
 * how it follows the entry: a reply for an entry it has left is
 * dropped, a change pushed by the server reloads it, a delete closes
 * it. PrimeVue's Drawer and the ActionMenu are stubbed, the test
 * reads the actions the menu receives.
 */
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { enableAutoUnmount, flushPromises, mount } from '@vue/test-utils'
import { createTestingPinia } from '@pinia/testing'
import DvrEntryDrawer from '../DvrEntryDrawer.vue'
import { useEpgContentTypeStore } from '@/stores/epgContentTypes'
import { fmtDateFull } from '@/utils/formatTime'
import type { ActionDef } from '@/types/action'
import type { UiLevel } from '@/types/access'
import {
  TOOLTIP_DIRECTIVE_STUB,
  makeDrawerStub,
} from '@/components/__tests__/__helpers__/idnodeEditorTestUtils'

const apiMock = vi.fn()
vi.mock('@/api/client', () => ({
  apiCall: (...args: unknown[]) => apiMock(...args),
}))

const openPlay = vi.hoisted(() => vi.fn())
vi.mock('@/utils/playUrl', () => ({ openPlay }))

/* The `dvrentry` listeners the drawer registers, so a test can push
 * a notification without a connection. The stores listen to other
 * classes, which nothing here sends. */
type Listener = (msg: unknown) => void
const listeners = new Set<Listener>()
vi.mock('@/api/comet', () => ({
  cometClient: {
    on: (klass: string, listener: Listener) => {
      if (klass !== 'dvrentry') return () => {}
      listeners.add(listener)
      return () => listeners.delete(listener)
    },
  },
}))

function push(msg: Record<string, unknown>): void {
  for (const l of listeners) l({ notificationClass: 'dvrentry', ...msg })
}

enableAutoUnmount(afterEach)

beforeEach(() => {
  apiMock.mockReset()
  openPlay.mockReset()
  listeners.clear()
})

afterEach(() => {
  vi.useRealTimers()
  vi.restoreAllMocks()
})

type Params = Record<string, unknown>

const UPCOMING: Params = {
  disp_title: 'The Lighthouse Keepers',
  disp_subtitle: 'Northern Lights',
  disp_summary: 'A stranger arrives.',
  disp_description: 'The northern lights bring visitors.',
  episode_disp: 'Season 2.Episode 7',
  season_number: 2,
  episode_number: 7,
  channelname: 'Demo SD',
  channel_icon: 'imagecache/1',
  start_real: 1796495370,
  stop_real: 1796498100,
  duration: 2700,
  sched_status: 'scheduled',
  status: 'Scheduled for recording',
  filesize: 0,
  filename: '',
  comment: 'Auto recording: Every episode on Demo SD',
  autorec_caption: 'The Lighthouse Keepers (Every episode on Demo SD)',
  timerec_caption: '',
  duplicate: 0,
  image: 'imagecache/6',
  fanart_image: '',
  copyright_year: 2025,
  first_aired: 0,
  age_rating: 12,
  rating_label: '',
  rating_icon: '',
  genre: [16],
  category: ['movie / drama'],
  keyword: ['lighthouse'],
  credits: { 'Jonas Berg': 'director', 'Eleanor Price': 'actor' },
  broadcast: 101,
}

const FINISHED: Params = {
  disp_title: 'Ocean Worlds',
  disp_subtitle: 'Coral Cities',
  disp_description: 'Inside the busiest reefs on the planet.',
  episode_disp: 'S01E01',
  channelname: 'Demo HD AAC',
  start_real: 1796249018,
  stop_real: 1796249118,
  duration: 70,
  sched_status: 'completed',
  status: 'Completed OK',
  filesize: 18874368,
  filename: '/recordings/Ocean Worlds.ts',
}

function reply(values: Params) {
  return { entries: [{ params: Object.entries(values).map(([id, value]) => ({ id, value })) }] }
}

/* Answers `idnode/load` from a uuid to values map. */
function serve(entries: Record<string, Params>): void {
  apiMock.mockImplementation(async (path: string, params: { uuid: string }) => {
    if (path !== 'idnode/load') return {}
    const values = entries[params.uuid]
    return values ? reply(values) : { entries: [] }
  })
}

const ACTION_MENU_STUB = { name: 'ActionMenu', props: ['actions'], template: '<div/>' }
const KODI_TEXT_STUB = { name: 'KodiText', props: ['text', 'enabled'], template: '<span>{{ text }}</span>' }
const LOGO_STUB = { name: 'ChannelLogo', props: ['src', 'name'], template: '<i class="logo" />' }

interface MountOpts {
  uuid?: string | null
  level?: UiLevel
  canPrevious?: boolean
  canNext?: boolean
}

async function mountDrawer(opts: MountOpts = {}) {
  const pinia = createTestingPinia({ createSpy: vi.fn, initialState: { access: { data: {} } } })
  useEpgContentTypeStore(pinia).labels = new Map([[16, 'Movie / Drama']])
  const wrapper = mount(DvrEntryDrawer, {
    props: { uuid: 'u1', ...opts },
    attachTo: document.body,
    global: {
      plugins: [pinia],
      directives: { tooltip: TOOLTIP_DIRECTIVE_STUB },
      stubs: {
        Drawer: makeDrawerStub({ withHeader: true }),
        ActionMenu: ACTION_MENU_STUB,
        KodiText: KODI_TEXT_STUB,
        ChannelLogo: LOGO_STUB,
        DvrStateCell: true,
      },
    },
  })
  await flushPromises()
  return wrapper
}

type Wrapper = Awaited<ReturnType<typeof mountDrawer>>

/* The label to value pairs of the rows on screen. */
function fields(wrapper: Wrapper): Record<string, string> {
  const out: Record<string, string> = {}
  for (const row of wrapper.findAll('.ifld')) {
    out[row.find('.ifld__label').text()] = row.find('.ifld__value').text().replace(/\s+/g, ' ')
  }
  return out
}

function groups(wrapper: Wrapper): string[] {
  return wrapper.findAll('.dvr-entry-drawer__group-title').map((g) => g.text())
}

function actions(wrapper: Wrapper): ActionDef[] {
  const menu = wrapper.findComponent({ name: 'ActionMenu' })
  return menu.exists() ? (menu.props('actions') as ActionDef[]) : []
}

function steps(wrapper: Wrapper) {
  return wrapper.findAll('.dvr-entry-drawer__step')
}

describe('DvrEntryDrawer — an upcoming entry', () => {
  beforeEach(() => serve({ u1: UPCOMING }))

  it('shows the title and the subtitle in the header', async () => {
    const wrapper = await mountDrawer()
    expect(wrapper.find('.dvr-entry-drawer__title').text()).toBe('The Lighthouse Keepers')
    expect(wrapper.find('.dvr-entry-drawer__subtitle').text()).toBe('Northern Lights')
  })

  it('shows the recording, its classification and its credits', async () => {
    const wrapper = await mountDrawer()
    expect(groups(wrapper)).toEqual([
      'Recording',
      'Description',
      'Classification',
      'Credits',
      'Image',
    ])
    const f = fields(wrapper)
    expect(f['Status']).toBe('Scheduled for recording')
    expect(f['Episode']).toBe('S02E07')
    const recGroup = wrapper
      .findAll('.dvr-entry-drawer__group')
      .find((g) => g.find('.dvr-entry-drawer__group-title').text() === 'Recording')
    const classGroup = wrapper
      .findAll('.dvr-entry-drawer__group')
      .find((g) => g.find('.dvr-entry-drawer__group-title').text() === 'Classification')
    expect(recGroup?.findAll('.ifld__label').map((l) => l.text())).not.toContain('Episode')
    expect(classGroup?.findAll('.ifld__label')[0].text()).toBe('Episode')
    expect(classGroup?.findAll('.ifld__value')[0].text()).toBe('S02E07')
    expect(f['Summary']).toBe('A stranger arrives.')
    expect(f['Duration']).toBe('45m')
    expect(f['Comment']).toBe('Auto recording: Every episode on Demo SD')
    expect(f['Autorec']).toBe('The Lighthouse Keepers (Every episode on Demo SD)')
    expect(f['Age rating']).toBe('12 years')
    expect(f['Content type']).toBe('Movie / Drama')
    expect(f['Categories']).toBe('movie / drama')
    expect(f['Keywords']).toBe('lighthouse')
    expect(f['Copyright']).toBe('2025')
    expect(f['Starring']).toBe('Eleanor Price')
    expect(f['Director']).toBe('Jonas Berg')
    /* The full timestamp, also where the grid would show a short one. */
    expect(f['Scheduled Start Time']).toBe(fmtDateFull(1796495370))
    expect(f['Scheduled Stop Time']).toBe(fmtDateFull(1796498100))
    expect(wrapper.find('.dvr-entry-drawer__description').text()).toBe(
      'The northern lights bring visitors.',
    )
    expect(wrapper.find('.dvr-entry-drawer__channel-name').text()).toBe('Demo SD')
  })

  it('leaves out the rows that have no value', async () => {
    const wrapper = await mountDrawer()
    const f = fields(wrapper)
    for (const label of ['File size', 'File name', 'Time Scheduler', 'First Aired', 'Parental rating']) {
      expect(f).not.toHaveProperty(label)
    }
    expect(wrapper.find('.dvr-entry-drawer__skip-note').exists()).toBe(false)
  })

  it('offers Edit only, there is no file to play', async () => {
    const wrapper = await mountDrawer()
    expect(actions(wrapper).map((a) => a.id)).toEqual(['edit'])
  })

  it('asks the host to edit the entry', async () => {
    const wrapper = await mountDrawer()
    await actions(wrapper)[0].onClick?.()
    expect(wrapper.emitted('edit')).toEqual([['u1']])
  })

  it('serves the image through the server', async () => {
    const wrapper = await mountDrawer()
    const img = wrapper.find('.dvr-entry-drawer__poster')
    expect(img.attributes('src')).toContain('imagecache/6')
    expect(img.attributes('alt')).toBe('The Lighthouse Keepers')
  })

  it('drops the image group when the image does not load', async () => {
    const wrapper = await mountDrawer()
    await wrapper.find('.dvr-entry-drawer__poster').trigger('error')
    expect(groups(wrapper)).not.toContain('Image')
  })
})

describe('DvrEntryDrawer — what is shown when', () => {
  it('names a skipped rerun', async () => {
    serve({ u1: { ...UPCOMING, duplicate: 1796400000 } })
    const wrapper = await mountDrawer()
    const note = wrapper.find('.dvr-entry-drawer__skip-note').text()
    expect(note).toContain('Will be skipped')
    expect(note).toContain('because it is a rerun of:')
  })

  it('hides a subtitle that repeats the description', async () => {
    serve({ u1: { ...UPCOMING, disp_subtitle: 'Same text', disp_description: 'Same text' } })
    const wrapper = await mountDrawer()
    expect(wrapper.find('.dvr-entry-drawer__subtitle').exists()).toBe(false)
  })

  it('hides a summary that repeats the subtitle', async () => {
    serve({ u1: { ...UPCOMING, disp_summary: 'Northern Lights' } })
    const wrapper = await mountDrawer()
    expect(fields(wrapper)).not.toHaveProperty('Summary')
  })

  it('falls back to the fanart when there is no image', async () => {
    serve({ u1: { ...UPCOMING, image: '', fanart_image: 'imagecache/9' } })
    const wrapper = await mountDrawer()
    expect(wrapper.find('.dvr-entry-drawer__poster').attributes('src')).toContain('imagecache/9')
  })

  it('shows the timer that made the entry', async () => {
    serve({ u1: { ...UPCOMING, autorec_caption: '', timerec_caption: 'Morning Show (Daily)' } })
    const wrapper = await mountDrawer()
    const f = fields(wrapper)
    expect(f['Time Scheduler']).toBe('Morning Show (Daily)')
    expect(f).not.toHaveProperty('Autorec')
  })

  it('prefers the parental rating label to the bare age', async () => {
    serve({ u1: { ...UPCOMING, rating_label: 'PG-13' } })
    const wrapper = await mountDrawer()
    const f = fields(wrapper)
    expect(f['Parental rating']).toBe('PG-13')
    expect(f).not.toHaveProperty('Age rating')
  })

  it('shows a content type code it has no label for', async () => {
    serve({ u1: { ...UPCOMING, genre: [16, 0x55], category: [], keyword: [] } })
    const wrapper = await mountDrawer()
    const badges = wrapper.findAll('.dvr-entry-drawer__badge').map((b) => b.text())
    expect(badges).toEqual(['Movie / Drama', '0x55'])
  })

  it('names the state when the server sends no status text', async () => {
    serve({ u1: { ...UPCOMING, status: '' } })
    const wrapper = await mountDrawer()
    expect(fields(wrapper)['Status']).toBe('Scheduled for recording')
  })

  it('falls back to episode_disp in Classification when numeric fields are zero', async () => {
    serve({
      u1: {
        ...UPCOMING,
        season_number: 0,
        episode_number: 0,
        episode_disp: 'Special Episode',
      },
    })
    const wrapper = await mountDrawer()
    const classGroup = wrapper
      .findAll('.dvr-entry-drawer__group')
      .find((g) => g.find('.dvr-entry-drawer__group-title').text() === 'Classification')
    expect(classGroup?.findAll('.ifld__label')[0].text()).toBe('Episode')
    expect(classGroup?.findAll('.ifld__value')[0].text()).toBe('Special Episode')
  })

  it('shows only the Recording group for an entry with nothing else', async () => {
    serve({ u1: { disp_title: 'Bare', sched_status: 'completedError', status: 'Time missed' } })
    const wrapper = await mountDrawer()
    expect(groups(wrapper)).toEqual(['Recording'])
    expect(fields(wrapper)).toEqual({ Status: 'Time missed' })
    expect(wrapper.find('.dvr-entry-drawer__channel').exists()).toBe(false)
  })
})

describe('DvrEntryDrawer — a finished entry', () => {
  beforeEach(() => serve({ u1: FINISHED }))

  it('shows the file size', async () => {
    const wrapper = await mountDrawer()
    expect(fields(wrapper)['File size']).toBe('18 MB')
    expect(groups(wrapper)).toEqual(['Recording', 'Description', 'Classification'])
    expect(fields(wrapper)['Episode']).toBe('S01E01')
  })

  it('keeps the file name from the Basic level', async () => {
    const wrapper = await mountDrawer({ level: 'basic' })
    expect(fields(wrapper)).not.toHaveProperty('File name')
  })

  it.each<UiLevel>(['advanced', 'expert'])('shows the file name at the %s level', async (level) => {
    const wrapper = await mountDrawer({ level })
    expect(fields(wrapper)['File name']).toBe('/recordings/Ocean Worlds.ts')
  })

  it('offers Play and Download after Edit', async () => {
    const wrapper = await mountDrawer()
    expect(actions(wrapper).map((a) => a.id)).toEqual(['edit', 'play', 'download'])
  })

  it('plays the file with the title and the episode, like the grid row', async () => {
    const wrapper = await mountDrawer()
    await actions(wrapper)[1].onClick?.()
    expect(openPlay).toHaveBeenCalledWith(
      `dvrfile/u1?title=${encodeURIComponent('Ocean Worlds / S01E01')}`,
    )
  })

  it('downloads the file in a new tab', async () => {
    const open = vi.spyOn(globalThis, 'open').mockReturnValue(null)
    const wrapper = await mountDrawer()
    await actions(wrapper)[2].onClick?.()
    expect(open).toHaveBeenCalledOnce()
    expect(String(open.mock.calls[0][0])).toMatch(/dvrfile\/u1$/)
    expect(open.mock.calls[0][1]).toBe('_blank')
  })
})

describe('DvrEntryDrawer — steps', () => {
  beforeEach(() => serve({ u1: UPCOMING }))

  it('turns both steps off when the grid has no neighbours', async () => {
    const wrapper = await mountDrawer()
    expect(steps(wrapper).map((s) => s.attributes('disabled') !== undefined)).toEqual([true, true])
  })

  it('emits previous and next', async () => {
    const wrapper = await mountDrawer({ canPrevious: true, canNext: true })
    const [previous, next] = steps(wrapper)
    await previous.trigger('click')
    await next.trigger('click')
    expect(wrapper.emitted('previous')).toHaveLength(1)
    expect(wrapper.emitted('next')).toHaveLength(1)
  })
})

describe('DvrEntryDrawer — loading', () => {
  it('is closed and loads nothing without a uuid', async () => {
    serve({})
    const wrapper = await mountDrawer({ uuid: null })
    expect(wrapper.find('.drawer-stub').exists()).toBe(false)
    expect(apiMock).not.toHaveBeenCalled()
  })

  it('says so while the entry loads', async () => {
    apiMock.mockImplementation(() => new Promise(() => {}))
    const wrapper = await mountDrawer()
    expect(wrapper.find('.dvr-entry-drawer__state').text()).toBe('Loading…')
    expect(wrapper.find('.dvr-entry-drawer__title').text()).toBe('Recording details')
    expect(actions(wrapper)).toEqual([])
  })

  it('says when the server knows no such entry', async () => {
    serve({})
    const wrapper = await mountDrawer()
    expect(wrapper.find('.dvr-entry-drawer__state').text()).toBe('Entry not found')
    expect(groups(wrapper)).toEqual([])
  })

  it('reports a failed load', async () => {
    apiMock.mockRejectedValue(new Error('API 403 Forbidden'))
    const wrapper = await mountDrawer()
    const state = wrapper.find('.dvr-entry-drawer__state--error')
    expect(state.text()).toBe('Failed to load: API 403 Forbidden')
    expect(state.attributes('role')).toBe('alert')
  })

  it('loads the next entry when the uuid changes', async () => {
    serve({ u1: UPCOMING, u2: FINISHED })
    const wrapper = await mountDrawer()
    await wrapper.setProps({ uuid: 'u2' })
    await flushPromises()
    expect(wrapper.find('.dvr-entry-drawer__title').text()).toBe('Ocean Worlds')
    expect(apiMock).toHaveBeenCalledTimes(2)
  })

  it('drops a reply for an entry it has left', async () => {
    let answerFirst: (v: unknown) => void = () => {}
    apiMock.mockImplementation((_path: string, params: { uuid: string }) =>
      params.uuid === 'u1'
        ? new Promise((resolve) => (answerFirst = resolve))
        : Promise.resolve(reply(FINISHED)),
    )
    const wrapper = await mountDrawer()
    await wrapper.setProps({ uuid: 'u2' })
    await flushPromises()
    answerFirst(reply(UPCOMING))
    await flushPromises()
    expect(wrapper.find('.dvr-entry-drawer__title').text()).toBe('Ocean Worlds')
  })

  it('drops a late reply for the entry it left while the next one still loads', async () => {
    const answers = new Map<string, (v: unknown) => void>()
    apiMock.mockImplementation(
      (_path: string, params: { uuid: string }) =>
        new Promise((resolve) => answers.set(params.uuid, resolve)),
    )
    const wrapper = await mountDrawer()
    await wrapper.setProps({ uuid: 'u2' })
    await flushPromises()
    answers.get('u1')?.(reply(UPCOMING))
    await flushPromises()
    expect(groups(wrapper)).toEqual([])
    answers.get('u2')?.(reply(FINISHED))
    await flushPromises()
    expect(wrapper.find('.dvr-entry-drawer__title').text()).toBe('Ocean Worlds')
  })

  it('shows nothing of the old entry while the next one loads', async () => {
    apiMock.mockImplementation((_path: string, params: { uuid: string }) =>
      params.uuid === 'u1' ? Promise.resolve(reply(UPCOMING)) : new Promise(() => {}),
    )
    const wrapper = await mountDrawer()
    await wrapper.setProps({ uuid: 'u2' })
    await flushPromises()
    expect(groups(wrapper)).toEqual([])
    expect(wrapper.find('.dvr-entry-drawer__state').text()).toBe('Loading…')
  })
})

describe('DvrEntryDrawer — changes pushed by the server', () => {
  beforeEach(() => vi.useFakeTimers())

  it('loads the entry again after a change to it', async () => {
    serve({ u1: { ...FINISHED, sched_status: 'recording', status: 'Running', filesize: 1048576 } })
    const wrapper = await mountDrawer()
    expect(fields(wrapper)['File size']).toBe('1 MB')
    serve({ u1: { ...FINISHED, sched_status: 'recording', status: 'Running', filesize: 5242880 } })
    push({ change: ['other', 'u1'] })
    await vi.advanceTimersByTimeAsync(400)
    await flushPromises()
    expect(fields(wrapper)['File size']).toBe('5 MB')
    /* No loading line in between, the old values stay until the new ones are in. */
    expect(wrapper.find('.dvr-entry-drawer__state').exists()).toBe(false)
  })

  it('loads once for a burst of changes', async () => {
    serve({ u1: FINISHED })
    await mountDrawer()
    apiMock.mockClear()
    push({ change: ['u1'] })
    push({ change: ['u1'] })
    push({ change: ['u1'] })
    await vi.advanceTimersByTimeAsync(400)
    expect(apiMock).toHaveBeenCalledTimes(1)
  })

  it('ignores changes to other entries', async () => {
    serve({ u1: FINISHED })
    await mountDrawer()
    apiMock.mockClear()
    push({ change: ['u2'] })
    push({ create: ['u1'] })
    await vi.advanceTimersByTimeAsync(400)
    expect(apiMock).not.toHaveBeenCalled()
  })

  it('keeps what it shows when a reload fails', async () => {
    serve({ u1: FINISHED })
    const wrapper = await mountDrawer()
    apiMock.mockRejectedValue(new Error('offline'))
    push({ change: ['u1'] })
    await vi.advanceTimersByTimeAsync(400)
    await flushPromises()
    expect(wrapper.find('.dvr-entry-drawer__title').text()).toBe('Ocean Worlds')
    expect(wrapper.find('.dvr-entry-drawer__state--error').exists()).toBe(false)
  })

  it('reports a reload that fails before the entry was ever shown', async () => {
    /* The first load is still on its way when a change asks for a
     * reload. The reload takes its place and fails. */
    let first = true
    apiMock.mockImplementation(() => {
      if (!first) return Promise.reject(new Error('offline'))
      first = false
      return new Promise(() => {})
    })
    const wrapper = await mountDrawer()
    push({ change: ['u1'] })
    await vi.advanceTimersByTimeAsync(400)
    await flushPromises()
    expect(wrapper.find('.dvr-entry-drawer__state--error').text()).toBe('Failed to load: offline')
  })

  /* From here on every `idnode/load` waits until the test answers
   * it. The list holds the answers in the order the requests went out. */
  function holdLoads(): Array<(values: Params) => void> {
    const answers: Array<(values: Params) => void> = []
    apiMock.mockImplementation(
      () => new Promise((resolve) => answers.push((values) => resolve(reply(values)))),
    )
    return answers
  }

  /* A notice for u1, and the debounce of the reload. */
  async function changeOfU1(): Promise<void> {
    push({ change: ['u1'] })
    await vi.advanceTimersByTimeAsync(400)
  }

  it('shows a slow first reply although a reload went out meanwhile', async () => {
    /* A busy server: the reply takes longer than the notices of a
     * running recording are apart. */
    const answers = holdLoads()
    const wrapper = await mountDrawer()
    await changeOfU1()
    expect(answers).toHaveLength(2)
    answers[0]({ ...FINISHED, filesize: 1048576 })
    await flushPromises()
    expect(fields(wrapper)['File size']).toBe('1 MB')
    expect(wrapper.find('.dvr-entry-drawer__state').exists()).toBe(false)
    answers[1]({ ...FINISHED, filesize: 2097152 })
    await flushPromises()
    expect(fields(wrapper)['File size']).toBe('2 MB')
  })

  it('takes each reload as it comes and never an older one after a newer', async () => {
    serve({ u1: { ...FINISHED, filesize: 1048576 } })
    const wrapper = await mountDrawer()
    const answers = holdLoads()
    await changeOfU1()
    await changeOfU1()
    await changeOfU1()
    expect(answers).toHaveLength(3)
    answers[0]({ ...FINISHED, filesize: 2097152 })
    await flushPromises()
    expect(fields(wrapper)['File size']).toBe('2 MB')
    answers[2]({ ...FINISHED, filesize: 4194304 })
    await flushPromises()
    expect(fields(wrapper)['File size']).toBe('4 MB')
    /* The middle one is the oldest news by now. */
    answers[1]({ ...FINISHED, filesize: 3145728 })
    await flushPromises()
    expect(fields(wrapper)['File size']).toBe('4 MB')
  })

  it('keeps a newer reply when an older request fails after it', async () => {
    const answers: Array<{ ok: (v: Params) => void; fail: (e: Error) => void }> = []
    apiMock.mockImplementation(
      () =>
        new Promise((resolve, reject) =>
          answers.push({ ok: (v) => resolve(reply(v)), fail: reject }),
        ),
    )
    const wrapper = await mountDrawer()
    await changeOfU1()
    expect(answers).toHaveLength(2)
    answers[1].ok({ ...FINISHED, filesize: 2097152 })
    await flushPromises()
    answers[0].fail(new Error('timeout'))
    await flushPromises()
    expect(fields(wrapper)['File size']).toBe('2 MB')
    expect(wrapper.find('.dvr-entry-drawer__state--error').exists()).toBe(false)
  })

  it('waits for the newest request when an older one fails first', async () => {
    const answers: Array<{ ok: (v: Params) => void; fail: (e: Error) => void }> = []
    apiMock.mockImplementation(
      () =>
        new Promise((resolve, reject) =>
          answers.push({ ok: (v) => resolve(reply(v)), fail: reject }),
        ),
    )
    const wrapper = await mountDrawer()
    await changeOfU1()
    answers[0].fail(new Error('timeout'))
    await flushPromises()
    expect(wrapper.find('.dvr-entry-drawer__state--error').exists()).toBe(false)
    expect(wrapper.find('.dvr-entry-drawer__state').text()).toBe('Loading…')
    answers[1].ok(FINISHED)
    await flushPromises()
    expect(wrapper.find('.dvr-entry-drawer__title').text()).toBe('Ocean Worlds')
  })

  it('closes when the entry is deleted', async () => {
    serve({ u1: FINISHED })
    const wrapper = await mountDrawer()
    push({ delete: ['u1'] })
    expect(wrapper.emitted('close')).toHaveLength(1)
  })

  it('stays open when another entry is deleted', async () => {
    serve({ u1: FINISHED })
    const wrapper = await mountDrawer()
    push({ delete: ['u2'] })
    expect(wrapper.emitted('close')).toBeUndefined()
  })

  it('does not reload an entry it has left in the meantime', async () => {
    serve({ u1: FINISHED, u2: UPCOMING })
    const wrapper = await mountDrawer()
    push({ change: ['u1'] })
    await wrapper.setProps({ uuid: 'u2' })
    await flushPromises()
    apiMock.mockClear()
    await vi.advanceTimersByTimeAsync(400)
    expect(apiMock).not.toHaveBeenCalled()
  })

  it('stops listening when it is unmounted', async () => {
    serve({ u1: FINISHED })
    const wrapper = await mountDrawer()
    expect(listeners.size).toBe(1)
    wrapper.unmount()
    expect(listeners.size).toBe(0)
  })
})

describe('DvrEntryDrawer — closing', () => {
  beforeEach(() => serve({ u1: FINISHED }))

  function pressEscape(target: EventTarget = document): void {
    target.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true }))
  }

  it('closes on Escape', async () => {
    const wrapper = await mountDrawer()
    pressEscape()
    expect(wrapper.emitted('close')).toHaveLength(1)
  })

  it('leaves Escape to a text field', async () => {
    const wrapper = await mountDrawer()
    const input = document.createElement('input')
    document.body.append(input)
    pressEscape(input)
    input.remove()
    expect(wrapper.emitted('close')).toBeUndefined()
  })

  it.each(['menu', 'listbox', 'combobox', 'dialog', 'alertdialog'])(
    'leaves Escape to an open %s',
    async (role) => {
      const wrapper = await mountDrawer()
      const overlay = document.createElement('div')
      overlay.setAttribute('role', role)
      const item = document.createElement('button')
      overlay.append(item)
      document.body.append(overlay)
      pressEscape(item)
      overlay.remove()
      expect(wrapper.emitted('close')).toBeUndefined()
    },
  )

  it('closes on Escape pressed inside the drawer, even if its root is a dialog', async () => {
    const wrapper = await mountDrawer()
    const root = document.createElement('div')
    root.className = 'dvr-entry-drawer__root'
    root.setAttribute('role', 'dialog')
    const button = document.createElement('button')
    root.append(button)
    document.body.append(root)
    pressEscape(button)
    root.remove()
    expect(wrapper.emitted('close')).toHaveLength(1)
  })

  it('ignores Escape while it is closed', async () => {
    const wrapper = await mountDrawer({ uuid: null })
    pressEscape()
    expect(wrapper.emitted('close')).toBeUndefined()
  })

  it('ignores other keys', async () => {
    const wrapper = await mountDrawer()
    document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Enter', bubbles: true }))
    expect(wrapper.emitted('close')).toBeUndefined()
  })
})
