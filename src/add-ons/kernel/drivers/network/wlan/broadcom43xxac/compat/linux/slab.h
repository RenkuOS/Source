/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_SLAB_H
#define _LINUX_SLAB_H

#include <linux/types.h>
#include <linux/kernel.h>

#define GFP_KERNEL  0x0001U
#define GFP_ATOMIC  0x0002U
#define GFP_DMA     0x0004U
#define GFP_DMA32   0x0008U
#define __GFP_ZERO  0x0100U
#define __GFP_NOWARN 0x0200U

void *kmalloc(size_t size, gfp_t flags);
void *kzalloc(size_t size, gfp_t flags);
void *kcalloc(size_t n, size_t size, gfp_t flags);
void *kmalloc_array(size_t n, size_t size, gfp_t flags);
void *krealloc(const void *p, size_t new_size, gfp_t flags);
void *kmemdup(const void *src, size_t len, gfp_t gfp);
void  kfree(const void *p);
void  kvfree(const void *p);

#define vmalloc(size)        kmalloc((size), GFP_KERNEL)
#define vzalloc(size)        kzalloc((size), GFP_KERNEL)
#define vfree(p)             kfree(p)
#define kvmalloc(size, gfp)  kmalloc((size), (gfp))
#define kvzalloc(size, gfp)  kzalloc((size), (gfp))

#endif /* _LINUX_SLAB_H */
