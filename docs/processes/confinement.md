# Credentials and confinement

A domain tracks real, effective and saved user and group IDs, plus supplementary groups.
Exec uses file ownership and mode when applying new credentials. Descriptor limits and
CPU budgets also belong to the domain. [Credentials](../../kernel/proc/lifecycle/domain.c) · [Resource limits](../../kernel/abi/linux/shared/proc/limits.c)

In the guest shell, `confine fs:/tmp /bin/ls /tmp` runs one command with a filesystem
policy. Other profiles limit system calls, mapped pages or outgoing network endpoints.
The kernel checks a new profile against any existing restrictions before installing it.
[Policy parser](../../kernel/proc/policy/manifest.rs) · [Enforcement](../../kernel/proc/policy/policy.c) · [Guest policy checks](../../userland/tests/integration/policy.c)

[Shell commands](../userland/shell.md) · [Process lifecycle](lifecycle.md)

## Landlock filesystem rules

Spore reports Landlock ABI 1. A single-threaded caller with `no_new_privs`
or `CAP_SYS_ADMIN` can restrict itself with path-beneath rules on ext2 or
tmpfs. The kernel retains the rule inodes, resolves links, and evaluates
each layer independently. Adding rules to an already applied ruleset
does not expand the caller's rights. New threads, forked children and
replacement programs inherit the restrictions.

The first ABI covers execution, opening files and directories, removing
entries and creating objects. Reparenting is denied. Existing descriptors
retain their access. Later ABI features such as network rules, device
ioctl restrictions and a separate truncate right are unsupported.
[Rule handling](../../kernel/abi/linux/shared/proc/landlock.c) ·
[Linux ABI reference](https://docs.kernel.org/userspace-api/landlock.html)
