// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/*
 * Access entries, stream filters and CA clients apply in the order of
 * their list, which Move up and Move down change, so the views have to
 * show the order the server sends. A sort saved by an older version
 * must not come back. The views, the grid and its store are real, only
 * the table is a stub.
 */
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import type { Component } from 'vue'
import { enableAutoUnmount, flushPromises, mount } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import PrimeVue from 'primevue/config'
import type { ColumnDef } from '@/types/column'
import ConfigCasView from '../ConfigCasView.vue'
import ConfigUsersAccessEntriesView from '../ConfigUsersAccessEntriesView.vue'
import EsfilterAudioView from '../EsfilterAudioView.vue'

const apiCall = vi.hoisted(() => vi.fn())
vi.mock('@/api/client', () => ({ apiCall }))
vi.mock('vue-router', () => ({
  useRoute: () => ({ query: {} }),
  useRouter: () => ({ replace: vi.fn() }),
  onBeforeRouteLeave: vi.fn(),
}))
vi.mock('@/composables/useToastNotify', () => ({ useToastNotify: () => ({}) }))
vi.mock('@/composables/useConfirmDialog', () => ({ useConfirmDialog: () => ({}) }))

enableAutoUnmount(afterEach)

beforeEach(() => {
  setActivePinia(createPinia())
  localStorage.clear()
  apiCall.mockReset().mockResolvedValue({ entries: [], props: [] })
})

describe('lists that apply in order', () => {
  it.each<[string, Component, string, string]>([
    ['access/entry/grid', ConfigUsersAccessEntriesView, 'config-users-access', 'username'],
    ['esfilter/audio/grid', EsfilterAudioView, 'config-stream-audio', 'comment'],
    ['caclient/list', ConfigCasView, 'config-cas', 'title'],
  ])('%s is shown in the order the server sends', async (endpoint, view, storeKey, field) => {
    localStorage.setItem(`tvh-grid:${storeKey}`, JSON.stringify({ sort: { field, dir: 'DESC' } }))
    const wrapper = mount(view, {
      global: { plugins: [[PrimeVue, {}]], stubs: { DataGrid: true, IdnodeEditor: true } },
    })
    await flushPromises()

    const requests = apiCall.mock.calls.filter(([path]) => path === endpoint)
    expect(requests.length).toBeGreaterThan(0)
    for (const [, params] of requests) expect(params).not.toHaveProperty('sort')
    const table = wrapper.findComponent({ name: 'DataGrid' })
    expect(table.props('sortField')).toBe('')
    expect((table.props('columns') as ColumnDef[]).filter((c) => c.sortable)).toEqual([])
  })
})
