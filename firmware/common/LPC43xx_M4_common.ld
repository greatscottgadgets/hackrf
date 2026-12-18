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

/* Memory regions must be defined in the ld script which includes this one. */

/* Enforce emission of the vector table. */
EXTERN(vector_table)

/* Define the entry point of the output file. */
ENTRY(reset_handler)

/* Define sections. */
SECTIONS
{
	/* Things which must be at the start of the image. */
	.header : {
		. = ALIGN(0x400);
		*(.vectors)	/* Vector table */
		. = ALIGN(0x400);
		KEEP(*(.firmware_info));
	} >shadow_preserved

	/* C++ Static constructors/destructors, also used for __attribute__
	 * ((constructor)) and the likes */
	.preinit_array : {
		. = ALIGN(4);
		PROVIDE(__preinit_array_start = .);
		KEEP (*(.preinit_array))
		PROVIDE(__preinit_array_end = .);
	} >shadow_preserved
	.init_array : {
		. = ALIGN(4);
		PROVIDE(__init_array_start = .);
		KEEP (*(SORT(.init_array.*)))
		KEEP (*(.init_array))
		__init_array_end = .;
	} >shadow_preserved
	.fini_array : {
		. = ALIGN(4);
		PROVIDE(__fini_array_start = .);
		KEEP (*(.fini_array))
		KEEP (*(SORT(.fini_array.*)))
		PROVIDE(__fini_array_end = .);
	} >shadow_preserved

	/*
	 * Another section used by C++ stuff, appears when using newlib with
	 * 64bit (long long) printf support
	 */
	.ARM.extab : {
		*(.ARM.extab*)
	} >shadow_preserved

	/* exception index - required due to libgcc.a issuing /0 exceptions */
	.ARM.exidx : {
		PROVIDE(__exidx_start = .);
		*(.ARM.exidx*)
		PROVIDE(__exidx_end = .);
	} >shadow_preserved

	/* M0 code to be copied to its own RAM */
	.m0_text : {
		. = ALIGN(4);
		PROVIDE(m0_code = .);
		KEEP(*(.m0_bin*));
		. = ALIGN(4);
	} > ram_m0 AT >shadow_preserved

	PROVIDE(m0_src = LOADADDR(.m0_text));
	PROVIDE(m0_end = m0_src + SIZEOF(.m0_text));

	/* Data in RAM that is initialized from the image. */
	.data : {
		PROVIDE(_data = .);
		*(.data*)	/* Read-write initialized data */
		. = ALIGN(4);
		PROVIDE(_edata = .);
	} >ram_data AT >shadow_preserved

	PROVIDE(_data_loadaddr = LOADADDR(.data));

	/* Code and readonly data, as much as fits without relocation. */
	.not_relocated : {
		. = ALIGN(4);
		*(.text*)	/* Program code */
		. = ALIGN(4);
		*(.rodata*)	/* Read-only data */
		. = ALIGN(4);
	} >shadow_preserved

	PROVIDE(_etext = .);

	/* Remaining code and readonly data, which will need relocation. */
	.relocated : {
		. = ALIGN(4);
		PROVIDE(reloc_code = .);
		*(.text*)	/* Program code */
		. = ALIGN(4);
		*(.rodata*)	/* Read-only data */
		. = ALIGN(4);
	} >ram_relocated_code AT >shadow_relocated_code

	PROVIDE(reloc_src = LOADADDR(.relocated));
	PROVIDE(reloc_end = reloc_src + SIZEOF(.relocated));

	/* Data in RAM that is initialized with zeroes. */
	.bss : {
		PROVIDE(_bss = .);
		*(.bss*)	/* Read-write zero initialized data */
		*(COMMON)
		. = ALIGN(4);
		PROVIDE(_ebss = .);
	} >ram_data

	/* exception unwind data - required due to libgcc.a issuing /0 exceptions */
	.ARM.extab : {
		*(.ARM.extab*)
	} >ram_data

	/*
	 * The .eh_frame section appears to be used for C++ exception handling.
	 * You may need to fix this if you're using C++.
	 */
	/DISCARD/ : { *(.eh_frame) }

	/* Leave room above stack for IAP to run. */
	PROVIDE(_stack = ORIGIN(ram_data) + LENGTH(ram_data) - 32);
}
