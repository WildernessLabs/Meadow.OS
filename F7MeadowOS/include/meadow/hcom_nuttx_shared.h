/****************************************************************************
 * \include\meadow\hcom_nuttx_shared.h
 *
 *   Copyright (C) 2019 - 2025 Wilderness Labs. All rights reserved.
 *   Author:  Wilderness Labs
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 * 3. Neither the name NuttX nor the names of its contributors may be
 *    used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
 * COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS
 * OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN
 * ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 *
 ****************************************************************************/
#pragma once

// clang-format off

// This file is copied from repo on each build.
// To modify this file the repo version must be changed and committed.
//
// Clang formatting is turned off as it will convert the ### to ## #
// which breaks the substitution script.

// Update the following for each release build
#define HCOM_DEVICE_INFO_PRODUCT "Meadow"
#define HCOM_DEVICE_INFO_MODEL "F7Micro"
#if defined(__clang_analyzer__) || defined(__CPPCHECK__)
//
// clang-tidy (clang-tidy.sh, CLion) and cppcheck (run-checks.sh) read this file unstamped, where
// the ### placeholders are not valid C, so they are given these values instead.
//
#define HCOM_DEVICE_INFO_MAJOR 0
#define HCOM_DEVICE_INFO_MINOR 0
#define HCOM_DEVICE_INFO_REVISION 0
#define HCOM_DEVICE_INFO_BUILD 0
#define HCOM_DEVICE_INFO_BUILD_DAY 1
#define HCOM_DEVICE_INFO_BUILD_MONTH 1
#define HCOM_DEVICE_INFO_BUILD_MONTH_NAME "Jan"
#define HCOM_DEVICE_INFO_BUILD_YEAR 0
#define HCOM_DEVICE_INFO_BUILD_HOUR 0
#define HCOM_DEVICE_INFO_BUILD_MINUTE 0
#define HCOM_DEVICE_INFO_BUILD_SECOND 0
#define HCOM_DEVICE_INFO_BUILD_HASH_STRING ""
#define HCOM_DEVICE_INFO_BUILD_HASH_NUMBER 0
#define HCOM_DEVICE_INFO_BUILD_EPOCH_TIME 0
#define HCOM_DEVICE_INFO_GIT_REF ""
#else
#define HCOM_DEVICE_INFO_MAJOR ###VERSION_MAJOR###
#define HCOM_DEVICE_INFO_MINOR ###VERSION_MINOR###
#define HCOM_DEVICE_INFO_REVISION ###VERSION_REVISION###
#define HCOM_DEVICE_INFO_BUILD ###VERSION_BUILD###
#define HCOM_DEVICE_INFO_BUILD_DAY ###BUILD_DAY###
#define HCOM_DEVICE_INFO_BUILD_MONTH ###BUILD_MONTH###
#define HCOM_DEVICE_INFO_BUILD_MONTH_NAME "###BUILD_MONTH_NAME###"
#define HCOM_DEVICE_INFO_BUILD_YEAR ###BUILD_YEAR###
#define HCOM_DEVICE_INFO_BUILD_HOUR ###BUILD_HOUR###
#define HCOM_DEVICE_INFO_BUILD_MINUTE ###BUILD_MINUTE###
#define HCOM_DEVICE_INFO_BUILD_SECOND ###BUILD_SECOND###
#define HCOM_DEVICE_INFO_BUILD_HASH_STRING "###BUILD_HASH_STRING###"
#define HCOM_DEVICE_INFO_BUILD_HASH_NUMBER ###BUILD_HASH###
#define HCOM_DEVICE_INFO_BUILD_EPOCH_TIME ###BUILD_EPOCH_TIME###
#define HCOM_DEVICE_INFO_GIT_REF "###MEADOW_GIT_REF###"
#endif

#define HCOM_DEVICE_INFO_DATE_FORMAT "%02d %s 20%02d %02d:%02d:%02d UTC"
#define HCOM_VERSION_FORMAT_STRING "%d.%d.%d.%d, built " HCOM_DEVICE_INFO_DATE_FORMAT " (%08x/%s)"
#define HCOM_DEVICE_INFO_PROCESSOR_TYPE "STM32F777IIK6"
#define HCOM_DEVICE_INFO_COPROCESSOR_TYPE "ESP32"

// clang-format on
