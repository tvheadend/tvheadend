// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/* eslint-disable vue/one-component-per-file -- stand-ins for the
 * details drawer, the EPG event drawer and the related showings
 * dialog. */

/*
 * Upcoming / Finished / Failed / Removed — the recording details
 * drawer in the four dvr_entry list views.
 *
 * Each view offers the details twice: the info icon column right
 * after the state icon and a Details toolbar action for one selected
 * row. Both open the same drawer. Edit in the drawer opens the
 * editor for that entry, and the drawer closes whenever the editor
 * opens. In Upcoming the same holds for the EPG event drawer. The
 * grid, its toolbar menu, the editor and the drawers are stubs that
 * record what they are given.
 */
import { describe, expect, it, vi } from 'vitest'
import { defineComponent, nextTick, type Component } from 'vue'
import UpcomingView from '../UpcomingView.vue'
import FinishedView from '../FinishedView.vue'
import FailedView from '../FailedView.vue'
import RemovedView from '../RemovedView.vue'
import InfoCell from '@/components/InfoCell.vue'

const stubs = await vi.hoisted(() => import('@/test/__helpers__/gridViewTestUtils'))
vi.mock('@/components/IdnodeGrid.vue', () => stubs.idnodeGridWithToolbar)
vi.mock('@/components/ActionMenu.vue', () => stubs.actionMenu)
vi.mock('@/components/IdnodeEditor.vue', () => stubs.idnodeEditor)
vi.mock('vue-router', () => stubs.vueRouter)
vi.mock('@/composables/useConfirmDialog', () => stubs.confirmDialog)
vi.mock('@/composables/useToastNotify', () => stubs.toastNotify)
vi.mock('@/api/client', () => stubs.apiClient)

/* The drawer, recording its props and handing out its emit. */
const drawer = vi.hoisted(() => ({
  props: {} as Record<string, unknown>,
  emit: (() => {}) as (event: 'close' | 'edit' | 'previous' | 'next', ...args: unknown[]) => void,
}))
vi.mock('../DvrEntryDrawer.vue', () => ({
  default: defineComponent({
    name: 'DvrEntryDrawer',
    props: {
      uuid: { type: String, default: null },
      level: { type: String, default: 'basic' },
      canPrevious: Boolean,
      canNext: Boolean,
    },
    emits: ['close', 'edit', 'previous', 'next'],
    setup(props, { emit }) {
      drawer.emit = emit
      return () => {
        drawer.props = { ...props }
        return null
      }
    },
  }),
}))

/* The EPG event drawer of Upcoming, recording the event it shows.
 * The view opens it for a row picked in the related showings dialog,
 * which the stub below stands in for. */
const epg = vi.hoisted(() => ({
  event: null as unknown,
  pick: (() => {}) as (event: unknown) => void,
}))
vi.mock('@/views/epg/EpgEventDrawer.vue', () => ({
  default: defineComponent({
    name: 'EpgEventDrawer',
    props: { event: { type: Object, default: null } },
    setup(props) {
      return () => {
        epg.event = props.event
        return null
      }
    },
  }),
}))
vi.mock('@/components/EpgRelatedDialog.vue', () => ({
  default: defineComponent({
    name: 'EpgRelatedDialog',
    emits: ['event-selected'],
    setup(_, { emit }) {
      epg.pick = (event) => emit('event-selected', event)
      return () => null
    },
  }),
}))

stubs.resetEachTest()

const VIEWS: Array<[string, Component]> = [
  ['Upcoming', UpcomingView],
  ['Finished', FinishedView],
  ['Failed', FailedView],
  ['Removed', RemovedView],
]

