// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/*
 * TableView — hand-offs from the command palette and the filters
 * they turn into.
 *
 * The server compiles the EPG channelName filter and the title
 * search as caseless, unanchored regexes. These tests pin down that
 * an exact channel pick goes out as the server's exact `channel`
 * param (never as a channelName regex that would also match
 * "CT 1 HD"), and that a title taken from a known event is
 * regex-escaped for the server while the Search Title box keeps
 * the raw text.
 *
 * Also the rows of a title search: they are a fetch of their own,
 * kept out of the event list, fetched again when the server has
 * news, and the drawer opens on them whether the list holds them or
 * not.
 *
 * `useEpgViewState` is replaced by a minimal fake, `apiCall` and
 * vue-router's `useRoute` are mocked, and the heavy children
 * (DataGrid, EpgTableOptions, the drawer) are stubbed. The DataGrid
 * stub exposes its props and re-emits `filter` / row-group events
 * so the tests drive the same paths the real grid does.
 */
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { computed, defineComponent, type DirectiveBinding, h, nextTick, ref } from 'vue'
import { flushPromises, mount, type VueWrapper } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import type { ChannelRow, EpgRow } from '@/composables/useEpgViewState'
import type { EpgViewOptions } from '@/views/epg/epgViewOptions'
import type { FilterDef } from '@/types/grid'

const mocks = vi.hoisted(() => ({
  routeQuery: null as unknown as Record<string, unknown>,
  apiCall: vi.fn(),
  confirmAsk: vi.fn(),
  /* What the Table does when a cluster's sentinel row scrolls
   * into view. A test calls it to load the next page. */
  clusterSentinelSeen: (() => {}) as (key: string) => void,
}))

vi.mock('vue-router', async () => {
  const { reactive: vueReactive } = await import('vue')
  mocks.routeQuery = vueReactive({})
  return { useRoute: () => ({ query: mocks.routeQuery }) }
})

vi.mock('@/api/client', () => ({ apiCall: mocks.apiCall }))

vi.mock('@/composables/useConfirmDialog', () => ({
  useConfirmDialog: () => ({ ask: mocks.confirmAsk }),
}))

vi.mock('@/composables/useClusterPagingObserver', () => ({
  useClusterPagingObserver: (onIntersect: (key: string) => void) => {
    mocks.clusterSentinelSeen = onIntersect
    return { ensureObserver: () => {}, bind: () => {}, destroy: () => {} }
  },
}))

vi.mock('@/composables/useToastNotify', () => ({
  useToastNotify: () => ({ success: vi.fn(), error: vi.fn(), warn: vi.fn(), info: vi.fn() }),
}))

let fakeState: ReturnType<typeof makeFakeState>

vi.mock('@/composables/useEpgViewState', () => ({
  useEpgViewState: () => fakeState,
}))

import TableView from '../TableView.vue'
import { useAccessStore } from '@/stores/access'

const CHANNELS: ChannelRow[] = [
  { uuid: 'u-ct1', name: 'CT 1', number: 1 },
  { uuid: 'u-ct1hd', name: 'CT 1 HD', number: 2 },
]

function defaultViewOptions(): EpgViewOptions {
  return {
    tagFilter: { tag: null },
    channelDisplay: { logo: true, name: true, number: false },
    channelSort: 'number',
    tooltipMode: 'off',
    density: { timeline: 'default', magazine: 'default' },
    dvrOverlay: 'event',
    dvrOverlayShowDisabled: false,
    progressDisplay: 'bar',
    progressColoured: false,
    stickyTitles: true,
    darkChannelBackground: false,
    columnVisibility: {},
    groupField: null,
    groupOrder: 'ASC',
    titleSearchMode: 'title',
    timeWindow: 'all',
    genre: [],
    newOnly: false,
    durationMinMinutes: null,
    durationMaxMinutes: null,
  }
}

function makeFakeState(opts: { viewOptions?: Partial<EpgViewOptions> } = {}) {
  const viewOptions = ref<EpgViewOptions>({ ...defaultViewOptions(), ...opts.viewOptions })
  const defaults = defaultViewOptions()
  const channels = ref<ChannelRow[]>(CHANNELS)
  const events = ref<EpgRow[]>([])
  /* The drawer state as the real composable keeps it: the open id,
   * resolved in `events`. */
  const selectedEventId = ref<number | null>(null)
  return {
    trackStart: computed(() => 1_700_000_000),
    trackEnd: computed(() => 1_700_000_000 + 14 * 86400),
    loadedDays: ref(new Set<number>()),
    loadingDays: ref(new Set<number>()),
    ensureDaysLoaded: vi.fn(),
    saveLastView: vi.fn(),
    channels,
    channelsLoading: ref(false),
    channelsError: ref<Error | null>(null),
    events,
    filteredChannels: computed(() => channels.value),
    tags: computed(() => []),
    loading: computed(() => false),
    error: computed(() => null),
    eventsTotalCount: ref(0),
    refreshMatchedCount: vi.fn(),
    loadPage: vi.fn(),
    selectedEvent: computed(
      () => events.value.find((e) => e.eventId === selectedEventId.value) ?? null,
    ),
    selectedEventId,
    eventsNews: ref(0),
    toggleDrawer: vi.fn((ev: { eventId: number }) => {
      selectedEventId.value = selectedEventId.value === ev.eventId ? null : ev.eventId
    }),
    closeDrawer: vi.fn(() => {
      selectedEventId.value = null
    }),
    viewOptions,
    setViewOptions: vi.fn((next: EpgViewOptions) => {
      viewOptions.value = next
    }),
    currentDefaults: computed(() => defaults),
  }
}

