#include "arch/signal_frame.h"
#include "exec/elf.h"
#include "exec/stack.h"
#include "mm/pmm.h"
#include "proc/landlock.h"

constexpr uint64_t EXEC_LOAD_BASE = 0x0000004000000000ull;
constexpr uint64_t INTERP_LOAD_BASE = 0x0000006000000000ull;

enum elf_load_status elf_load_program(struct user_address_space *as, struct vma_list *vmas,
                                      const struct elf_reader *reader, struct loaded_elf *out, char *interp_path,
                                      size_t path_cap) {
  if (interp_path == NULL || !elf_map_image(vmas, reader, EXEC_LOAD_BASE, out, interp_path, path_cap)) {
    return ELF_BAD_EXECUTABLE;
  }
  as->freebsd_abi = out->osabi == 9;
  if (interp_path[0] != '\0') {
    if (as->freebsd_abi) { return ELF_BAD_INTERPRETER; }
    struct vfs_node node;
    struct elf_reader loader;
    struct loaded_elf interp;
    if (!vfs_lookup(interp_path, &node) || !landlock_allowed(interp_path, &node, LL_EXEC) ||
        !elf_reader_from_vfs(&node, &loader) || !elf_map_image(vmas, &loader, INTERP_LOAD_BASE, &interp, NULL, 0) ||
        interp.osabi == 9) {
      return ELF_BAD_INTERPRETER;
    }
    for (size_t i = 0; i < vmas->count; ++i) {
      const struct vma *v = vma_at(vmas, i);
      if (v->type == VMA_FILE && v->file_node.ino == node.ino && v->file_node.dev_id == node.dev_id) {
        vma_name_file(vmas, v->start, interp_path);
      }
    }
    out->runtime_entry = interp.entry;
    out->at_base = interp.load_base;
  }
  if (!vma_insert(vmas, USER_STACK_TOP, USER_STACK_TOP + PAGE_SIZE, VMM_USER_READ | VMM_USER_EXEC, 0, VMA_ANON) ||
      !vmm_alloc_page(as, USER_STACK_TOP, VMM_USER_READ | VMM_USER_EXEC)) {
    return ELF_BAD_EXECUTABLE;
  }
  arch_write_sigreturn_code(pmm_phys_to_virt(vmm_user_to_phys(as, USER_STACK_TOP)));
  as->brk_base = out->brk_base;
  as->brk_current = out->brk_base;
  return ELF_LOADED;
}
