/* Minimal C runtime declarations bound to msvcrt.dll (always present on Windows). */
#pragma once
#include <stddef.h>
#include <stdarg.h>
#include <stdint.h>
#define _CRTIMP __declspec(dllimport)
