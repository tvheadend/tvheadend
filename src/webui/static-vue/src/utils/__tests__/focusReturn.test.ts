// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

import { afterEach, describe, expect, it } from 'vitest'
import { createFocusReturn } from '../focusReturn'

function button(parent: HTMLElement = document.body): HTMLButtonElement {
  const b = document.createElement('button')
  parent.append(b)
  return b
}

function drawer(): HTMLElement {
  const d = document.createElement('div')
  d.className = 'drawer'
  document.body.append(d)
  return d
}

describe('createFocusReturn', () => {
  afterEach(() => {
    document.body.innerHTML = ''
  })

  /* Where the focus is when the overlay closes, and whether the opener gets it. */
  it.each([
    ['inside the overlay', (d: HTMLElement) => button(d).focus(), true],
    ['on nothing', () => (document.activeElement as HTMLElement).blur(), true],
    ['on another element of the page', () => button().focus(), false],
  ])('focus %s: back to the opener %s', (_label, moveFocus, restored) => {
    const opener = button()
    const focus = createFocusReturn('.drawer')
    opener.focus()
    focus.remember()
    moveFocus(drawer())
    focus.restore()
    expect(document.activeElement === opener).toBe(restored)
  })

  it('leaves the focus alone when the opener is gone', () => {
    const opener = button()
    const focus = createFocusReturn('.drawer')
    opener.focus()
    focus.remember()
    const inside = button(drawer())
    inside.focus()
    opener.remove()
    focus.restore()
    expect(document.activeElement).toBe(inside)
  })

  it('restores once, and not at all when nothing was focused', () => {
    const focus = createFocusReturn('.drawer')
    const inside = button(drawer())
    focus.remember()
    inside.focus()
    focus.restore()
    expect(document.activeElement).toBe(inside)

    const opener = button()
    opener.focus()
    focus.remember()
    inside.focus()
    focus.restore()
    inside.focus()
    focus.restore()
    expect(document.activeElement).toBe(inside)
  })
})
