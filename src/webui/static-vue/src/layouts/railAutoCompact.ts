// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/* Below this width the phone drawer replaces the rail. */
export const PHONE_BELOW = 768
/* With a second navigation column next to it the rail gives way
 * earlier, as the two columns take 492 px together. */
const COMPACT_BELOW_WITH_L2 = 1280
/* On its own the rail takes 272 px. At tablet widths that leaves a
 * grid too little room for its main columns. */
const COMPACT_BELOW = 1024

/* True when the rail should shrink to icons at this viewport width. */
export function railAutoCompact(width: number, hasL2: boolean): boolean {
  return width >= PHONE_BELOW && width < (hasL2 ? COMPACT_BELOW_WITH_L2 : COMPACT_BELOW)
}
