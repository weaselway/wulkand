#include "wk_pool.h"

#include <stdlib.h>
#include <string.h>
#include <windows.h>

/* Free ranges, sorted by offset. First fit. */
struct range {
   struct range *next;
   uint64_t offset, size;
};

static SRWLOCK lock = SRWLOCK_INIT;
static uint8_t *pool;
static struct range *free_ranges;
/* The section starts zeroed, so memory above this offset needs no memset. */
static uint64_t high_water;

void
wk_pool_init(void *base, uint64_t size)
{
   pool = base;
   high_water = 0;
   free_ranges = calloc(1, sizeof(*free_ranges));
   if (free_ranges)
      free_ranges->size = size;
}

struct wk_block *
wk_pool_alloc(uint64_t size)
{
   if (!size || size > UINT64_MAX - 0xffff)
      return NULL;
   const uint64_t align = size >= 0x10000 ? 0x10000 : 0x1000;
   size = (size + 0xfff) & ~0xfffull;

   struct wk_block *block = calloc(1, sizeof(*block));
   struct range *spare = calloc(1, sizeof(*spare));
   if (!block || !spare)
      goto fail;

   AcquireSRWLockExclusive(&lock);
   struct range **link = &free_ranges, *r;
   uint64_t offset = 0;
   for (; (r = *link); link = &r->next) {
      offset = (r->offset + align - 1) & ~(align - 1);
      if (offset - r->offset <= r->size && r->size - (offset - r->offset) >= size)
         break;
   }
   if (!r) {
      ReleaseSRWLockExclusive(&lock);
      goto fail;
   }

   const uint64_t end = r->offset + r->size;
   if (offset > r->offset) {
      r->size = offset - r->offset;
      if (end > offset + size) {
         *spare = (struct range){ r->next, offset + size, end - offset - size };
         r->next = spare;
         spare = NULL;
      }
   } else if (end > offset + size) {
      r->offset = offset + size;
      r->size = end - r->offset;
   } else {
      *link = r->next;
      free(r);
   }
   const uint64_t dirty_end = high_water;
   if (offset + size > high_water)
      high_water = offset + size;
   ReleaseSRWLockExclusive(&lock);

   free(spare);
   *block = (struct wk_block){ 1, offset, size, pool + offset };
   if (offset < dirty_end)
      memset(block->ptr, 0, (dirty_end - offset < size) ? dirty_end - offset : size);
   return block;

fail:
   free(block);
   free(spare);
   return NULL;
}

struct wk_block *
wk_block_ref(struct wk_block *block)
{
   InterlockedIncrement(&block->refs);
   return block;
}

void
wk_block_unref(struct wk_block *block)
{
   if (!block || InterlockedDecrement(&block->refs))
      return;

   AcquireSRWLockExclusive(&lock);
   struct range *prev = NULL, *next = free_ranges;
   while (next && next->offset < block->offset) {
      prev = next;
      next = next->next;
   }
   if (prev && prev->offset + prev->size == block->offset) {
      prev->size += block->size;
   } else {
      struct range *r = malloc(sizeof(*r));
      if (!r) /* leaks the block */
         goto out;
      *r = (struct range){ next, block->offset, block->size };
      if (prev)
         prev->next = r;
      else
         free_ranges = r;
      prev = r;
   }
   if (next && prev->offset + prev->size == next->offset) {
      prev->size += next->size;
      prev->next = next->next;
      free(next);
   }
out:
   ReleaseSRWLockExclusive(&lock);
   free(block);
}

#ifdef WK_POOL_TEST
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
int
main(void)
{
   enum { SIZE = 1 << 24, N = 64 };
   wk_pool_init(calloc(1, SIZE), SIZE);
   struct wk_block *b[N] = { 0 };
   srand(1);
   for (int i = 0; i < 200000; i++) {
      int k = rand() % N;
      if (b[k]) {
         for (uint64_t j = 0; j < b[k]->size; j += 0x1000)
            assert(b[k]->ptr[j] == (uint8_t)(k + 1)); /* no overlap */
         wk_block_unref(b[k]);
         b[k] = NULL;
      } else if ((b[k] = wk_pool_alloc(1 + rand() % (i % 7 ? 9000 : 900000)))) {
         for (uint64_t j = 0; j < b[k]->size; j += 0x1000) {
            assert(!b[k]->ptr[j]);
            b[k]->ptr[j] = k + 1;
         }
      }
   }
   for (int k = 0; k < N; k++)
      wk_block_unref(b[k]);
   assert(free_ranges && !free_ranges->next && free_ranges->size == SIZE);
   assert(!wk_pool_alloc(SIZE + 1));
   puts("pool test ok");
}
#endif
