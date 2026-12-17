#include "arch/smp.h"
#include "proc/memory.h"
#include "proc/thread.h"

struct rseq_area {
  uint32_t cpu_start, cpu;
  uint64_t cs;
  uint32_t flags, node, cid, pad;
};
static_assert(sizeof(struct rseq_area) == 32);
struct rseq_cs {
  uint32_t version, flags;
  uint64_t start, length, abort;
};

static bool read_user(struct thread *t, uint64_t addr, void *value, size_t len) {
  return cell_domain_ensure_user_range(t->domain, addr, len, VMM_ACCESS_READ) &&
         vmm_copy_from_user(cell_domain_as(t->domain), value, addr, len);
}

static bool update_cpu(struct thread *t, uint64_t addr, uint32_t cpu) {
  uint32_t ids[] = {cpu == UINT32_MAX ? 0 : cpu, cpu};
  uint32_t topology[] = {0, ids[0]};
  if (!cell_domain_ensure_user_range(t->domain, addr, sizeof(struct rseq_area), VMM_ACCESS_WRITE)) { return false; }
  struct user_address_space *as = cell_domain_as(t->domain);
  if (!vmm_copy_to_user(as, addr + offsetof(struct rseq_area, node), topology, sizeof(topology)) ||
      !vmm_copy_to_user(as, addr, ids, sizeof(ids))) {
    return false;
  }
  t->rseq_cpu = cpu;
  return true;
}

int cell_rseq(uint64_t addr, unsigned size, unsigned flags, uint32_t signature) {
  struct thread *t = cell_current_thread_internal();
  if (flags > 1 || size != sizeof(struct rseq_area) || (addr & 31)) { return -22; }
  if (t->rseq_addr) {
    if (t->rseq_addr != addr) { return -22; }
    if (t->rseq_signature != signature) { return -1; }
    if (!flags) { return -16; }
    if (!update_cpu(t, addr, UINT32_MAX)) { return -14; }
    t->rseq_addr = 0;
    return 0;
  }
  if (flags) { return -22; }
  if (!addr || !update_cpu(t, addr, smp_current_cpu())) { return -14; }
  t->rseq_addr = addr;
  t->rseq_signature = signature;
  return 0;
}

bool cell_rseq_resume(struct thread *t, struct trap_frame *frame, bool signal) {
  uint64_t addr = t->rseq_addr;
  struct rseq_area area;
  if (!read_user(t, addr, &area, sizeof(area))) { return false; }
  uint32_t cpu = signal ? t->rseq_cpu : smp_current_cpu();
  if (area.cs) {
    struct rseq_cs cs;
    if (!read_user(t, area.cs, &cs, sizeof(cs)) || cs.version || cs.start >= USER_VA_LIMIT ||
        cs.length > USER_VA_LIMIT - cs.start || cs.abort < 4 || cs.abort >= USER_VA_LIMIT ||
        (cs.abort >= cs.start && cs.abort - cs.start < cs.length)) {
      return false;
    }
#if !defined(SPORE_NATIVE_PORT)
    uint64_t *pc = &frame->elr_el1;
#elif defined(__x86_64__)
    uint64_t *pc = &frame->rip;
#else
    uint64_t *pc = &frame->pc;
#endif
    bool inside = *pc >= cs.start && *pc - cs.start < cs.length;
    unsigned event = signal ? 2 : 1 | (cpu != t->rseq_cpu ? 4 : 0);
    if (!inside || (event & ~(area.flags | cs.flags))) {
      uint64_t zero = 0;
      if (!vmm_copy_to_user(cell_domain_as(t->domain), addr + offsetof(struct rseq_area, cs), &zero, sizeof(zero))) {
        return false;
      }
      if (inside) {
        uint32_t signature;
        if (!read_user(t, cs.abort - 4, &signature, sizeof(signature)) || signature != t->rseq_signature) {
          return false;
        }
        *pc = cs.abort;
      }
    }
  }
  return signal || update_cpu(t, addr, cpu);
}