/* v-tooltip stub that keeps the tooltip text in data-tooltip, so
 * tests can read what a hover would show. */
function keepTooltip(el: HTMLElement, binding: DirectiveBinding<string>): void {
  el.dataset.tooltip = binding.value ?? ''
}
const tooltipStub = { mounted: keepTooltip, updated: keepTooltip }

/* DataGrid stub — renders the toolbar-right slot and the empty
 * slot, and keeps the props for assertions. */
const DataGridStub = defineComponent({
  name: 'DataGrid',
  props: {
    entries: { type: Array, default: () => [] },
    filters: { type: Object, default: () => ({}) },
    total: { type: Number, default: 0 },
    loading: { type: Boolean, default: false },
  },
  emits: ['filter', 'row-click', 'rowgroup-expand', 'rowgroup-collapse'],
  setup(props, { slots }) {
    return () =>
      h('div', { class: 'data-grid-stub' }, [
        h('div', { class: 'toolbar-right' }, slots.toolbarRight?.()),
        props.entries.length === 0
          ? h('div', { class: 'empty' }, slots.empty?.())
          : h('div', { class: 'rows' }, String(props.entries.length)),
      ])
  },
})

function mountTable(query: Record<string, string> = {}): VueWrapper {
  for (const k of Object.keys(mocks.routeQuery)) delete mocks.routeQuery[k]
  Object.assign(mocks.routeQuery, query)
  return mount(TableView, {
    global: {
      stubs: {
        DataGrid: DataGridStub,
        SearchInput: true,
        Select: true,
        Popover: true,
        EpgTableOptions: true,
        EpgEventDrawer: true,
        LiveTvButton: true,
      },
      directives: { tooltip: tooltipStub },
    },
  })
}

type LoadPageArgs = { filter?: FilterDef[]; extraParams?: Record<string, unknown> }

function lastLoadPage(): LoadPageArgs {
  const calls = fakeState.loadPage.mock.calls
  expect(calls.length).toBeGreaterThan(0)
  return calls[calls.length - 1][0] as LoadPageArgs
}

function epgGridCalls(): Record<string, unknown>[] {
  return mocks.apiCall.mock.calls
    .filter((c) => c[0] === 'epg/events/grid')
    .map((c) => c[1] as Record<string, unknown>)
}

beforeEach(() => {
  setActivePinia(createPinia())
  useAccessStore().data = { dvr: true } as never
  mocks.apiCall.mockReset()
  mocks.apiCall.mockResolvedValue({ entries: [], totalCount: 0 })
  mocks.confirmAsk.mockReset()
  mocks.confirmAsk.mockResolvedValue(false)
  fakeState = makeFakeState()
})

describe('TableView — channel hand-off (?channel=<uuid>)', () => {
  it('sends the exact channel param, not a channelName regex', async () => {
    const wrapper = mountTable({ channel: 'u-ct1' })
    await flushPromises()
    const args = lastLoadPage()
    expect(args.extraParams?.channel).toBe('u-ct1')
    expect(args.filter?.some((f) => f.field === 'channelName') ?? false).toBe(false)
    /* The Channel funnel shows the channel's name, not the uuid. */
    const grid = wrapper.findComponent(DataGridStub)
    const filters = grid.props('filters') as Record<string, { value: unknown }>
    expect(filters.channelName.value).toBe('CT 1')
  })

  it('keeps the exact pick when another funnel is applied with the name unchanged', async () => {
    const wrapper = mountTable({ channel: 'u-ct1' })
    await flushPromises()
    const grid = wrapper.findComponent(DataGridStub)
    grid.vm.$emit('filter', {
      filters: {
        channelName: { value: 'CT 1' },
        episodeOnscreen: { value: 'S01' },
      },
    })
    await flushPromises()
    const args = lastLoadPage()
    expect(args.extraParams?.channel).toBe('u-ct1')
    expect(args.filter?.some((f) => f.field === 'channelName') ?? false).toBe(false)
  })

  it('turns into a free-text channel filter when the funnel text changes', async () => {
    const wrapper = mountTable({ channel: 'u-ct1' })
    await flushPromises()
    const grid = wrapper.findComponent(DataGridStub)
    grid.vm.$emit('filter', { filters: { channelName: { value: 'CT' } } })
    await flushPromises()
    const args = lastLoadPage()
    expect(args.extraParams?.channel).toBeUndefined()
    expect(args.filter).toContainEqual({ field: 'channelName', type: 'string', value: 'CT' })
  })

  it('shows only rows of the picked channel', async () => {
    fakeState.events.value = [
      { eventId: 1, channelUuid: 'u-ct1', channelName: 'CT 1', title: 'A' },
      { eventId: 2, channelUuid: 'u-ct1hd', channelName: 'CT 1 HD', title: 'B' },
    ]
    const wrapper = mountTable({ channel: 'u-ct1' })
    await flushPromises()
    const entries = wrapper.findComponent(DataGridStub).props('entries') as EpgRow[]
    expect(entries.map((e) => e.eventId)).toEqual([1])
  })

  /* The server ignores a `channel` it does not know and returns
   * every channel, which the exact filter would hide. */
  function channelList(keys: string[]) {
    mocks.apiCall.mockImplementation((path: string) =>
      Promise.resolve(
        path === 'channel/list'
          ? { entries: keys.map((key) => ({ key, val: key })) }
          : { entries: [], totalCount: 0 },
      ),
    )
  }

  it('drops a pick of a channel the server does not know', async () => {
    channelList(['u-ct1', 'u-ct1hd'])
    const wrapper = mountTable({ channel: 'u-deleted' })
    await flushPromises()
    expect(mocks.apiCall).toHaveBeenCalledWith('channel/list')
    expect(lastLoadPage().extraParams?.channel).toBeUndefined()
    const filters = wrapper.findComponent(DataGridStub).props('filters') as Record<
      string,
      { value: unknown }
    >
    expect(filters.channelName.value).toBeNull()
  })

  it('keeps a pick of a disabled channel', async () => {
    channelList(['u-ct1', 'u-ct1hd', 'u-off'])
    mountTable({ channel: 'u-off' })
    await flushPromises()
    expect(lastLoadPage().extraParams?.channel).toBe('u-off')
  })

  it('fetches a channel cluster by uuid when grouped by channel', async () => {
    fakeState = makeFakeState({ viewOptions: { groupField: 'channelName' } })
    const wrapper = mountTable()
    await flushPromises()
    mocks.apiCall.mockClear()
    wrapper.findComponent(DataGridStub).vm.$emit('rowgroup-expand', 'CT 1')
    await flushPromises()
    const calls = epgGridCalls()
    expect(calls).toHaveLength(1)
    expect(calls[0].channel).toBe('u-ct1')
    const filter = JSON.parse(calls[0].filter as string) as FilterDef[]
    expect(filter.some((f) => f.field === 'channelName')).toBe(false)
  })
})

