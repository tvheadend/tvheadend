// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/*
 * Access Entries: the "Check access" toolbar action opens the check
 * dialog with the username of the one selected entry, and an entry
 * picked in the dialog opens in the editor.
 */
import { beforeEach, describe, expect, it, vi } from 'vitest'
import { mount } from '@vue/test-utils'
import { nextTick } from 'vue'
import ConfigUsersAccessEntriesView from '../ConfigUsersAccessEntriesView.vue'
import type { ActionDef } from '@/types/action'

vi.mock('@/composables/useI18n', () => ({
  t: (s: string) => s,
  useI18n: () => ({ t: (s: string) => s }),
}))

const openEditor = vi.fn()

vi.mock('@/composables/useEditorMode', async () => {
  const { ref } = await import('vue')
  return {
    useEditorMode: () => ({
      editingUuid: ref(null),
      editingUuids: ref(null),
      creatingBase: ref(null),
      gridRef: ref(null),
      editorLevel: ref(undefined),
      editorList: ref(''),
      openEditor,
      openCreate: vi.fn(),
      closeEditor: vi.fn(),
      flipToEdit: vi.fn(),
    }),
  }
})

vi.mock('@/composables/useBulkAction', async () => {
  const { ref } = await import('vue')
  return { useBulkAction: () => ({ inflight: ref(false), run: vi.fn() }) }
})

vi.mock('@/composables/useIdnodeMove', async () => {
  const { ref } = await import('vue')
  return {
    useIdnodeMove: () => ({
      moveInflight: ref(false),
      moveSelected: vi.fn(),
      canMove: () => false,
    }),
  }
})

let selection: Array<Record<string, unknown>> = []

const GridStub = {
  name: 'IdnodeGrid',
  setup: () => ({ selection }),
  template: '<div><slot name="toolbarActions" :selection="selection" :clear-selection="() => {}" /></div>',
}

const ActionMenuStub = { name: 'ActionMenu', props: ['actions'], template: '<div />' }

const DialogStub = {
  name: 'AccessCheckDialog',
  props: ['visible', 'username'],
  emits: ['close', 'openEntry'],
  template: '<div />',
}

function mountView(rows: Array<Record<string, unknown>>) {
  selection = rows
  return mount(ConfigUsersAccessEntriesView, {
    global: {
      stubs: {
        IdnodeGrid: GridStub,
        IdnodeEditor: true,
        ActionMenu: ActionMenuStub,
        AccessCheckDialog: DialogStub,
      },
    },
  })
}

async function clickCheck(wrapper: ReturnType<typeof mountView>) {
  const actions = wrapper.findComponent({ name: 'ActionMenu' }).props('actions') as ActionDef[]
  const check = actions.find((a) => a.id === 'check')!
  expect(check.disabled).toBeFalsy()
  await check.onClick!()
  await nextTick()
  return wrapper.findComponent({ name: 'AccessCheckDialog' })
}

beforeEach(() => {
  openEditor.mockReset()
})

describe('Access Entries: Check access action', () => {
  it('prefills the username of the one selected entry', async () => {
    const wrapper = mountView([{ uuid: 'a1', username: 'alice' }])
    const dialog = await clickCheck(wrapper)
    expect(dialog.props()).toMatchObject({ visible: true, username: 'alice' })
  })

  it.each([
    ['a "*" entry', [{ uuid: 'w', username: '*' }]],
    ['no selection', []],
    ['two entries', [{ uuid: 'a1', username: 'alice' }, { uuid: 'b1', username: 'bob' }]],
  ])('leaves the username empty for %s', async (_label, rows) => {
    const wrapper = mountView(rows)
    const dialog = await clickCheck(wrapper)
    expect(dialog.props('username')).toBe('')
  })

  it('closes the dialog and opens the entry picked in it', async () => {
    const wrapper = mountView([])
    const dialog = await clickCheck(wrapper)
    dialog.vm.$emit('openEntry', 'u2')
    await nextTick()
    expect(openEditor).toHaveBeenCalledWith([{ uuid: 'u2' }])
    expect(wrapper.findComponent({ name: 'AccessCheckDialog' }).props('visible')).toBe(false)
  })
})
