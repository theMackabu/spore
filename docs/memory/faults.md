# What happens on a page fault

A process has both a list of virtual memory areas and a page table. The areas describe
which addresses are valid, their access rights and any file backing. The table records
the physical pages the CPU can currently access. [Memory areas](../../kernel/mm/vma.c) · [Virtual memory manager](../../kernel/mm/vmm.c)

On a missing translation, the kernel looks up the area and checks the access. It can supply
an anonymous page or load bytes from the mapped file. On a write to a private copy-on-write
page, it resolves the write for that process. An access it cannot resolve raises `SIGSEGV`.
[Process fault handling](../../kernel/proc/memory/fault.c) · [Exception dispatch](../../kernel/arch/aarch64/exceptions.c)

[Shared file writeback](../files/cache.md) · [Linux mapping calls](../../kernel/abi/linux/shared/mm/mmap.c) · [Physical pages](pages.md)

The default locked-memory limit is 8 MiB. `mlock` faults in the selected
pages, while `mlock2` with `MLOCK_ONFAULT` tracks the range for later
access. `VmLck` in process status reports the locked size. Locked ranges
reject discard requests and a forked child begins without locks.

## User-managed faults

A `userfaultfd` can register missing pages of private, unlocked anonymous
mappings. Poll or read the descriptor from a second thread, then resolve the
page with `UFFDIO_COPY` or `UFFDIO_ZEROPAGE`. Both operations support deferred
wakeups with `UFFDIO_WAKE`. Closing the last descriptor drops the registrations.
Registration applies to user-mode faults in the creating address space.
Kernel copies into missing registered pages fail with `EFAULT`.
Write protection, minor faults, file-backed ranges and fork events are
unsupported. [Fault descriptor](../../kernel/abi/linux/shared/mm/userfault.c)
