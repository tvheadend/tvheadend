// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

import { describe, expect, it } from 'vitest'
import { mount } from '@vue/test-utils'
import TopBar from '../TopBar.vue'

function menuButton(railOpen: boolean) {
  return mount(TopBar, {
    props: { railOpen },
    global: { stubs: { RailInfoArea: true, CommandPaletteTrigger: true } },
  }).find('.top-bar__menu-toggle')
}

describe('TopBar menu button', () => {
  it.each([
    [false, 'false'],
    [true, 'true'],
  ])('drawer open %s: aria-expanded %s', (railOpen, expanded) => {
    const button = menuButton(railOpen)
    expect(button.attributes('aria-expanded')).toBe(expanded)
    expect(button.attributes('aria-controls')).toBe('main-navigation')
  })

  it('asks for the drawer to be toggled', async () => {
    const wrapper = mount(TopBar, {
      props: { railOpen: false },
      global: { stubs: { RailInfoArea: true, CommandPaletteTrigger: true } },
    })
    await wrapper.find('.top-bar__menu-toggle').trigger('click')
    expect(wrapper.emitted('toggleRail')).toHaveLength(1)
  })
})
