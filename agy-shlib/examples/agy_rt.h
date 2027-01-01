#pragma once
/**
 * @file agy_rt.h
 * @brief Minimal portable runtime header for Agy-ShLib apps (.elf) and libs (.lib).
 *        Works unchanged on Pico 2 (ET_REL) and Host Linux (.so / -rdynamic).
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __linux__
#include <stdio.h>
#include <stdlib.h>
static inline void* agy_vmalloc(size_t n) { return calloc(1, n ? n : 1); }
static inline void  agy_vfree(void* p)    { free(p); }
#else
#ifdef __cplusplus
extern "C" {
#endif
int   printf(const char* fmt, ...);
void* tlb_vmalloc(size_t bytes);
void  tlb_vfree(void* ptr);
#ifdef __cplusplus
}
#endif
static inline void* agy_vmalloc(size_t n) { return tlb_vmalloc(n); }
static inline void  agy_vfree(void* p)    { tlb_vfree(p); }
#endif
