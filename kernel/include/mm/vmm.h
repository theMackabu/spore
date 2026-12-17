#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
  VMM_USER_READ = 1u << 0,
  VMM_USER_WRITE = 1u << 1,
  VMM_USER_EXEC = 1u << 2,
  VMM_MAP_SHARED = 1u << 3,
  VMM_MAP_FILE_CACHE = 1u << 4,
};

enum vmm_access {
  VMM_ACCESS_READ,
  VMM_ACCESS_WRITE,
  VMM_ACCESS_EXEC,
};

constexpr uint64_t USER_MMAP_BASE = 0x0000007000000000ull;
#ifdef SPORE_NATIVE_PORT
constexpr uint64_t USER_VA_LIMIT = 1ull << 47;
#else
constexpr uint64_t USER_VA_LIMIT = 1ull << 48;
#endif

enum {
  MDWE_REFUSE_EXEC_GAIN = 1u << 0,
  MDWE_NO_INHERIT = 1u << 1,
};

struct user_address_space {
  uint64_t context_id;
  struct text_shadow *shadows;
  uint64_t root_pa;
  uint64_t hhdm_offset;
  bool freebsd_abi;
  uint8_t mdwe;
  bool detached_file_pages;
  bool has_buffer_pins;
  uint64_t resident_pages;
  uint64_t peak_resident_pages;
  uint64_t arg_start;
  uint64_t arg_end;
  uint64_t env_start, env_end;
  uint64_t auxv[20][2];
  size_t auxv_size;
  uint64_t brk_base;
  uint64_t brk_current;
  uint64_t mmap_base;
};

static inline uint8_t vmm_inherited_mdwe(const struct user_address_space *as) {
  return (as->mdwe & MDWE_NO_INHERIT) ? 0 : as->mdwe;
}

// A fresh mapping can start executable. An existing one must already have
// execute permission, and neither may be writable and executable together.
static inline bool vmm_mdwe_denies(const struct user_address_space *as, uint32_t prot, const uint32_t *previous) {
  return (as->mdwe & MDWE_REFUSE_EXEC_GAIN) && (prot & VMM_USER_EXEC) &&
         ((prot & VMM_USER_WRITE) || (previous && !(*previous & VMM_USER_EXEC)));
}

bool vmm_text_breakpoint(struct user_address_space *as, uint64_t va, uint32_t value);
void vmm_restore_text(struct user_address_space *as, uint64_t start, uint64_t end);
bool vmm_user_init(struct user_address_space *as, uint64_t hhdm_offset);
bool vmm_map_page(struct user_address_space *as, uint64_t va, uint64_t pa, uint32_t flags);
bool vmm_map_page_cow(struct user_address_space *as, uint64_t va, uint64_t pa, uint32_t flags);
bool vmm_alloc_page(struct user_address_space *as, uint64_t va, uint32_t flags);
enum vmm_clone_mode { VMM_FORK, VMM_SNAPSHOT };
bool vmm_clone(struct user_address_space *dst, struct user_address_space *src, enum vmm_clone_mode mode);
void vmm_destroy(struct user_address_space *as);
bool vmm_handle_write_fault(struct user_address_space *as, uint64_t va);
bool vmm_is_mapped(const struct user_address_space *as, uint64_t va);
bool vmm_move_range(struct user_address_space *as, uint64_t from, uint64_t to, uint64_t bytes);
void vmm_unmap_range(struct user_address_space *as, uint64_t start, uint64_t end);
void vmm_protect_range(struct user_address_space *as, uint64_t start, uint64_t end, uint32_t flags);
typedef bool (*vmm_page_visitor)(void *ctx, uint64_t va, uint64_t pa);
bool vmm_visit_detached(const struct user_address_space *as, uint64_t start, uint64_t end, vmm_page_visitor visit,
                        void *ctx);
struct vmm_rss {
  uint64_t resident, proportional_bytes, anonymous;
};
void vmm_count_rss(const struct user_address_space *as, uint64_t start, uint64_t end, struct vmm_rss *usage);
size_t vmm_mapped_pages_in_range(const struct user_address_space *as, uint64_t start, uint64_t end);
uint64_t vmm_user_to_phys(const struct user_address_space *as, uint64_t va);
bool vmm_user_range_accessible(const struct user_address_space *as, uint64_t va, size_t len, enum vmm_access access);
bool vmm_user_buffer_accessible(const struct user_address_space *as, uint64_t va, size_t len, enum vmm_access access);
void *vmm_direct_user_buffer(const struct user_address_space *as, uint64_t va, size_t len, enum vmm_access access);
bool vmm_copy_to_user(const struct user_address_space *as, uint64_t dst, const void *src, size_t len);
bool vmm_copy_from_user(const struct user_address_space *as, void *dst, uint64_t src, size_t len);
void vmm_install_user(const struct user_address_space *as);
uint64_t vmm_pin_writable(struct user_address_space *as, uint64_t va);
