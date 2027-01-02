#pragma once
/**
 * @file agy_rt.h
 * @brief Minimal portable runtime header for Agy-ShLib apps (.elf) and libs (.lib).
 *        Works unchanged on Pico 2 (ET_REL) and Host Linux (.so / -rdynamic).
 */

#include <stddef.h>
#include <stdint.h>

#define AGY_SHM_CREAT (1u << 0)
#define AGY_SHM_EXCL  (1u << 1)
#define AGY_SHM_TRUNC (1u << 2)

#define TLB_SHM_CREAT (1u << 0)
#define TLB_SHM_EXCL  (1u << 1)
#define TLB_SHM_TRUNC (1u << 2)

#ifdef __linux__
#include <stdio.h>
#include <stdlib.h>
static inline void*    agy_vmalloc(size_t n)   { return calloc(1, n ? n : 1); }
static inline void     agy_vfree(void* p)      { free(p); }
static inline int      agy_should_stop(void)   { return 0; }
static inline void     agy_thread_yield(void)  {}
static inline void     agy_sleep_ms(uint32_t)  {}
static inline uint32_t agy_ticks_ms(void)      { return 0u; }
static inline uint32_t agy_core_id(void)       { return 0u; }
#else
#ifdef __cplusplus
extern "C" {
#endif
int      printf(const char* fmt, ...);
void*    tlb_vmalloc(size_t bytes);
void     tlb_vfree(void* ptr);
void*    tlb_shm_open(const char* name, size_t bytes, uint32_t flags);
int      tlb_shm_close(const char* name);
int      tlb_shm_unlink(const char* name);
void*    agy_shm_base(void);
size_t   agy_shm_size(void);
void*    agy_shm_open(const char* name, size_t bytes, uint32_t flags);
int      agy_shm_close(const char* name);
int      agy_shm_unlink(const char* name);
int      agy_should_stop(void);
void     agy_thread_yield(void);
void     agy_sleep_ms(uint32_t ms);
uint32_t agy_ticks_ms(void);
uint32_t agy_core_id(void);
#ifdef __cplusplus
}
#endif
static inline void* agy_vmalloc(size_t n) { return tlb_vmalloc(n); }
static inline void  agy_vfree(void* p)    { tlb_vfree(p); }
#endif
