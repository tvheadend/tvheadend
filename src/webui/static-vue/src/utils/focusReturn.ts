// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/*
 * Gives the keyboard focus back to the element a drawer was opened
 * from. Without it the focus falls to <body> when the drawer closes,
 * and a keyboard user starts again from the top of the page.
 *
 * `overlay` is a selector for the thing that closes. The focus only
 * moves when it would be lost: when it is inside the overlay or on
 * nothing. A drawer that is not modal can close while the user types
 * in a field on the page, and that focus must stay where it is.
 */
export interface FocusReturn {
  /* Call just before opening. */
  remember: () => void
  /* Call when closing. */
  restore: () => void
}

export function createFocusReturn(overlay: string): FocusReturn {
  let opener: HTMLElement | null = null
  return {
    remember() {
      const el = document.activeElement
      opener = el instanceof HTMLElement && el !== document.body ? el : null
    },
    restore() {
      const el = opener
      opener = null
      const active = document.activeElement
      const lost = !active || active === document.body || active.closest(overlay) !== null
      /* The opener can be gone by now, a grid row replaced by a reload
       * for example. No scrolling, the user may have moved the page
       * while the drawer was open. */
      if (lost && el?.isConnected) el.focus({ preventScroll: true })
    },
  }
}
