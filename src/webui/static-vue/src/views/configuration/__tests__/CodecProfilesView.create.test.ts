// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/*
 * Codec Profiles: Add and Clone open the create form from the codec's
 * own class, so it has the codec's fields, and create the profile from
 * the codec name. codec/list entries carry both, `class` (e.g.
 * codec_profile_libvpx, shared by libvpx and libvpx-vp9) and `name`.
 */
import { beforeEach, describe, expect, it, vi } from 'vitest'
import { flushPromises, mount } from '@vue/test-utils'
import { nextTick } from 'vue'
import { createPinia, setActivePinia } from 'pinia'
import CodecProfilesView from '../CodecProfilesView.vue'
import type { ActionDef } from '@/types/action'

vi.mock('@/composables/useI18n', () => ({
  t: (s: string) => s,
  useI18n: () => ({ t: (s: string) => s }),
}))

const toast = vi.hoisted(() => ({ success: vi.fn(), error: vi.fn(), info: vi.fn(), warn: vi.fn() }))
vi.mock('@/composables/useToastNotify', () => ({ useToastNotify: () => toast }))

vi.mock('@/composables/useMasterDetailActions', async () => {
  const { ref } = await import('vue')
  return { useDeleteAction: () => ({ inflight: ref(false), run: vi.fn() }) }
})

const apiMock = vi.fn()
vi.mock('@/api/client', () => ({ apiCall: (...args: unknown[]) => apiMock(...args) }))

const LayoutStub = {
  name: 'MasterDetailLayout',
  props: ['selectedUuid'],
  emits: ['update:selectedUuid'],
  template: '<div><slot name="master" :select="() => {}" /></div>',
}
const GridStub = { name: 'IdnodeGrid', template: '<div><slot name="toolbarActions" /></div>' }
const ActionMenuStub = { name: 'ActionMenu', props: ['actions'], template: '<div />' }
const PickerStub = {
  name: 'IdnodePickClassDialog',
  props: ['visible', 'buildersEndpoint', 'valueKey', 'title', 'label'],
  emits: ['pick', 'close'],
  template: '<div />',
}
const EditorStub = {
  name: 'IdnodeEditor',
  props: ['uuid', 'level', 'createBase', 'parentScoped', 'preselect', 'title'],
  template: '<div />',
}

function mountView() {
  return mount(CodecProfilesView, {
    global: {
      stubs: {
        MasterDetailLayout: LayoutStub,
        IdnodeGrid: GridStub,
        ActionMenu: ActionMenuStub,
        IdnodePickClassDialog: PickerStub,
        IdnodeEditor: EditorStub,
        IdnodeConfigForm: true,
      },
    },
  })
}

function action(wrapper: ReturnType<typeof mountView>, id: string): ActionDef {
  const actions = wrapper.findComponent({ name: 'ActionMenu' }).props('actions') as ActionDef[]
  return actions.find((a) => a.id === id)!
}

beforeEach(() => {
  setActivePinia(createPinia())
  apiMock.mockReset()
  for (const fn of Object.values(toast)) fn.mockReset()
})

describe('Codec Profiles create', () => {
  it('asks the picker for codec names', () => {
    const wrapper = mountView()
    expect(wrapper.findComponent({ name: 'IdnodePickClassDialog' }).props('valueKey')).toBe('name')
  })

  it('Add loads the form from the picked codec class and creates from the codec name', async () => {
    const wrapper = mountView()
    wrapper
      .findComponent({ name: 'IdnodePickClassDialog' })
      .vm.$emit('pick', 'libvpx-vp9', { class: 'codec_profile_libvpx', name: 'libvpx-vp9' })
    await nextTick()
    const editor = wrapper.findComponent({ name: 'IdnodeEditor' })
    expect(editor.props('createBase')).toBe('codec_profile')
    expect(editor.props('parentScoped')).toEqual({
      classEndpoint: 'idnode/class',
      createEndpoint: 'codec_profile/create',
      params: { name: 'codec_profile_libvpx', class: 'libvpx-vp9' },
    })
    expect(editor.props('preselect')).toBeNull()
  })

  it('Clone loads the form from the source profile class', async () => {
    apiMock.mockResolvedValue({
      entries: [
        {
          class: 'codec_profile_aac',
          params: [
            { id: 'uuid', value: 'u1' },
            { id: 'name', value: 'webtv-aac' },
            { id: 'codec_name', value: 'aac' },
            { id: 'bit_rate', value: 96 },
          ],
        },
      ],
    })
    const wrapper = mountView()
    wrapper.findComponent({ name: 'MasterDetailLayout' }).vm.$emit('update:selectedUuid', 'u1')
    await nextTick()
    await action(wrapper, 'clone').onClick?.()
    await flushPromises()
    const editor = wrapper.findComponent({ name: 'IdnodeEditor' })
    expect(editor.props('parentScoped')).toEqual({
      classEndpoint: 'idnode/class',
      createEndpoint: 'codec_profile/create',
      params: { name: 'codec_profile_aac', class: 'aac' },
    })
    expect(editor.props('preselect')).toEqual({
      name: 'webtv-aac (copy)',
      codec_name: 'aac',
      bit_rate: 96,
    })
  })

  it('falls back to codec_profile/class when the class is not known', async () => {
    const wrapper = mountView()
    wrapper.findComponent({ name: 'IdnodePickClassDialog' }).vm.$emit('pick', 'aac', { name: 'aac' })
    await nextTick()
    expect(wrapper.findComponent({ name: 'IdnodeEditor' }).props('parentScoped')).toEqual({
      classEndpoint: 'codec_profile/class',
      createEndpoint: 'codec_profile/create',
      params: { class: 'aac' },
    })
  })
})