describe('TableView — the pages of a channel cluster', () => {
  /* Channel CT 1 has 150 programmes on the server, half an hour
   * each. The fake server answers a cluster page as the EPG
   * endpoint does: start ascending, a `start` filter matched
   * inclusively, then the row offset and the limit. */
  let server: EpgRow[]

  function serveCluster(): void {
    mocks.apiCall.mockImplementation((path: string, params: Record<string, unknown>) => {
      if (path !== 'epg/events/grid' || params.channel !== 'u-ct1') {
        return Promise.resolve({ entries: [], totalCount: 0 })
      }
      const filter = JSON.parse(String(params.filter ?? '[]')) as FilterDef[]
      const from = filter
        .filter((f) => f.field === 'start' && f.comparison === 'gt')
        .reduce((a, f) => Math.max(a, Number(f.value)), -Infinity)
      const rows = server.filter((e) => (e.start ?? 0) >= from)
      const offset = Number(params.start ?? 0)
      return Promise.resolve({
        entries: rows.slice(offset, offset + Number(params.limit)),
        totalCount: rows.length,
      })
    })
  }

  beforeEach(() => {
    server = Array.from({ length: 150 }, (_, i) => ({
      eventId: 1000 + i,
      channelUuid: 'u-ct1',
      channelName: 'CT 1',
      title: `Programme ${i}`,
      start: 1_700_000_000 + i * 1800,
      stop: 1_700_001_800 + i * 1800,
    }))
    fakeState = makeFakeState({ viewOptions: { groupField: 'channelName' } })
    serveCluster()
  })

  async function expandCt1(): Promise<VueWrapper> {
    const wrapper = mountTable()
    await flushPromises()
    wrapper.findComponent(DataGridStub).vm.$emit('rowgroup-expand', 'CT 1')
    await flushPromises()
    return wrapper
  }

  it('loads every programme when one of the first page went away before the next page', async () => {
    await expandCt1()
    expect(fakeState.events.value).toHaveLength(100)
    /* The 11th programme ended. Every later one moves up a place
     * on the server, the 101st into the 100th. */
    server.splice(10, 1)
    mocks.clusterSentinelSeen('CT 1')
    await flushPromises()
    const ids = new Set(fakeState.events.value.map((e) => e.eventId))
    expect(server.filter((e) => !ids.has(e.eventId))).toEqual([])
    expect(ids.has(1100)).toBe(true)
  })

  it('asks for the next page from the start of the last row it has', async () => {
    await expandCt1()
    mocks.apiCall.mockClear()
    mocks.clusterSentinelSeen('CT 1')
    await flushPromises()
    const calls = epgGridCalls()
    expect(calls).toHaveLength(1)
    expect(calls[0].start).toBe(0)
    expect(calls[0].limit).toBe(101)
    const filter = JSON.parse(calls[0].filter as string) as FilterDef[]
    expect(filter).toContainEqual({
      field: 'start',
      type: 'numeric',
      value: String(server[99].start),
      comparison: 'gt',
    })
  })
})

