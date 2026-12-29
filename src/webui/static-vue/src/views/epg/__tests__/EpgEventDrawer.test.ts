// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/*
 * EpgEventDrawer — action order. ActionMenu overflows from the end
 * of its `actions` array, so the array order is the overflow
 * priority: the DVR state action (Record / Stop / Delete) sits right
 * after Play, and the browse-only Other showings comes last. Also
 * that Record asks before it records a completed programme again.
 * The ActionMenu is stubbed so the test reads the array it receives
 * and runs its handlers directly.
 */
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { enableAutoUnmount, flushPromises, mount } from '@vue/test-utils'
import { createTestingPinia } from '@pinia/testing'
import EpgEventDrawer, { type EpgEventDetail } from '../EpgEventDrawer.vue'
import { apiCall } from '@/api/client'
import { useDvrConfigStore, type DvrConfigEntry } from '@/stores/dvrConfig'
import type { ActionDef } from '@/types/action'
import {
  TOOLTIP_DIRECTIVE_STUB,
  makeDrawerStub,
} from '@/components/__tests__/__helpers__/idnodeEditorTestUtils'

vi.mock('@/api/client', () => ({
  apiCall: vi.fn(async () => ({})),
}))
const ask = vi.hoisted(() => vi.fn(async () => true))
vi.mock('@/composables/useConfirmDialog', () => ({
  useConfirmDialog: () => ({ ask }),
}))
vi.mock('@/composables/useToastNotify', () => ({
  useToastNotify: () => ({ error: vi.fn(), warn: vi.fn(), success: vi.fn() }),
}))
vi.mock('@/composables/useDvrEditor', () => ({
  useDvrEditor: () => ({ open: vi.fn() }),
}))
vi.mock('@/composables/useVideoPlayer', () => ({
  useVideoPlayer: () => ({ open: vi.fn() }),
}))

enableAutoUnmount(afterEach)

const ACTION_MENU_STUB = {
  name: 'ActionMenu',
  props: ['actions'],
  template: '<div/>',
}

const DEFAULT_PROFILE: DvrConfigEntry = { key: 'a', val: '(Default profile)' }

function mountDrawer(
  event: EpgEventDetail,
  { dvr = true, profiles = [DEFAULT_PROFILE] }: { dvr?: boolean; profiles?: DvrConfigEntry[] } = {},
) {
  const pinia = createTestingPinia({
    createSpy: vi.fn,
    initialState: {
      access: { data: { dvr } },
      dvrConfig: { entries: profiles },
    },
  })
  /* The drawer chains `.then` on `ensure()` when an event opens. */
  vi.mocked(useDvrConfigStore(pinia).ensure).mockResolvedValue(undefined)
  return mount(EpgEventDrawer, {
    props: { event },
    global: {
      plugins: [pinia],
      directives: { tooltip: TOOLTIP_DIRECTIVE_STUB },
      stubs: {
        Drawer: makeDrawerStub({ withHeader: true }),
        ActionMenu: ACTION_MENU_STUB,
        ChannelLogo: true,
        KodiText: true,
        PlayProfileDialog: true,
        EpgRelatedDialog: true,
      },
    },
  })
}

function actionsOf(wrapper: ReturnType<typeof mountDrawer>): ActionDef[] {
  return wrapper.findComponent({ name: 'ActionMenu' }).props('actions') as ActionDef[]
}

function actionIds(wrapper: ReturnType<typeof mountDrawer>): string[] {
  return actionsOf(wrapper).map((a) => a.id)
}

function makeEvent(startOffset: number, overrides: Partial<EpgEventDetail> = {}): EpgEventDetail {
  const now = Math.floor(Date.now() / 1000)
  return {
    eventId: 1,
    title: 'News',
    channelName: 'One',
    channelUuid: 'ch-1',
    start: now + startOffset,
    stop: now + startOffset + 3600,
    ...overrides,
  }
}

const live = (overrides: Partial<EpgEventDetail> = {}) => makeEvent(-600, overrides)
const future = (overrides: Partial<EpgEventDetail> = {}) => makeEvent(3600, overrides)