describe.each(VIEWS)('%s — recording details', (_name, view) => {
  it('has the info icon column right after the state icon', () => {
    stubs.mountSelected(view)
    const cols = stubs.gridColumns()
    expect(cols[0].field).toBe('sched_status')
    expect(cols[1].field).toBe('_details')
    expect(cols[1].cellComponent).toBe(InfoCell)
    expect(cols[1].infoLabel).toBe('Recording details')
  })

  it('keeps the drawer closed until asked', () => {
    stubs.mountSelected(view)
    expect(drawer.props.uuid).toBeNull()
  })

  it('opens the drawer from the info icon of a row', async () => {
    stubs.mountSelected(view)
    stubs.gridColumn('_details')?.onInfo?.({ uuid: 'r7' })
    await nextTick()
    expect(drawer.props.uuid).toBe('r7')
  })

  it('offers Details last on the toolbar, for one selected row', async () => {
    stubs.mountSelected(view, ['r1'])
    const last = stubs.captured.actions[stubs.captured.actions.length - 1]
    expect(last.id).toBe('details')
    expect(last.disabled).toBe(false)
    await last.onClick?.()
    await nextTick()
    expect(drawer.props.uuid).toBe('r1')
  })

  it('turns Details off without a selection and with several rows', () => {
    stubs.mountSelected(view)
    expect(stubs.toolbarAction('details').disabled).toBe(true)
    stubs.mountSelected(view, ['r1', 'r2'])
    expect(stubs.toolbarAction('details').disabled).toBe(true)
  })

  it('closes the drawer', async () => {
    stubs.mountSelected(view)
    stubs.gridColumn('_details')?.onInfo?.({ uuid: 'r7' })
    await nextTick()
    drawer.emit('close')
    await nextTick()
    expect(drawer.props.uuid).toBeNull()
  })

  it('closes the drawer and opens the editor on Edit', async () => {
    stubs.mountSelected(view)
    stubs.gridColumn('_details')?.onInfo?.({ uuid: 'r7' })
    await nextTick()
    drawer.emit('edit', 'r7')
    await nextTick()
    expect(drawer.props.uuid).toBeNull()
    expect(stubs.captured.editor.uuid).toBe('r7')
  })

  it('gives the focus back to the info icon when an editor opened by Edit closes', async () => {
    const icon = document.createElement('button')
    const root = document.createElement('div')
    root.className = 'dvr-entry-drawer__root'
    const edit = document.createElement('button')
    root.append(edit)
    document.body.append(icon, root)

    const wrapper = stubs.mountSelected(view)
    icon.focus()
    stubs.gridColumn('_details')?.onInfo?.({ uuid: 'r7' })
    await nextTick()
    edit.focus()
    drawer.emit('edit', 'r7')
    await nextTick()
    root.remove()
    icon.blur()
    wrapper.findComponent({ name: 'IdnodeEditor' }).vm.$emit('close')
    await nextTick()
    expect(document.activeElement).toBe(icon)
    icon.remove()
  })

  it('closes the drawer when the editor opens from the toolbar', async () => {
    stubs.mountSelected(view, ['r1'])
    stubs.gridColumn('_details')?.onInfo?.({ uuid: 'r7' })
    await nextTick()
    await stubs.toolbarAction('edit').onClick?.()
    await nextTick()
    expect(drawer.props.uuid).toBeNull()
    expect(stubs.captured.editor.uuid).toBe('r1')
  })

  it('hands the grid view level to the drawer', () => {
    stubs.mountSelected(view)
    /* The stub grid exposes no level, so the default applies. */
    expect(drawer.props.level).toBe('basic')
  })
})

describe('Upcoming — one side drawer at a time', () => {
  it('closes the details when the EPG event drawer opens', async () => {
    stubs.mountSelected(UpcomingView)
    stubs.gridColumn('_details')?.onInfo?.({ uuid: 'r7' })
    await nextTick()
    epg.pick({ eventId: 5 })
    await nextTick()
    expect(epg.event).toEqual({ eventId: 5 })
    expect(drawer.props.uuid).toBeNull()
  })

  it('closes the EPG event drawer when the details open', async () => {
    stubs.mountSelected(UpcomingView, ['r1'])
    epg.pick({ eventId: 5 })
    await nextTick()
    stubs.gridColumn('_details')?.onInfo?.({ uuid: 'r7' })
    await nextTick()
    expect(epg.event).toBeNull()
    expect(drawer.props.uuid).toBe('r7')
    /* The toolbar action goes the same way. */
    epg.pick({ eventId: 6 })
    await nextTick()
    await stubs.toolbarAction('details').onClick?.()
    await nextTick()
    expect(epg.event).toBeNull()
    expect(drawer.props.uuid).toBe('r1')
  })
})
