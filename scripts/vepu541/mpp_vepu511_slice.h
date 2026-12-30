/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
#ifndef MPP_VEPU511_SLICE_H
#define MPP_VEPU511_SLICE_H

/* VEPU511 uses [SID, LAST, length:30]. The kernel queue tests bit 31
 * for LAST and passes the other bits through. Swap on both boundaries,
 * including synthetic frame completion, so SID survives without setting
 * LAST and MPP always sees the native format. */
static u32 vepu511_swap_flags(u32 entry)
{
	return (entry & GENMASK(29, 0)) |
	       ((entry & BIT(30)) << 1) | ((entry & BIT(31)) >> 1);
}
#endif
