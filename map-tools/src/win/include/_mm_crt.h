/* Minimal C library declarations for building the map tools for Windows
 * with clang against msvcrt.dll (no MinGW / MSVC needed). Only what the
 * tools use. */
#ifndef MM_CRT_H
#define MM_CRT_H
#include <stddef.h>
#include <stdarg.h>
#include <stdint.h>
#define MM_IMP __declspec(dllimport)
#endif
