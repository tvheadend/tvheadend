// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/*
 * The Enable/Disable submenu of Muxes and Services. Each item sets
 * `enabled` on the selected rows with one idnode/save and confirms
 * with a toast. On Muxes `enabled` has a third state, Ignore. It
 * removes the services of the mux, so it asks first.
 */
import { describe, expect, it, vi } from 'vitest'
import { nextTick, type Component } from 'vue'
import DvbMuxesView from '../DvbMuxesView.vue'
import DvbServicesView from '../DvbServicesView.vue'
import type { ActionDef } from '@/types/action'

const stubs = await vi.hoisted(() => import('@/test/__helpers__/gridViewTestUtils'))
vi.mock('@/components/IdnodeGrid.vue', () => stubs.idnodeGridWithToolbar)
vi.mock('@/components/ActionMenu.vue', () => stubs.actionMenu)
vi.mock('@/components/IdnodeEditor.vue', () => stubs.emptyComponent)
vi.mock('@/components/IdnodePickEntityDialog.vue', () => stubs.emptyComponent)
vi.mock('@/components/ServiceMapperDialog.vue', () => stubs.serviceMapperDialog)
vi.mock('@/components/ServiceStreamsDialog.vue', () => stubs.emptyComponent)
vi.mock('vue-router', () => stubs.vueRouter)

const ask = vi.hoisted(() => vi.fn())
vi.mock('@/composables/useConfirmDialog', () => ({ useConfirmDialog: () => ({ ask }) }))

const toast = vi.hoisted(() => ({ success: vi.fn(), error: vi.fn(), info: vi.fn(), warn: vi.fn() }))
vi.mock('@/composables/useToastNotify', () => ({ useToastNotify: () => toast }))

const apiMock = vi.fn()
vi.mock('@/api/client', () => ({ apiCall: (...args: unknown[]) => apiMock(...args) }))

stubs.resetEachTest()

const { captured } = stubs

function mountSelected(view: Component, uuids: string[]) {
  apiMock.mockReset()
  apiMock.mockResolvedValue({})
  ask.mockReset()
  for (const fn of Object.values(toast)) fn.mockReset()
  return stubs.mountSelected(view, uuids)
}

function items(): ActionDef[] {
  return stubs.toolbarAction('enabled').children ?? []
}

function item(id: string): ActionDef {
  const found = items().find((a) => a.id === id)
  if (!found) throw new Error(`no ${id} item`)
  return found
}

/* The items, and on Muxes also Rescan, which waits for them. */
function itemsAndRescan(): ActionDef[] {
  return [...items(), ...captured.actions.filter((a) => a.id === 'rescan')]
}

function savedNode() {
  expect(apiMock).toHaveBeenCalledTimes(1)
  const [endpoint, params] = apiMock.mock.calls[0]
  expect(endpoint).toBe('idnode/save')
  return JSON.parse(params.node)
}

describe.each([
  { name: 'Muxes', view: DvbMuxesView, ids: ['enable', 'disable', 'ignore'], on: 1, off: 0, one: 'mux', many: 'muxes' },
  { name: 'Services', view: DvbServicesView, ids: ['enable', 'disable'], on: true, off: false, one: 'service', many: 'services' },
])('$name Enable/Disable', ({ view, ids, on, off, one, many }) => {
  it('is the last action, with every item off while nothing is selected', () => {
    mountSelected(view, [])
    expect(captured.actions[captured.actions.length - 1]?.id).toBe('enabled')
    expect(items().map((a) => a.id)).toEqual(ids)
    expect(items().every((a) => a.disabled)).toBe(true)
  })

  it('blocks every item, and Rescan on Muxes, while one of them saves', async () => {
    mountSelected(view, ['a'])
    let finish: (v: unknown) => void = () => {}
    apiMock.mockImplementation(() => new Promise((resolve) => (finish = resolve)))
    const pending = item('enable').onClick?.()
    await nextTick()
    expect(itemsAndRescan().every((a) => a.disabled)).toBe(true)
    finish({})
    await pending
    await nextTick()
    expect(itemsAndRescan().some((a) => a.disabled)).toBe(false)
  })

  it('enables the selected rows with one request, without asking', async () => {
    mountSelected(view, ['a', 'b'])
    await item('enable').onClick?.()
    expect(ask).not.toHaveBeenCalled()
    expect(savedNode()).toEqual({ uuid: ['a', 'b'], enabled: on })
    expect(toast.success).toHaveBeenCalledWith(`Enabled 2 ${many}.`)
  })

  it('disables the selected rows with one request, without asking', async () => {
    mountSelected(view, ['a'])
    await item('disable').onClick?.()
    expect(ask).not.toHaveBeenCalled()
    expect(savedNode()).toEqual({ uuid: ['a'], enabled: off })
    expect(toast.success).toHaveBeenCalledWith(`Disabled 1 ${one}.`)
  })
})

describe('Muxes Ignore', () => {
  it('asks first and says that it removes the services and their mappings', async () => {
    mountSelected(DvbMuxesView, ['a', 'b'])
    ask.mockResolvedValue(true)
    await item('ignore').onClick?.()

    const [text, opts] = ask.mock.calls[0]
    expect(text).toContain('removes their services')
    expect(text).toContain('channel mappings')
    expect(opts).toEqual({ severity: 'danger' })
    expect(savedNode()).toEqual({ uuid: ['a', 'b'], enabled: -1 })
    expect(toast.success).toHaveBeenCalledWith('Ignored 2 muxes.')
  })

  it('blocks the other items while its question is open and changes nothing when declined', async () => {
    mountSelected(DvbMuxesView, ['a'])
    let answer: (v: boolean) => void = () => {}
    ask.mockImplementation(() => new Promise<boolean>((resolve) => (answer = resolve)))
    const pending = item('ignore').onClick?.()
    await nextTick()
    expect(items().every((a) => a.disabled)).toBe(true)
    answer(false)
    await pending
    await nextTick()
    expect(items().some((a) => a.disabled)).toBe(false)
    expect(apiMock).not.toHaveBeenCalled()
    expect(toast.success).not.toHaveBeenCalled()
  })
})
