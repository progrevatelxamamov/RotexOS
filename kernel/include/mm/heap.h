/*
 * RotexOS - SMP Slab & Page-Backed Kernel Heap Allocator
 */

#ifndef ROTEX_MM_HEAP_H
#define ROTEX_MM_HEAP_H

#include <rotex/types.h>

void  kheap_init(void);
void *kmalloc(size_t size);
void *kzalloc(size_t size);
void *krealloc(void *ptr, size_t new_size);
void *kcalloc(size_t nmemb, size_t size);
void  kfree(void *ptr);

#endif /* ROTEX_MM_HEAP_H */
