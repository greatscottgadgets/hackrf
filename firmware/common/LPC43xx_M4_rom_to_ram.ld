/*
 * This file is part of the HackRF project.
 *
 * Copyright (C) 2026 Great Scott Gadgets <info@greatscottgadgets.com>
 *
 * This library is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this library.  If not, see <http://www.gnu.org/licenses/>.
 */

INCLUDE LPC43xx_M4_common.ld

PROVIDE(_text_ram = ORIGIN(ram_local1));
PROVIDE(_etext_ram = ORIGIN(ram_local1) + _etext);
PROVIDE(_etext_rom = ORIGIN(rom_flash) + _etext);

SECTIONS
{
    /* ROM-only section */
    .rom_only : {
        . = ALIGN(4);
        KEEP(*(.rom_only))
        . = ALIGN(4);
    } > shadow_flash_only
}