describe('EpgEventDrawer action order', () => {
  it('live, no DVR entry: Play, Record, Autorec, Other showings', () => {
    expect(actionIds(mountDrawer(live()))).toEqual(['play', 'record', 'autorec', 'showings'])
  })

  it('future, no DVR entry: Record, Autorec, Other showings', () => {
    expect(actionIds(mountDrawer(future()))).toEqual(['record', 'autorec', 'showings'])
  })

  it('recording: Play, Stop, Autorec, View DVR entry, Other showings', () => {
    const w = mountDrawer(live({ dvrState: 'recording', dvrUuid: 'dvr-1' }))
    expect(actionIds(w)).toEqual(['play', 'stop', 'autorec', 'view', 'showings'])
  })

  it('scheduled, future: Delete, Autorec, View DVR entry, Other showings', () => {
    const w = mountDrawer(future({ dvrState: 'scheduled', dvrUuid: 'dvr-1' }))
    expect(actionIds(w)).toEqual(['delete', 'autorec', 'view', 'showings'])
  })

  it('completed, past: Play, Record, Autorec, View DVR entry, Other showings', () => {
    const w = mountDrawer(makeEvent(-7200, { dvrState: 'completed', dvrUuid: 'dvr-1' }))
    expect(actionIds(w)).toEqual(['play', 'record', 'autorec', 'view', 'showings'])
  })

  /* A finished entry while its programme is still on air, for example
   * after Stop recording, keeps Record. */
  it.each(['completed', 'completedError', 'completedWarning', 'completedRerecord'])(
    '%s, live: Play, Record, Autorec, View DVR entry, Other showings',
    (dvrState) => {
      const w = mountDrawer(live({ dvrState, dvrUuid: 'dvr-1' }))
      expect(actionIds(w)).toEqual(['play', 'record', 'autorec', 'view', 'showings'])
    }
  )

  it('no recorder access: Play, Other showings', () => {
    expect(actionIds(mountDrawer(live(), { dvr: false }))).toEqual(['play', 'showings'])
  })
})

const RECORD_AGAIN = 'This programme has already been recorded. Record it again?'

/* Press Record and return what it sent to create_by_event, or
 * undefined when it sent nothing. The profile list settles first, as
 * it has by the time a user clicks. */
async function pressRecord(wrapper: ReturnType<typeof mountDrawer>): Promise<unknown> {
  await flushPromises()
  await actionsOf(wrapper)
    .find((a) => a.id === 'record')
    ?.onClick?.()
  await flushPromises()
  return vi.mocked(apiCall).mock.calls.find((c) => c[0] === 'dvr/entry/create_by_event')?.[1]
}

describe('EpgEventDrawer Record confirmation', () => {
  beforeEach(() => {
    ask.mockReset()
    vi.mocked(apiCall).mockClear()
  })

  it('completed: asks first, Yes records and closes the drawer', async () => {
    const w = mountDrawer(live({ dvrState: 'completed', dvrUuid: 'dvr-1' }))
    expect(await pressRecord(w)).toEqual({ event_id: 1, config_uuid: 'a' })
    expect(ask).toHaveBeenCalledWith(RECORD_AGAIN)
    expect(w.emitted('close')).toHaveLength(1)
  })

  it('completed: No sends nothing and keeps the drawer open', async () => {
    ask.mockResolvedValueOnce(false)
    const w = mountDrawer(live({ dvrState: 'completed', dvrUuid: 'dvr-1' }))
    expect(await pressRecord(w)).toBeUndefined()
    expect(ask).toHaveBeenCalledWith(RECORD_AGAIN)
    expect(w.emitted('close')).toBeUndefined()
  })

  /* No DVR entry, or a failed or missed one. */
  it.each([undefined, 'completedError', 'completedWarning', 'completedRerecord'])(
    'dvrState %s: records without asking',
    async (dvrState) => {
      const w = mountDrawer(live(dvrState ? { dvrState, dvrUuid: 'dvr-1' } : {}))
      expect(await pressRecord(w)).toEqual({ event_id: 1, config_uuid: 'a' })
      expect(ask).not.toHaveBeenCalled()
    }
  )
})

describe('EpgEventDrawer Classification episode', () => {
  function classificationGroup(wrapper: ReturnType<typeof mountDrawer>) {
    return wrapper
      .findAll('.epg-event-drawer__group')
      .find((g) => g.find('.epg-event-drawer__group-title').text() === 'Classification')
  }

  it('shows formatted episode as the first row in Classification', () => {
    const w = mountDrawer(
      future({
        seasonNumber: 2,
        episodeNumber: 7,
        episodeCount: 12,
        partNumber: 1,
        partCount: 2,
        copyright_year: 2025,
      }),
    )
    const group = classificationGroup(w)
    expect(group).toBeDefined()
    const rows = group!.findAll('.ifld')
    expect(rows[0].find('.ifld__label').text()).toBe('Episode')
    expect(rows[0].find('.ifld__value').text()).toBe('S02E07/12 P1/2')
  })

  it('shows Classification when only episode metadata is present', () => {
    const w = mountDrawer(future({ seasonNumber: 3, episodeNumber: 4 }))
    const group = classificationGroup(w)
    expect(group).toBeDefined()
    const rows = group!.findAll('.ifld')
    expect(rows).toHaveLength(1)
    expect(rows[0].find('.ifld__label').text()).toBe('Episode')
    expect(rows[0].find('.ifld__value').text()).toBe('S03E04')
  })

  it('falls back to episodeOnscreen when numeric fields are absent', () => {
    const w = mountDrawer(future({ episodeOnscreen: 's05.e09' }))
    const group = classificationGroup(w)
    expect(group).toBeDefined()
    expect(group!.find('.ifld__value').text()).toBe('s05.e09')
  })

  it('hides Classification when no episode or classification metadata exists', () => {
    const w = mountDrawer(future())
    expect(classificationGroup(w)).toBeUndefined()
  })
})
