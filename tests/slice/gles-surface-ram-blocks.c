/* A surface's pages are re-armed for write tracking one physically contiguous run at a time, and a run stops at the
 * end of its RAM block: RAM blocks can lie back to back in the RAM offsets, and physmem's clear asserts its range
 * inside one block. A guest that maps DRAM's last page and the next block's first at consecutive addresses and binds
 * a surface over them aborted the host at the next draw that sampled it.
 *
 * SLICE hw/arm/gles-host.c fn gles_dirty_batch gles_surface_changed
 * PKG glib-2.0
 */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <glib.h>

#define TARGET_PAGE_BITS 12
#define TARGET_PAGE_SIZE (1u << TARGET_PAGE_BITS)
#define DIRTY_MEMORY_VGA 0
typedef uint64_t ram_addr_t;
typedef struct {
    unsigned npages;
    uint64_t gen;
    ram_addr_t pages[4];
} GLESSurface;
static uint64_t *gles_page_gen, gles_gen;
static size_t gles_page_gen_len;

/* Two blocks back to back: [0, 32 pages) and [32 pages, 64 pages). Every page dirty. */
#define BLOCK ((ram_addr_t)32 * TARGET_PAGE_SIZE)
static void gles_ram_block_range(ram_addr_t ram, ram_addr_t *lo, ram_addr_t *hi)
{
    *lo = ram < BLOCK ? 0 : BLOCK;
    *hi = *lo + BLOCK;
}
static ram_addr_t block_of(ram_addr_t ram) { return ram / BLOCK; }
static bool physical_memory_get_dirty_flag(ram_addr_t addr, unsigned client) { return true; }
static unsigned clears, rearms;
/* LT_GL_DIRTY_BATCH=off: a clear and a TLB walk per run */
static uint64_t physical_memory_test_and_clear_dirty(ram_addr_t start, ram_addr_t length, unsigned client,
                                                     unsigned long *bmap)
{
    assert(block_of(start) == block_of(start + length - 1));   /* as physmem asserts */
    clears++;
    return 0;
}
/* the default: the bits per run, then one TLB walk for every run cleared */
static bool physical_memory_test_and_clear_dirty_bits(ram_addr_t start, ram_addr_t length, unsigned client)
{
    assert(block_of(start) == block_of(start + length - 1));   /* as physmem asserts */
    clears++;
    return true;
}
static void tlb_reset_dirty_ranges_all(const ram_addr_t *start, const ram_addr_t *len, unsigned n)
{
    for (unsigned i = 0; i < n; i++) assert(block_of(start[i]) == block_of(start[i] + len[i] - 1));
    rearms += n;
}
#define qatomic_set(p, v) (*(p) = (v))
#define QEMU_LOCK_GUARD(l)
static int gles_page_gen_lock;
#include "slice.h"

int main(void)
{
    /* Two pages of each block, one contiguous span of offsets: two runs. */
    GLESSurface s = { .npages = 4, .pages = { BLOCK - 2 * TARGET_PAGE_SIZE, BLOCK - TARGET_PAGE_SIZE, BLOCK,
                                              BLOCK + TARGET_PAGE_SIZE } };
    assert(gles_surface_changed(&s) && clears == 2 && rearms == 2);
    /* Inside one block it is still one. */
    clears = rearms = 0;
    for (unsigned i = 0; i < 4; i++) s.pages[i] = TARGET_PAGE_SIZE * (4 + i);
    assert(gles_surface_changed(&s) && clears == 1 && rearms == 1);
    g_free(gles_page_gen);
    return 0;
}
