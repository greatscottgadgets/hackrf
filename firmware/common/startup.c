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
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <string.h>

extern char m0_code[], m0_src[], m0_end[];
extern char reloc_code[], reloc_src[], reloc_end[];

__attribute__((constructor)) void relocate_code(void)
{
	memcpy(reloc_code, reloc_src, reloc_end - reloc_src);
	memcpy(m0_code, m0_src, m0_end - m0_src);
}
