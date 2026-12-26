/* Allocator for the memory section shared with the WSL2 VM ("the pool"). */
#ifndef WK_POOL_H
#define WK_POOL_H

#include <stdbool.h>
#include <stdint.h>

struct wk_block {
   volatile long refs;
   uint64_t offset; /* in the pool */
   uint64_t size;
   uint8_t *ptr;
};

void wk_pool_init(void *base, uint64_t size);

/* Returns zeroed memory with one reference, or NULL if the pool is full. */
struct wk_block *wk_pool_alloc(uint64_t size);
struct wk_block *wk_block_ref(struct wk_block *block);
void wk_block_unref(struct wk_block *block); /* NULL is fine */

#endif