describe('TableView — title hand-off (?title=<title>)', () => {
  it('escapes the title for the server and shows it raw in Search Title', async () => {
    const wrapper = mountTable({ title: 'Afrika z výšky (S1, E3)' })
    await flushPromises()
    const titleCalls = epgGridCalls().filter((p) => 'title' in p)
    expect(titleCalls.length).toBeGreaterThan(0)
    expect(titleCalls[titleCalls.length - 1].title).toBe(String.raw`Afrika z výšky \(S1, E3\)`)
    /* Inline and phone-popover Search Title boxes share the model. */
    const box = wrapper.findComponent({ name: 'SearchInput' })
    expect(box.props('modelValue')).toBe('Afrika z výšky (S1, E3)')
  })

  it('a title the user types stays a regex', async () => {
    const wrapper = mountTable({ title: 'News (Late)' })
    await flushPromises()
    mocks.apiCall.mockClear()
    wrapper.findComponent(DataGridStub).vm.$emit('filter', {
      filters: { title: { value: '^News' } },
    })
    await flushPromises()
    const titleCalls = epgGridCalls().filter((p) => 'title' in p)
    expect(titleCalls[titleCalls.length - 1].title).toBe('^News')
  })

  it('a channel hand-off replaces an earlier title hand-off', async () => {
    mountTable({ title: 'News (Late)' })
    await flushPromises()
    mocks.routeQuery.channel = 'u-ct1'
    await flushPromises()
    const args = lastLoadPage()
    expect(args.extraParams?.channel).toBe('u-ct1')
  })
})

describe('TableView — Create AutoRec channel and count', () => {
  function autorecCreateConf(): Record<string, unknown> | undefined {
    const call = mocks.apiCall.mock.calls.find((c) => c[0] === 'dvr/autorec/create')
    return call ? (JSON.parse((call[1] as { conf: string }).conf) as Record<string, unknown>) : undefined
  }

  function lastCountCall(): Record<string, unknown> | undefined {
    const calls = epgGridCalls().filter((p) => p.limit === 0)
    return calls[calls.length - 1]
  }

  async function applyChannelFunnel(wrapper: VueWrapper, text: string, title?: string) {
    const filters: Record<string, { value: string }> = { channelName: { value: text } }
    if (title) filters.title = { value: title }
    wrapper.findComponent(DataGridStub).vm.$emit('filter', { filters })
    await flushPromises()
  }

  it('an exact channel name in the funnel becomes the rule channel (uuid)', async () => {
    fakeState = makeFakeState({ viewOptions: { timeWindow: 'today' } })
    mocks.apiCall.mockImplementation((path: string, params?: Record<string, unknown>) =>
      Promise.resolve(
        path === 'epg/events/grid' && params?.limit === 0
          ? { entries: [], totalCount: 222 }
          : { entries: [], totalCount: 0 },
      ),
    )
    mocks.confirmAsk.mockResolvedValue(true)
    const wrapper = mountTable()
    await flushPromises()
    await applyChannelFunnel(wrapper, 'CT 1')
    await wrapper.find('.epg-table-grid__autorec').trigger('click')
    await flushPromises()

    /* Count query = the rule's query: exact channel, no time window. */
    const count = lastCountCall()
    expect(count?.channel).toBe('u-ct1')
    expect(count?.filter).toBeUndefined()
    const summary = mocks.confirmAsk.mock.calls[0][0] as string
    expect(summary).toContain('Channel: CT 1')
    expect(summary).toContain('222')
    expect(autorecCreateConf()?.channel).toBe('u-ct1')
  })

  it('funnel text that is not one channel name is not saved and does not enable the button', async () => {
    const wrapper = mountTable()
    await flushPromises()
    await applyChannelFunnel(wrapper, 'CT')
    const button = wrapper.find('.epg-table-grid__autorec')
    expect(button.attributes('disabled')).toBeDefined()
  })

  it('the disabled button says why a partial channel alone is not enough', async () => {
    const wrapper = mountTable()
    await flushPromises()
    const button = wrapper.find('.epg-table-grid__autorec')
    expect(button.attributes('data-tooltip')).toContain('Set at least one filter')
    await applyChannelFunnel(wrapper, 'CT')
    expect(button.attributes('disabled')).toBeDefined()
    expect(button.attributes('data-tooltip')).toContain('not an exact channel name')
    expect(button.attributes('data-tooltip')).not.toContain('Set at least one filter')
  })

  it('with a title, a partial channel is reported as unsaved and left out of the rule', async () => {
    mocks.confirmAsk.mockResolvedValue(true)
    const wrapper = mountTable()
    await flushPromises()
    await applyChannelFunnel(wrapper, 'CT', 'News')
    await wrapper.find('.epg-table-grid__autorec').trigger('click')
    await flushPromises()
    const summary = mocks.confirmAsk.mock.calls[0][0] as string
    expect(summary).toContain("Active filter can't be saved (not an exact channel name)")
    const conf = autorecCreateConf()
    expect(conf?.title).toBe('News')
    expect(conf?.channel).toBeUndefined()
    const count = lastCountCall()
    expect(count?.title).toBe('News')
    expect(count?.channel).toBeUndefined()
  })

  it('an exact pick from a hand-off rides into the rule as its uuid', async () => {
    mocks.confirmAsk.mockResolvedValue(true)
    const wrapper = mountTable({ channel: 'u-ct1hd' })
    await flushPromises()
    await wrapper.find('.epg-table-grid__autorec').trigger('click')
    await flushPromises()
    const summary = mocks.confirmAsk.mock.calls[0][0] as string
    expect(summary).toContain('Channel: CT 1 HD')
    expect(autorecCreateConf()?.channel).toBe('u-ct1hd')
  })

  it('leaves the count sentence out when the count request fails', async () => {
    mocks.apiCall.mockImplementation((path: string, params?: Record<string, unknown>) =>
      path === 'epg/events/grid' && params?.limit === 0
        ? Promise.reject(new Error('boom'))
        : Promise.resolve({ entries: [], totalCount: 0 }),
    )
    const wrapper = mountTable()
    await flushPromises()
    await applyChannelFunnel(wrapper, 'CT 1')
    await wrapper.find('.epg-table-grid__autorec').trigger('click')
    await flushPromises()
    const summary = mocks.confirmAsk.mock.calls[0][0] as string
    expect(summary).not.toContain('Currently this will match')
    expect(summary).toContain('Are you sure?')
  })
})

