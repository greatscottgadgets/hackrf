/*
 * Copyright 2012-2026 Great Scott Gadgets <info@greatscottgadgets.com>
 * Copyright 2012 Jared Boone <jared@sharebrained.com>
 *
 * This file is part of HackRF
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2, or (at your option)
 * any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; see the file COPYING.  If not, write to
 * the Free Software Foundation, Inc., 51 Franklin Street,
 * Boston, MA 02110-1301, USA.
 */

/* Linker script for Rad1o badge - (LPC4330, 1M SPI flash, 264K SRAM). */

MEMORY
{
	/* First 96KB of shadow region; maps to either flash or local SRAM 1,
	 * but is kept at the same shadow address when moved between them. */
	shadow_preserved (rx)    : ORIGIN = 0x00000000, LENGTH = 96K
	/* Next 32KB is reused as ram_usb, so must be relocated at startup. */
	shadow_overwritten (r)   : ORIGIN = 0x00018000, LENGTH = 32K
	/* Remainder of shadow region maps only to the rest of the 1MB flash. */
	shadow_flash_only (rx)   : ORIGIN = 0x00020000, LENGTH = 896K
	/* In builds targeting flash, we can place data freely across the
	 * boundary of shadow_overwritten / shadow_flash_only, so we also
	 * offer these as a single shadow_non_preserved region. */
	shadow_non_preserved (r) : ORIGIN = 0x00018000, LENGTH = 928K
	/* The part of local SRAM 1, corresponding to shadow_preserved. */
	ram_preserved_code (rwx) : ORIGIN = 0x10000000, LENGTH = 96K
	/* The remainder of local SRAM 1, corresponding to shadow_overwritten. */
	ram_usb (rw)             : ORIGIN = 0x10018000, LENGTH = 32K
	/* The part of local SRAM 2 used for general variables. */
	ram_data (rwx)           : ORIGIN = 0x10080000, LENGTH = 48K
	/* The remainder of local SRAM 2, used for relocated M4 code. */
	ram_relocated_code (rwx) : ORIGIN = 0x1008C000, LENGTH = 16K
	/* Battery-backed sleep RAM (not currently used). */
	ram_sleep (rwx)          : ORIGIN = 0x10090000, LENGTH = 8K
}

INCLUDE LPC43xx_M4_memory.ld
