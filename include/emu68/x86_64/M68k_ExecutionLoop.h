/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

// Native register assignments shared by the x86 translation units and loop.
#define M68K_NATIVE_D0_NUMBER 12
#define M68K_NATIVE_A0_NUMBER 13
#define M68K_NATIVE_A7_NUMBER 5
#define M68K_NATIVE_A7_NAME "rbp"
#define M68K_NATIVE_REGISTER_NAME_(number) "r" #number
#define M68K_NATIVE_REGISTER_NAME(number) M68K_NATIVE_REGISTER_NAME_(number)