describe('TableView — empty state', () => {
  const GRABBERS = "Make sure your network's EPG grabbers are configured"

  function emptyText(wrapper: VueWrapper): string {
    return wrapper.find('.empty').text()
  }

  it('blames the EPG grabbers only when no filter is set', async () => {
    const wrapper = mountTable()
    await flushPromises()
    expect(emptyText(wrapper)).toContain(GRABBERS)
    expect(wrapper.find('.epg-table-grid__clear-filters').exists()).toBe(false)
  })

  it('a persisted global filter (New only) gets the no-match text and Clear filters', async () => {
    fakeState = makeFakeState({ viewOptions: { newOnly: true } })
    const wrapper = mountTable()
    await flushPromises()
    expect(emptyText(wrapper)).toContain('No events match the current filter.')
    expect(emptyText(wrapper)).not.toContain(GRABBERS)
    expect(wrapper.find('.epg-table-grid__clear-filters').exists()).toBe(true)
  })

  it('counts the tag, genre, duration and time window as filters too', async () => {
    const cases: Partial<EpgViewOptions>[] = [
      { tagFilter: { tag: 'tag-1' } },
      { genre: [0x10] },
      { durationMinMinutes: 30 },
      { durationMaxMinutes: 60 },
      { timeWindow: 'now' },
    ]
    for (const viewOptions of cases) {
      fakeState = makeFakeState({ viewOptions })
      const wrapper = mountTable()
      await flushPromises()
      expect(emptyText(wrapper)).toContain('No events match the current filter.')
      wrapper.unmount()
    }
  })

  it('Clear filters drops global and column filters but keeps display options', async () => {
    fakeState = makeFakeState({
      viewOptions: {
        newOnly: true,
        tagFilter: { tag: 'tag-1' },
        genre: [0x10],
        durationMinMinutes: 30,
        timeWindow: 'today',
        columnVisibility: { summary: false },
        progressDisplay: 'pie',
      },
    })
    const wrapper = mountTable({ title: 'News (Late)' })
    await flushPromises()
    await wrapper.find('.epg-table-grid__clear-filters').trigger('click')
    await flushPromises()
    const vo = fakeState.viewOptions.value
    expect(vo).toMatchObject({
      newOnly: false,
      tagFilter: { tag: null },
      genre: [],
      durationMinMinutes: null,
      durationMaxMinutes: null,
      timeWindow: 'all',
      columnVisibility: { summary: false },
      progressDisplay: 'pie',
    })
    expect(wrapper.findComponent({ name: 'SearchInput' }).props('modelValue')).toBe('')
    expect(emptyText(wrapper)).toContain(GRABBERS)
  })

  it('shows Loading while a filtered load is still running', async () => {
    fakeState = makeFakeState({ viewOptions: { newOnly: true } })
    fakeState.loading = computed(() => true)
    const wrapper = mountTable()
    await flushPromises()
    expect(emptyText(wrapper)).toContain('Loading events…')
    expect(wrapper.find('.epg-table-grid__clear-filters').exists()).toBe(false)
  })

  it('shows Loading, not the no-match text, while a column-filtered load is running', async () => {
    fakeState.loading = computed(() => true)
    const wrapper = mountTable({ channel: 'u-ct1' })
    await flushPromises()
    expect(emptyText(wrapper)).toContain('Loading events…')
    expect(emptyText(wrapper)).not.toContain('No events match the current filter.')
    expect(wrapper.find('.epg-table-grid__clear-filters').exists()).toBe(false)
  })
})

