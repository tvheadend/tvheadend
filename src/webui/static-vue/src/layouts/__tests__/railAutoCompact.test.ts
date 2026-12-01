// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

import { describe, expect, it } from 'vitest'
import { railAutoCompact } from '../railAutoCompact'

describe('railAutoCompact', () => {
  it.each([
    /* width, hasL2, compact */
    [390, false, false],
    [390, true, false],
    [767, false, false],
    [768, false, true],
    [820, false, true],
    [1023, false, true],
    [1024, false, false],
    [1440, false, false],
    [768, true, true],
    [1024, true, true],
    [1279, true, true],
    [1280, true, false],
  ])('%i px, second column %s: compact %s', (width, hasL2, compact) => {
    expect(railAutoCompact(width, hasL2)).toBe(compact)
  })
})
