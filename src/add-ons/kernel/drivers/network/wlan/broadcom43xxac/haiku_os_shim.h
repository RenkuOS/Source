/* SPDX-License-Identifier: MIT */
/*
 * Copyright 2026, Haiku b43ac port.
 * Pure-C OS primitive shim implemented in haiku_os.c using native Haiku
 * kernel headers, called by linux_compat.c without header collisions.
 */
#ifndef B43AC_HAIKU_OS_SHIM_H_
#define B43AC_HAIKU_OS_SHIM_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

void    *haiku_malloc(size_t size);
void    *haiku_malloc_flags(size_t size, bool atomic);
void    *haiku_calloc(size_t n, size_t size);
void    *haiku_calloc_flags(size_t n, size_t size, bool atomic);
void    *haiku_realloc(void *ptr, size_t size);
void    *haiku_realloc_flags(void *ptr, size_t size, bool atomic);
void     haiku_free(void *ptr);

void     haiku_vdprintf(const char *fmt, va_list ap);
void     haiku_dprintf(const char *fmt, ...);
void     haiku_panic(const char *msg);

int64_t  haiku_system_time_us(void);
void     haiku_spin_us(unsigned long us);
void     haiku_snooze_us(int64_t us);

unsigned long haiku_disable_interrupts(void);
void     haiku_restore_interrupts(unsigned long state);
bool     haiku_interrupts_enabled(void);

int32_t  haiku_create_sem(int32_t count, const char *name);
int32_t  haiku_delete_sem(int32_t sem);
int32_t  haiku_acquire_sem(int32_t sem);
int32_t  haiku_acquire_sem_timeout(int32_t sem, int64_t timeout_us);
int32_t  haiku_acquire_sem_nowait(int32_t sem);
int32_t  haiku_release_sem(int32_t sem);
int32_t  haiku_release_sem_noresched(int32_t sem);

int32_t  haiku_spawn_thread(int32_t (*fn)(void *), const char *name, void *arg);
void     haiku_wait_thread(int32_t tid);

int32_t  haiku_create_dma_area(const char *name, size_t size, bool force_32bit,
		void **out_virt, uint64_t *out_phys);
void     haiku_delete_dma_area(int32_t area);
bool     haiku_virt_to_phys_contig(const void *addr, size_t size, uint64_t *out_phys);

#ifdef __cplusplus
}
#endif

#endif /* B43AC_HAIKU_OS_SHIM_H_ */