describe('TableView — title search rows', () => {
  /* What the server answers a title search with. A test changes it
   * to stand for news on the server. */
  let found: EpgRow[]

  const LATE_FILM = { eventId: 900, channelUuid: 'u-ct1', channelName: 'CT 1', title: 'Late Film' }

  function titleQueries(): Record<string, unknown>[] {
    return epgGridCalls().filter((p) => p.title !== undefined)
  }

  function rowsOf(wrapper: VueWrapper): EpgRow[] {
    return wrapper.findComponent(DataGridStub).props('entries') as EpgRow[]
  }

  function drawerEvent(wrapper: VueWrapper): EpgRow | null {
    return wrapper.findComponent({ name: 'EpgEventDrawer' }).props('event') as EpgRow | null
  }

  async function click(wrapper: VueWrapper, row: EpgRow): Promise<void> {
    wrapper.findComponent(DataGridStub).vm.$emit('row-click', row)
    await nextTick()
  }

  /* The composable tells of a change on the server. The wait covers
   * the debounce of the rerun. */
  async function news(): Promise<void> {
    fakeState.eventsNews.value += 1
    await vi.advanceTimersByTimeAsync(300)
  }

  /* The same, and the answer of the rerun is in. */
  async function newsAnswered(): Promise<void> {
    await news()
    await flushPromises()
  }

  /* From here on a title query waits until the test answers it.
   * The list holds them in the order they were sent. */
  interface HeldQuery {
    title: unknown
    answer: (rows: EpgRow[]) => void
  }
  function holdTitleQueries(): HeldQuery[] {
    const held: HeldQuery[] = []
    mocks.apiCall.mockImplementation((path: string, params: Record<string, unknown>) => {
      if (path !== 'epg/events/grid' || params?.title === undefined) {
        return Promise.resolve({ entries: [], totalCount: 0 })
      }
      return new Promise((resolve) => {
        held.push({
          title: params.title,
          answer: (rows) => resolve({ entries: rows, totalCount: rows.length }),
        })
      })
    })
    return held
  }

  async function mountSearch(): Promise<VueWrapper> {
    const wrapper = mountTable({ title: 'Late Film' })
    await flushPromises()
    return wrapper
  }

  beforeEach(() => {
    vi.useFakeTimers()
    found = [LATE_FILM]
    mocks.apiCall.mockImplementation((path: string, params: Record<string, unknown>) =>
      Promise.resolve(
        path === 'epg/events/grid' && params?.title !== undefined
          ? { entries: found, totalCount: found.length }
          : { entries: [], totalCount: 0 },
      ),
    )
  })

  afterEach(() => {
    vi.useRealTimers()
  })

  it('keeps the search rows out of the event list', async () => {
    /* A refresh sizes its request by the length of that list. */
    const wrapper = await mountSearch()
    expect(rowsOf(wrapper).map((e) => e.eventId)).toEqual([900])
    expect(fakeState.events.value).toEqual([])
  })

  it('opens the drawer on a search row the event list does not hold', async () => {
    const wrapper = await mountSearch()
    await click(wrapper, rowsOf(wrapper)[0])
    expect(fakeState.toggleDrawer).toHaveBeenCalledWith({ eventId: 900 })
    expect(drawerEvent(wrapper)?.eventId).toBe(900)
  })

  it('fetches the search rows again when the server has news', async () => {
    const wrapper = await mountSearch()
    expect(titleQueries()).toHaveLength(1)
    /* A recording was scheduled meanwhile. The event list is left as
     * it is: the news may be for an event it does not hold. */
    found = [{ ...LATE_FILM, dvrState: 'scheduled' }]
    await newsAnswered()
    expect(titleQueries()).toHaveLength(2)
    expect(titleQueries()[1]).toEqual(titleQueries()[0])
    expect(rowsOf(wrapper)[0].dvrState).toBe('scheduled')
  })

  it('shows no loading state for that fetch', async () => {
    const wrapper = await mountSearch()
    const held = holdTitleQueries()
    await news()
    const grid = wrapper.findComponent(DataGridStub)
    expect(held).toHaveLength(1)
    expect(grid.props('loading')).toBe(false)
    expect(rowsOf(wrapper).map((e) => e.eventId)).toEqual([900])
    held[0].answer([LATE_FILM])
    await flushPromises()
    expect(grid.props('loading')).toBe(false)
  })

  it('keeps the rows when that fetch fails and tries again at the next news', async () => {
    const wrapper = await mountSearch()
    let offline = true
    mocks.apiCall.mockImplementation((path: string, params: Record<string, unknown>) => {
      if (path !== 'epg/events/grid' || params?.title === undefined) {
        return Promise.resolve({ entries: [], totalCount: 0 })
      }
      return offline
        ? Promise.reject(new Error('offline'))
        : Promise.resolve({ entries: found, totalCount: found.length })
    })
    await newsAnswered()
    expect(titleQueries()).toHaveLength(2)
    expect(rowsOf(wrapper).map((e) => e.eventId)).toEqual([900])

    offline = false
    found = [{ ...LATE_FILM, dvrState: 'scheduled' }]
    await newsAnswered()
    expect(titleQueries()).toHaveLength(3)
    expect(rowsOf(wrapper)[0].dvrState).toBe('scheduled')
  })

  it('fetches once for a burst of news', async () => {
    await mountSearch()
    fakeState.eventsNews.value += 1
    await vi.advanceTimersByTimeAsync(100)
    fakeState.eventsNews.value += 1
    await vi.advanceTimersByTimeAsync(100)
    await newsAnswered()
    expect(titleQueries()).toHaveLength(2)
  })

  it('does not search on news without a search', async () => {
    mountTable()
    await flushPromises()
    await newsAnswered()
    expect(titleQueries()).toHaveLength(0)
  })

  it('keeps the drawer open on a search row across a rerun and shows its news', async () => {
    const wrapper = await mountSearch()
    await click(wrapper, rowsOf(wrapper)[0])
    found = [{ ...LATE_FILM, dvrState: 'scheduled' }]
    /* A full refresh puts a page into the event list that does not
     * hold the row. */
    fakeState.events.value = []
    fakeState.eventsNews.value += 1
    await nextTick()
    /* Open the whole time, also before the fresh rows are in. */
    expect(drawerEvent(wrapper)?.eventId).toBe(900)
    await vi.advanceTimersByTimeAsync(300)
    await flushPromises()
    expect(drawerEvent(wrapper)?.dvrState).toBe('scheduled')
  })

  it('closes the drawer when the search no longer finds its row', async () => {
    const wrapper = await mountSearch()
    await click(wrapper, rowsOf(wrapper)[0])
    /* An empty answer: the programme is over. */
    found = []
    await newsAnswered()
    expect(rowsOf(wrapper)).toEqual([])
    expect(drawerEvent(wrapper)).toBeNull()
  })

  it('keeps the drawer on an event the search no longer finds while the event list has it', async () => {
    const wrapper = await mountSearch()
    await click(wrapper, rowsOf(wrapper)[0])
    /* Renamed: the search lost it, the loaded page of the guide has
     * it under its new title. The drawer follows the event. */
    fakeState.events.value = [{ ...LATE_FILM, title: 'Early Film' }]
    found = []
    await newsAnswered()
    expect(rowsOf(wrapper)).toEqual([])
    expect(drawerEvent(wrapper)?.title).toBe('Early Film')
  })

  it('still opens an event of the loaded list that is not a search row', async () => {
    const wrapper = await mountSearch()
    fakeState.events.value = [
      { eventId: 5, channelUuid: 'u-ct1', channelName: 'CT 1', title: 'News' },
    ]
    fakeState.toggleDrawer({ eventId: 5 })
    await nextTick()
    expect(drawerEvent(wrapper)?.eventId).toBe(5)
  })

  it('keeps the row objects the server sent unchanged', async () => {
    const wrapper = await mountSearch()
    const rows = rowsOf(wrapper)
    await click(wrapper, rows[0])
    const shown = drawerEvent(wrapper)
    /* The same data in new objects, as every answer of the server is. */
    found = [{ ...LATE_FILM }]
    await newsAnswered()
    expect(titleQueries()).toHaveLength(2)
    expect(rowsOf(wrapper)).toBe(rows)
    expect(drawerEvent(wrapper)).toBe(shown)
  })

  it('keeps the unchanged rows next to a changed one', async () => {
    const other = { eventId: 901, channelUuid: 'u-ct1', channelName: 'CT 1', title: 'Late Film 2' }
    found = [LATE_FILM, other]
    const wrapper = await mountSearch()
    const [first, second] = rowsOf(wrapper)
    found = [{ ...LATE_FILM, dvrState: 'scheduled' }, { ...other }]
    await newsAnswered()
    expect(rowsOf(wrapper)[0]).not.toBe(first)
    expect(rowsOf(wrapper)[0].dvrState).toBe('scheduled')
    expect(rowsOf(wrapper)[1]).toBe(second)
  })

  it('follows a new order of unchanged rows and keeps their objects', async () => {
    const other = { eventId: 901, channelUuid: 'u-ct1', channelName: 'CT 1', title: 'Late Film 2' }
    found = [LATE_FILM, other]
    const wrapper = await mountSearch()
    const [first, second] = rowsOf(wrapper)
    found = [{ ...other }, { ...LATE_FILM }]
    await newsAnswered()
    expect(rowsOf(wrapper)[0]).toBe(second)
    expect(rowsOf(wrapper)[1]).toBe(first)
  })

  it('waits for a search the user started and runs once more after it', async () => {
    const wrapper = await mountSearch()
    /* The user changes the search mode: a new search goes out and is
     * still on its way when the news come. */
    const held = holdTitleQueries()
    fakeState.viewOptions.value = { ...fakeState.viewOptions.value, titleSearchMode: 'fulltext' }
    await flushPromises()
    const sent = held.length
    expect(sent).toBeGreaterThan(0)
    await news()
    /* Not replaced: its loading state and its error stay its own. */
    expect(held).toHaveLength(sent)
    /* Its answer was read before the news. */
    held[sent - 1].answer([LATE_FILM])
    await flushPromises()
    await vi.advanceTimersByTimeAsync(300)
    expect(held).toHaveLength(sent + 1)
    held[sent].answer([{ ...LATE_FILM, dvrState: 'scheduled' }])
    await flushPromises()
    expect(rowsOf(wrapper)[0].dvrState).toBe('scheduled')
  })

  it('runs once more after the first search of a title when news came during it', async () => {
    const held = holdTitleQueries()
    const wrapper = await mountSearch()
    expect(held).toHaveLength(1)
    await news()
    expect(held).toHaveLength(1)
    held[0].answer([LATE_FILM])
    await flushPromises()
    await vi.advanceTimersByTimeAsync(300)
    expect(held).toHaveLength(2)
    held[1].answer([{ ...LATE_FILM, dvrState: 'scheduled' }])
    await flushPromises()
    expect(rowsOf(wrapper)[0].dvrState).toBe('scheduled')
  })

  it('drops a pending rerun when the user starts a search, which is sent after the news', async () => {
    const wrapper = await mountSearch()
    const held = holdTitleQueries()
    /* News, and within the debounce the user types another title. */
    fakeState.eventsNews.value += 1
    await vi.advanceTimersByTimeAsync(100)
    wrapper.findComponent(DataGridStub).vm.$emit('filter', {
      filters: { title: { value: 'News' } },
    })
    await flushPromises()
    expect(held.map((q) => q.title)).toEqual(['News'])
    await vi.advanceTimersByTimeAsync(300)
    held[0].answer([{ eventId: 5, channelUuid: 'u-ct1', channelName: 'CT 1', title: 'News' }])
    await flushPromises()
    await vi.advanceTimersByTimeAsync(300)
    expect(held.map((q) => q.title)).toEqual(['News'])
    expect(rowsOf(wrapper).map((e) => e.eventId)).toEqual([5])
  })

  it('has one title query on its way at a time', async () => {
    const wrapper = await mountSearch()
    const held = holdTitleQueries()
    await news()
    expect(held).toHaveLength(1)
    /* More news while the rerun is on its way. */
    await news()
    await news()
    expect(held).toHaveLength(1)
    held[0].answer([LATE_FILM])
    await flushPromises()
    await vi.advanceTimersByTimeAsync(300)
    /* One more for all the news in between, and its answer is shown. */
    expect(held).toHaveLength(2)
    held[1].answer([{ ...LATE_FILM, dvrState: 'scheduled' }])
    await flushPromises()
    expect(rowsOf(wrapper)[0].dvrState).toBe('scheduled')
    await vi.advanceTimersByTimeAsync(300)
    expect(held).toHaveLength(2)
  })

  it('drops the answer of a rerun when the title was cleared meanwhile', async () => {
    const wrapper = await mountSearch()
    const held = holdTitleQueries()
    await news()
    expect(held).toHaveLength(1)
    wrapper.findComponent(DataGridStub).vm.$emit('filter', { filters: {} })
    await flushPromises()
    held[0].answer([LATE_FILM])
    await flushPromises()
    /* No search rows under an empty search field. */
    expect(rowsOf(wrapper)).toEqual([])
    await vi.advanceTimersByTimeAsync(300)
    expect(held).toHaveLength(1)
  })

  it('drops the answer of a rerun when the title changed meanwhile', async () => {
    const wrapper = await mountSearch()
    const held = holdTitleQueries()
    await news()
    expect(held).toHaveLength(1)
    wrapper.findComponent(DataGridStub).vm.$emit('filter', {
      filters: { title: { value: 'News' } },
    })
    await flushPromises()
    expect(held).toHaveLength(2)
    expect(held[1].title).toBe('News')
    held[1].answer([{ eventId: 5, channelUuid: 'u-ct1', channelName: 'CT 1', title: 'News' }])
    await flushPromises()
    /* The rerun of the old title is answered last. */
    held[0].answer([LATE_FILM])
    await flushPromises()
    expect(rowsOf(wrapper).map((e) => e.eventId)).toEqual([5])
    await vi.advanceTimersByTimeAsync(300)
    expect(held).toHaveLength(2)
  })

  it('does not fetch again when the Table itself adds rows to the event list', async () => {
    /* Grouped by channel with a search on: expanding a group loads
     * its rows into the event list. That is no news from the server. */
    fakeState = makeFakeState({ viewOptions: { groupField: 'channelName' } })
    const groupRow = { eventId: 5, channelUuid: 'u-ct1', channelName: 'CT 1', title: 'News' }
    mocks.apiCall.mockImplementation((path: string, params: Record<string, unknown>) =>
      Promise.resolve(
        path !== 'epg/events/grid'
          ? { entries: [], totalCount: 0 }
          : params?.title !== undefined
            ? { entries: found, totalCount: found.length }
            : { entries: [groupRow], totalCount: 1 },
      ),
    )
    const wrapper = await mountSearch()
    const sent = titleQueries().length
    wrapper.findComponent(DataGridStub).vm.$emit('rowgroup-expand', 'CT 1')
    await flushPromises()
    expect(fakeState.events.value.map((e) => e.eventId)).toContain(5)
    await vi.advanceTimersByTimeAsync(300)
    expect(titleQueries()).toHaveLength(sent)
  })

  it('stops the pending fetch when the view goes away', async () => {
    const wrapper = await mountSearch()
    fakeState.eventsNews.value += 1
    await nextTick()
    wrapper.unmount()
    await vi.advanceTimersByTimeAsync(300)
    expect(titleQueries()).toHaveLength(1)
  })

  it('asks for nothing once the view is gone, also when an answer comes late', async () => {
    const wrapper = await mountSearch()
    const held = holdTitleQueries()
    await news()
    /* More news, so the rerun on its way has a successor waiting. */
    await news()
    expect(held).toHaveLength(1)
    wrapper.unmount()
    held[0].answer([LATE_FILM])
    await flushPromises()
    await vi.advanceTimersByTimeAsync(300)
    expect(held).toHaveLength(1)
  })
})
