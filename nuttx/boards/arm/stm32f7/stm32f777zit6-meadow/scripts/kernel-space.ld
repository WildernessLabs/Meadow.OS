/****************************************************************************
 * boards/arm/stm32f7/stm32f777zit6-meadow/scripts/kernel-space.ld
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Licensed to the Apache Software Foundation (ASF) under one or more
 * contributor license agreements.  See the NOTICE file distributed with
 * this work for additional information regarding copyright ownership.  The
 * ASF licenses this file to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance with the
 * License.  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
 * WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.  See the
 * License for the specific language governing permissions and limitations
 * under the License.
 *
 ****************************************************************************/

/* NOTE:  This depends on the memory.ld script having been included prior to
 * this script.
 */

OUTPUT_ARCH(arm)
SECTIONS
{
    .vectors : {
        *(.vectors)
    } > uflash

    .text : {
        _stext = ABSOLUTE(.);
        *(.text .text.*)
        *(.fixup)
        *(.gnu.warning)
        *(.rodata .rodata.*)
        KEEP(*(.rodata.g_tcbinfo))  /* retain for OpenOCD NuttX RTOS plugin */
        *(.gnu.linkonce.t.*)
        *(.glue_7)
        *(.glue_7t)
        *(.got)
        *(.gcc_except_table)
        *(.gnu.linkonce.r.*)
        _etext = ABSOLUTE(.);
    } > kflash

    .init_section : {
        _sinit = ABSOLUTE(.);
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*) SORT_BY_INIT_PRIORITY(.ctors.*)))
        KEEP(*(.init_array EXCLUDE_FILE(*crtbegin.o *crtbegin?.o *crtend.o *crtend?.o) .ctors))
        _einit = ABSOLUTE(.);
    } > kflash

    .ARM.extab : {
        *(.ARM.extab*)
    } > kflash

    __exidx_start = ABSOLUTE(.);
    .ARM.exidx : {
        *(.ARM.exidx*)
    } > kflash

    __exidx_end = ABSOLUTE(.);

    _eronly = ABSOLUTE(.);

    .data : {
        _sdata = ABSOLUTE(.);
        *(.data .data.*)
        *(.gnu.linkonce.d.*)
        CONSTRUCTORS
        . = ALIGN(4);
        _edata = ABSOLUTE(.);
    } > ksram AT > kflash

    .bss : {
        _sbss = ABSOLUTE(.);

        /* The RAMLOG buffer (CONFIG_RAMLOG_BUFFER_SECTION=".bss.ramlog"),
         * with symbols around it so that the crash recording can copy it
         * (F7MeadowOS/meadow_os/meadow_os_crash.c). It is still zeroed at
         * boot like the rest of .bss.
         */

        . = ALIGN(4);
        _sramlog = ABSOLUTE(.);
        *(.bss.ramlog)
        _eramlog = ABSOLUTE(.);

        *(.bss .bss.*)
        *(.gnu.linkonce.b.*)
        *(COMMON)
        . = ALIGN(4);
        _ebss = ABSOLUTE(.);
    } > ksram

    /* Crash recording areas in DTCM (Documentation/Plans/CoreDump.md and
     * F7MeadowOS/include/meadow/meadow_os_crash.h). DTCM is in no heap
     * (CONFIG_STM32_DTCMEXCLUDE) and keeps its content through a reset, so
     * this section is NOLOAD: it has no load image and is not zeroed at boot.
     * The bootloader uses the first 8 KB on every boot.
     */

    .dtcm_crash (NOLOAD) : {
        . = ALIGN(4);
        . = . + 0x2000;                 /* Left for the bootloader */
        _sdtcm_crashlog = ABSOLUTE(.);
        . = . + 0x2000;                 /* Last 8 KB of the RAMLOG */
        _edtcm_crashlog = ABSOLUTE(.);
        _sdtcm_core = ABSOLUTE(.);
        . = . + 0x1B000;                /* ELF core */
        _edtcm_core = ABSOLUTE(.);
        _sdtcm_crashrec = ABSOLUTE(.);
        . = . + 0x1000;                 /* Crash record */
        _edtcm_crashrec = ABSOLUTE(.);
    } > dtcm

    /* Stabs debugging sections */

    .stab 0 : { *(.stab) }
    .stabstr 0 : { *(.stabstr) }
    .stab.excl 0 : { *(.stab.excl) }
    .stab.exclstr 0 : { *(.stab.exclstr) }
    .stab.index 0 : { *(.stab.index) }
    .stab.indexstr 0 : { *(.stab.indexstr) }
    .comment 0 : { *(.comment) }
    .debug_abbrev 0 : { *(.debug_abbrev) }
    .debug_info 0 : { *(.debug_info) }
    .debug_line 0 : { *(.debug_line) }
    .debug_pubnames 0 : { *(.debug_pubnames) }
    .debug_aranges 0 : { *(.debug_aranges) }
}
