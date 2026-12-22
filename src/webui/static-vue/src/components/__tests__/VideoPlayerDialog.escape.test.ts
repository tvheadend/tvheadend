// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/*
 * VideoPlayerDialog — Escape while a toolbar dropdown has focus, with
 * the real PrimeVue Select.
 */
import { afterEach, beforeEach, expect, it, vi } from 'vitest'
import { enableAutoUnmount, flushPromises, mount } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import PrimeVue from 'primevue/config'
import VideoPlayerDialog from '../VideoPlayerDialog.vue'
import { useVideoPlayer } from '@/composables/useVideoPlayer'
import {
  DIALOG_PASSTHROUGH_STUB,
  TOOLTIP_DIRECTIVE_STUB,
} from './__helpers__/idnodeEditorTestUtils'

vi.mock('@/api/client', () => ({
  apiCall: async (endpoint: string) => ({
    entries:
      endpoint === 'channel/grid' ? [{ uuid: 'ch-abc', name: 'BBC One', number: 1 }] : [],
  }),
}))

enableAutoUnmount(afterEach)

beforeEach(() => {
  setActivePinia(createPinia())
  HTMLMediaElement.prototype.pause = vi.fn()
  HTMLMediaElement.prototype.load = vi.fn()
})

afterEach(() => useVideoPlayer().close())

it('closes on Escape from a closed dropdown, an open list closes first', async () => {
  const player = useVideoPlayer()
  player.open({ channelUuid: 'ch-abc', title: 'News at Ten' })
  const wrapper = mount(VideoPlayerDialog, {
    attachTo: document.body,
    global: {
      plugins: [PrimeVue],
      stubs: { PlayerRecordButton: true, Dialog: DIALOG_PASSTHROUGH_STUB, 'router-link': true },
      directives: { tooltip: TOOLTIP_DIRECTIVE_STUB },
    },
  })
  await flushPromises()
  const combo = wrapper.find('[role="combobox"]')

  await combo.trigger('keydown', { key: 'ArrowDown', code: 'ArrowDown' })
  expect(combo.attributes('aria-expanded')).toBe('true')
  await combo.trigger('keydown', { key: 'Escape', code: 'Escape' })
  await vi.waitFor(() => expect(combo.attributes('aria-expanded')).toBe('false'))
  expect(player.isOpen.value).toBe(true)

  await combo.trigger('keydown', { key: 'Escape', code: 'Escape' })
  expect(player.isOpen.value).toBe(false)
})
