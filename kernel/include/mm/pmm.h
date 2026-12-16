#pragma once

#include "init/boot_info.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

constexpr int PAGE_SIZE = 4096;

struct pmm_stats {
  uint64_t alloc_attempts;
  uint64_t alloc_successes;
  uint64_t alloc_failures;
  uint64_t bitmap_words_scanned;
};

void pmm_init(uint64_t hhdm_offset, const struct spore_memmap_entry *memmap, uint32_t memmap_count);
typedef size_t (*pmm_reclaim_fn)(size_t pages);
void pmm_set_reclaimer(pmm_reclaim_fn reclaim);
uint64_t pmm_alloc_page(void);
uint64_t pmm_alloc_zero_page(void);
uint64_t pmm_alloc_contiguous_pages(uint64_t count);
void *pmm_phys_to_virt(uint64_t pa);
// The hosted CPU must observe kernel writes through physical aliases, too.
#ifdef __wasm__
void pmm_notify_write(const void *dst, size_t len);
#else
static inline void pmm_notify_write(const void *dst, size_t len) {
  (void)dst;
  (void)len;
}
#endif
void pmm_free_page(uint64_t pa);
bool pmm_retain_boot_page(uint64_t pa);
bool pmm_share_page(uint64_t pa);
bool pmm_is_last_ref(uint64_t pa);
uint16_t pmm_refcount(uint64_t pa);
uint64_t pmm_total_pages(void);
uint64_t pmm_free_pages(void);
uint64_t pmm_tracked_pages(void);
struct pmm_stats pmm_get_stats(void);
bool pmm_pin_page(uint64_t page);
bool pmm_page_pinned(uint64_t page);
void pmm_unpin_page(uint64_t page);
