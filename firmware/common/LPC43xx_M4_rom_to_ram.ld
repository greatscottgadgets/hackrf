/*
 * This file is part of the HackRF project.
 *
 * Copyright (C) 2026 Great Scott Gadgets <info@greatscottgadgets.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

REGION_ALIAS("shadow_relocated_code", shadow_non_preserved)

INCLUDE LPC43xx_M4_common.ld

PROVIDE(_text_ram = ORIGIN(ram_preserved_code));
PROVIDE(_etext_ram = ORIGIN(ram_preserved_code) + _etext);
PROVIDE(_etext_rom = ORIGIN(rom_flash) + _etext);

SECTIONS
{
    /* ROM-only section */
    .rom_only : {
        . = ALIGN(4);
        KEEP(*(.rom_only))
        . = ALIGN(4);
    } > shadow_non_preserved
}
