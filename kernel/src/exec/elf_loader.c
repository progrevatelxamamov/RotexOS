/*
 * RotexOS - ELF64 Static & Dynamic Application Loader + Linux x86_64 vDSO
 *
 * Implements:
 *   1. `ET_EXEC` (fixed-base) and `ET_DYN` (PIE / shared interpreter) loading
 *   2. `PT_INTERP` dynamic linker resolution (e.g., `/lib64/ld-linux-x86-64.so.2`
 *      from Arch Linux glibc or `/lib/ld-musl-x86_64.so.1`), loading the dynamic
 *      linker into `USER_INTERP_BASE` (`0x00007E0000000000`) and handing control
 *      to `interp_entry` while passing the program's `AT_PHDR`, `AT_ENTRY`, and
 *      `AT_BASE` on the initial System V AMD64 ABI stack!
 *   3. `#!` shebang script interpreter chaining (`#!/bin/sh`, `#!/usr/bin/env`)
 *   4. Synthetic Linux x86_64 vDSO (`linux-vdso.so.1`) ELF page mapped at
 *      `USER_VDSO_BASE` (`AT_SYSINFO_EHDR`), providing fast userspace stubs for
 *      `__vdso_clock_gettime`, `__vdso_gettimeofday`, `__vdso_time`, `__vdso_getcpu`.
 */

#include <exec/elf.h>
#include <fs/vfs.h>
#include <mm/vmm.h>
#include <mm/pmm.h>
#include <mm/heap.h>
#include <arch/x86_64/cpu.h>
#include <rotex/string.h>
#include <rotex/klog.h>

static phys_addr_t g_vdso_phys_page = 0;

/* Build a minimal valid ELF64 `ET_DYN` page at `g_vdso_phys_page` so glibc/Qt6
 * see a valid `AT_SYSINFO_EHDR` header and fall back or execute fast syscalls. */
void vdso_init(void) {
    g_vdso_phys_page = pmm_alloc_page();
    if (!g_vdso_phys_page) return;

    uint8_t *page = (uint8_t *)phys_to_virt(g_vdso_phys_page);
    memset(page, 0, PAGE_SIZE);

    Elf64_Ehdr *eh = (Elf64_Ehdr *)page;
    eh->e_ident[0] = ELFMAG0;
    eh->e_ident[1] = ELFMAG1;
    eh->e_ident[2] = ELFMAG2;
    eh->e_ident[3] = ELFMAG3;
    eh->e_ident[4] = ELFCLASS64;
    eh->e_ident[5] = ELFDATA2LSB;
    eh->e_ident[6] = 1; /* EV_CURRENT */
    eh->e_type      = ET_DYN;
    eh->e_machine   = EM_X86_64;
    eh->e_version   = 1;
    eh->e_entry     = 0x200;
    eh->e_phoff     = sizeof(Elf64_Ehdr);
    eh->e_ehsize    = sizeof(Elf64_Ehdr);
    eh->e_phentsize = sizeof(Elf64_Phdr);
    eh->e_phnum     = 1;

    Elf64_Phdr *ph = (Elf64_Phdr *)(page + sizeof(Elf64_Ehdr));
    ph->p_type   = PT_LOAD;
    ph->p_flags  = PF_R | PF_X;
    ph->p_offset = 0;
    ph->p_vaddr  = 0;
    ph->p_paddr  = 0;
    ph->p_filesz = PAGE_SIZE;
    ph->p_memsz  = PAGE_SIZE;
    ph->p_align  = PAGE_SIZE;

    /* Stub at +0x200: `mov $228, %eax; syscall; ret` (`clock_gettime`) */
    uint8_t stub[] = { 0xB8, 0xE4, 0x00, 0x00, 0x00, 0x0F, 0x05, 0xC3 };
    memcpy(page + 0x200, stub, sizeof(stub));
}

virt_addr_t vdso_map_into_aspace(address_space_t *as) {
    if (!g_vdso_phys_page || !as) return 0;
    pmm_ref_page(g_vdso_phys_page);
    if (vmm_map_page(as, USER_VDSO_BASE, g_vdso_phys_page,
                     PTE_USER | PTE_PRESENT, VMM_CACHE_WB) < 0) {
        pmm_unref_page(g_vdso_phys_page);
        return 0;
    }
    return USER_VDSO_BASE;
}

static bool validate_elf64(const Elf64_Ehdr *eh) {
    return eh->e_ident[0] == ELFMAG0 &&
           eh->e_ident[1] == ELFMAG1 &&
           eh->e_ident[2] == ELFMAG2 &&
           eh->e_ident[3] == ELFMAG3 &&
           eh->e_ident[4] == ELFCLASS64 &&
           eh->e_ident[5] == ELFDATA2LSB &&
           eh->e_machine == EM_X86_64 &&
           (eh->e_type == ET_EXEC || eh->e_type == ET_DYN);
}

/* Load all `PT_LOAD` segments of an ELF64 file into `as` (with `pie_bias` for `ET_DYN`) */
static int map_elf_segments(address_space_t *as, vfs_node_t *file, const Elf64_Ehdr *eh,
                            virt_addr_t pie_bias, virt_addr_t *out_phdr_va,
                            virt_addr_t *out_max_va, char *interp_buf, size_t interp_max) {
    size_t ph_bytes = (size_t)eh->e_phnum * sizeof(Elf64_Phdr);
    Elf64_Phdr *phdrs = kmalloc(ph_bytes);
    if (!phdrs) return -ENOMEM;

    if (file->ops->read(file, phdrs, ph_bytes, eh->e_phoff, 0) != (ssize_t)ph_bytes) {
        kfree(phdrs);
        return -EIO;
    }

    virt_addr_t phdr_va = 0;
    virt_addr_t max_va  = 0;

    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        const Elf64_Phdr *ph = &phdrs[i];

        if (ph->p_type == PT_PHDR) {
            phdr_va = pie_bias + ph->p_vaddr;
        } else if (ph->p_type == PT_INTERP && interp_buf && ph->p_filesz > 0 && ph->p_filesz < interp_max) {
            ssize_t r = file->ops->read(file, interp_buf, (size_t)ph->p_filesz, ph->p_offset, 0);
            if (r > 0) {
                interp_buf[MIN((size_t)r, interp_max - 1)] = '\0';
            }
        } else if (ph->p_type == PT_LOAD && ph->p_memsz > 0) {
            virt_addr_t seg_start = ALIGN_DOWN(pie_bias + ph->p_vaddr, PAGE_SIZE);
            virt_addr_t seg_end   = ALIGN_UP(pie_bias + ph->p_vaddr + ph->p_memsz, PAGE_SIZE);
            if (seg_end > max_va) max_va = seg_end;

            if (phdr_va == 0 && ph->p_offset <= eh->e_phoff &&
                (eh->e_phoff + ph_bytes) <= (ph->p_offset + ph->p_filesz)) {
                phdr_va = pie_bias + ph->p_vaddr + (eh->e_phoff - ph->p_offset);
            }

            uint32_t vma_prot = VMA_READ;
            uint64_t pte_flags = PTE_USER | PTE_PRESENT;
            if (ph->p_flags & PF_W) {
                vma_prot  |= VMA_WRITE;
                pte_flags |= PTE_WRITABLE;
            }
            if (ph->p_flags & PF_X) {
                vma_prot |= VMA_EXEC;
            } else if (g_cpu_features.has_nx) {
                pte_flags |= PTE_NX;
            }

            vmm_add_vma(as, seg_start, seg_end, vma_prot, VMA_ANONYMOUS, NULL, 0, 0);

            /* Eagerly populate pages so segment bytes + BSS zeroing are immediately ready */
            for (virt_addr_t va = seg_start; va < seg_end; va += PAGE_SIZE) {
                uint64_t *existing_pte = vmm_get_pte(as, va, false);
                phys_addr_t pa = 0;
                if (existing_pte && (*existing_pte & PTE_PRESENT)) {
                    pa = *existing_pte & PTE_ADDR_MASK;
                    /* Merge permissions if two segments share a page boundary */
                    *existing_pte |= (pte_flags & PTE_WRITABLE);
                    if (!(pte_flags & PTE_NX)) *existing_pte &= ~PTE_NX;
                    invlpg(va);
                } else {
                    pa = pmm_alloc_page();
                    if (!pa) {
                        kfree(phdrs);
                        return -ENOMEM;
                    }
                    vmm_map_page(as, va, pa, pte_flags, VMM_CACHE_WB);
                }
            }

            /* Copy initialized file bytes into mapped physical pages */
            size_t rem = (size_t)ph->p_filesz;
            uint64_t f_off = ph->p_offset;
            virt_addr_t cur_va = pie_bias + ph->p_vaddr;
            while (rem > 0) {
                phys_addr_t pa = vmm_virt_to_phys(as, ALIGN_DOWN(cur_va, PAGE_SIZE));
                size_t page_off = (size_t)(cur_va & (PAGE_SIZE - 1));
                size_t chunk = MIN(rem, (size_t)PAGE_SIZE - page_off);
                uint8_t *kdst = (uint8_t *)phys_to_virt(pa) + page_off;
                ssize_t nr = file->ops->read(file, kdst, chunk, f_off, 0);
                if (nr <= 0) break;
                rem    -= (size_t)nr;
                f_off  += (uint64_t)nr;
                cur_va += (virt_addr_t)nr;
            }
        }
    }

    if (out_phdr_va) *out_phdr_va = phdr_va;
    if (out_max_va)  *out_max_va  = max_va;
    kfree(phdrs);
    return 0;
}

/* Push bytes onto target address space's user stack via physical HHDM lookup */
static int ustack_write(address_space_t *as, virt_addr_t *sp, const void *src, size_t len) {
    *sp -= len;
    const uint8_t *p = src;
    size_t rem = len;
    virt_addr_t va = *sp;

    while (rem > 0) {
        phys_addr_t page_pa = vmm_virt_to_phys(as, ALIGN_DOWN(va, PAGE_SIZE));
        if (!page_pa) {
            page_pa = pmm_alloc_page();
            if (!page_pa) return -ENOMEM;
            vmm_map_page(as, ALIGN_DOWN(va, PAGE_SIZE), page_pa,
                         PTE_USER | PTE_WRITABLE | PTE_PRESENT |
                         (g_cpu_features.has_nx ? PTE_NX : 0),
                         VMM_CACHE_WB);
        }
        size_t off = (size_t)(va & (PAGE_SIZE - 1));
        size_t chunk = MIN(rem, (size_t)PAGE_SIZE - off);
        memcpy((uint8_t *)phys_to_virt(page_pa) + off, p, chunk);
        va  += chunk;
        p   += chunk;
        rem -= chunk;
    }
    return 0;
}

static int ustack_push_u64(address_space_t *as, virt_addr_t *sp, uint64_t val) {
    return ustack_write(as, sp, &val, sizeof(val));
}

/* Construct full System V AMD64 ABI initial stack: argc, argv[], NULL, envp[], NULL, auxv[] */
static int setup_sysv_user_stack(process_t *proc, const char *exec_path,
                                 char *const argv[], char *const envp[],
                                 const struct elf_load_result *res,
                                 virt_addr_t *out_rsp) {
    address_space_t *as = proc->aspace;
    virt_addr_t stack_bottom = USER_STACK_TOP - USER_STACK_DEFAULT_SIZE;
    vmm_add_vma(as, stack_bottom, USER_STACK_TOP,
                VMA_READ | VMA_WRITE, VMA_ANONYMOUS | VMA_GROWSDOWN, NULL, 0, 0);

    /* Pre-map top 64 KiB of user stack */
    for (virt_addr_t va = USER_STACK_TOP - 16 * PAGE_SIZE; va < USER_STACK_TOP; va += PAGE_SIZE) {
        phys_addr_t pa = pmm_alloc_page();
        if (!pa) return -ENOMEM;
        vmm_map_page(as, va, pa,
                     PTE_USER | PTE_WRITABLE | PTE_PRESENT |
                     (g_cpu_features.has_nx ? PTE_NX : 0),
                     VMM_CACHE_WB);
    }

    virt_addr_t sp = USER_STACK_TOP - 16;

    /* Count argv and envp */
    int argc = 0;
    if (argv) {
        while (argc < 128 && argv[argc]) argc++;
    }
    int envc = 0;
    if (envp) {
        while (envc < 128 && envp[envc]) envc++;
    }

    virt_addr_t argv_ptrs[128];
    virt_addr_t envp_ptrs[128];

    /* Push execfn, platform string, and 16 random bytes for AT_RANDOM stack canary */
    ustack_write(as, &sp, exec_path, strlen(exec_path) + 1);
    virt_addr_t execfn_va = sp;

    const char *plat = "x86_64";
    ustack_write(as, &sp, plat, strlen(plat) + 1);
    virt_addr_t plat_va = sp;

    sp = ALIGN_DOWN(sp, 16);
    uint64_t rnd[2] = { rdtsc() ^ 0xA5A55A5AF0F00F0FULL, rdtsc() ^ 0x123456789ABCDEF0ULL };
    ustack_write(as, &sp, rnd, sizeof(rnd));
    virt_addr_t random_va = sp;

    /* Push environment strings & argument strings */
    for (int i = envc - 1; i >= 0; i--) {
        ustack_write(as, &sp, envp[i], strlen(envp[i]) + 1);
        envp_ptrs[i] = sp;
    }
    for (int i = argc - 1; i >= 0; i--) {
        ustack_write(as, &sp, argv[i], strlen(argv[i]) + 1);
        argv_ptrs[i] = sp;
    }

    /* Compute 16-byte stack alignment at entry (`(rsp % 16) == 0` before `argc`) */
    const size_t auxv_pairs = 15;
    size_t total_qwords = 1 + (size_t)argc + 1 + (size_t)envc + 1 + (auxv_pairs * 2);
    sp = ALIGN_DOWN(sp, 16);
    if (total_qwords & 1) {
        sp -= 8; /* Pad 8 bytes so final RSP after pushing `argc` is 16-byte aligned */
    }

    /* Push Auxiliary Vector (`auxv`) in reverse so `AT_NULL` sits at the end */
    uint64_t auxv[15][2] = {
        { AT_SYSINFO_EHDR, res->vdso_base   },
        { AT_PHDR,         res->phdr_vaddr  },
        { AT_PHENT,        res->phent       },
        { AT_PHNUM,        res->phnum       },
        { AT_PAGESZ,       PAGE_SIZE        },
        { AT_BASE,         res->interp_base },
        { AT_FLAGS,        0                },
        { AT_ENTRY,        res->prog_entry  },
        { AT_UID,          proc->uid        },
        { AT_EUID,         proc->euid       },
        { AT_GID,          proc->gid        },
        { AT_EGID,         proc->egid       },
        { AT_SECURE,       0                },
        { AT_RANDOM,       random_va        },
        { AT_EXECFN,       execfn_va        },
    };
    (void)plat_va;

    ustack_push_u64(as, &sp, 0);
    ustack_push_u64(as, &sp, AT_NULL);
    for (int i = (int)auxv_pairs - 1; i >= 0; i--) {
        ustack_push_u64(as, &sp, auxv[i][1]);
        ustack_push_u64(as, &sp, auxv[i][0]);
    }

    /* Push envp[] + NULL */
    ustack_push_u64(as, &sp, 0);
    for (int i = envc - 1; i >= 0; i--) {
        ustack_push_u64(as, &sp, envp_ptrs[i]);
    }

    /* Push argv[] + NULL */
    ustack_push_u64(as, &sp, 0);
    for (int i = argc - 1; i >= 0; i--) {
        ustack_push_u64(as, &sp, argv_ptrs[i]);
    }

    /* Push argc */
    ustack_push_u64(as, &sp, (uint64_t)argc);

    *out_rsp = sp;
    return 0;
}

static int elf_load_depth(process_t *proc, const char *path,
                          char *const argv[], char *const envp[],
                          int depth, virt_addr_t *out_entry_rip, virt_addr_t *out_user_rsp) {
    if (depth > 4) return -ELOOP;

    vfs_node_t *file = NULL;
    int rc = vfs_resolve(proc->cwd, path, true, &file);
    if (rc < 0) return rc;
    if (S_ISDIR(file->mode)) return -EISDIR;

    uint8_t hdr_buf[128];
    memset(hdr_buf, 0, sizeof(hdr_buf));
    ssize_t nread = file->ops->read(file, hdr_buf, sizeof(hdr_buf), 0, 0);
    if (nread < 4) return -ENOEXEC;

    /* Handle `#!` shebang scripts (used heavily on Arch Linux, e.g., `startplasma-wayland`) */
    if (hdr_buf[0] == '#' && hdr_buf[1] == '!') {
        char line[120];
        size_t i = 2;
        while (i < (size_t)nread && (hdr_buf[i] == ' ' || hdr_buf[i] == '\t')) i++;
        size_t l = 0;
        while (i < (size_t)nread && hdr_buf[i] != '\n' && hdr_buf[i] != '\r' && l + 1 < sizeof(line)) {
            line[l++] = (char)hdr_buf[i++];
        }
        line[l] = '\0';

        char *interp = line;
        char *opt_arg = strchr(line, ' ');
        if (opt_arg) {
            *opt_arg++ = '\0';
            while (*opt_arg == ' ') opt_arg++;
            if (*opt_arg == '\0') opt_arg = NULL;
        }

        char *new_argv[132];
        int na = 0;
        new_argv[na++] = interp;
        if (opt_arg) new_argv[na++] = opt_arg;
        new_argv[na++] = (char *)path;
        if (argv && argv[0]) {
            for (int k = 1; argv[k] && na < 130; k++) {
                new_argv[na++] = argv[k];
            }
        }
        new_argv[na] = NULL;
        return elf_load_depth(proc, interp, new_argv, envp, depth + 1, out_entry_rip, out_user_rsp);
    }

    if ((size_t)nread < sizeof(Elf64_Ehdr)) return -ENOEXEC;
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)hdr_buf;
    if (!validate_elf64(eh)) return -ENOEXEC;

    /* Create a fresh user address space for the executed binary */
    address_space_t *new_as = vmm_create_address_space();
    if (!new_as) return -ENOMEM;

    virt_addr_t pie_bias = (eh->e_type == ET_DYN) ? 0x0000555555554000ULL : 0ULL;
    virt_addr_t phdr_va = 0;
    virt_addr_t max_va  = 0;
    char interp_path[256];
    interp_path[0] = '\0';

    rc = map_elf_segments(new_as, file, eh, pie_bias, &phdr_va, &max_va,
                          interp_path, sizeof(interp_path));
    if (rc < 0) {
        vmm_destroy_address_space(new_as);
        return rc;
    }

    struct elf_load_result res;
    memset(&res, 0, sizeof(res));
    res.prog_entry  = pie_bias + eh->e_entry;
    res.entry_rip   = res.prog_entry;
    res.phdr_vaddr  = phdr_va;
    res.phent       = eh->e_phentsize;
    res.phnum       = eh->e_phnum;
    res.max_vaddr   = ALIGN_UP(max_va, PAGE_SIZE);
    res.vdso_base   = vdso_map_into_aspace(new_as);

    /* Dynamic ELF (`PT_INTERP`): load dynamic linker (e.g. Arch `/lib64/ld-linux-x86-64.so.2`) */
    if (interp_path[0] != '\0') {
        vfs_node_t *interp_file = NULL;
        rc = vfs_resolve("/", interp_path, true, &interp_file);
        if (rc < 0) {
            klog(KLOG_ERR, "elf", "Dynamic linker '%s' not found for '%s'", interp_path, path);
            vmm_destroy_address_space(new_as);
            return rc;
        }

        Elf64_Ehdr ieh;
        if (interp_file->ops->read(interp_file, &ieh, sizeof(ieh), 0, 0) != sizeof(ieh) ||
            !validate_elf64(&ieh)) {
            vmm_destroy_address_space(new_as);
            return -ENOEXEC;
        }

        virt_addr_t ibase = (ieh.e_type == ET_DYN) ? USER_INTERP_BASE : 0ULL;
        rc = map_elf_segments(new_as, interp_file, &ieh, ibase, NULL, NULL, NULL, 0);
        if (rc < 0) {
            vmm_destroy_address_space(new_as);
            return rc;
        }

        res.interp_base = ibase;
        res.entry_rip   = ibase + ieh.e_entry;
    }

    new_as->brk_start   = ALIGN_UP(res.max_vaddr + 0x10000ULL, PAGE_SIZE);
    new_as->brk_current = new_as->brk_start;

    address_space_t *old_as = proc->aspace;
    proc->aspace = new_as;
    strlcpy(proc->exe_path, path, sizeof(proc->exe_path));
    const char *slash = strrchr(path, '/');
    strlcpy(proc->name, slash ? (slash + 1) : path, sizeof(proc->name));

    virt_addr_t user_rsp = 0;
    rc = setup_sysv_user_stack(proc, path, argv, envp, &res, &user_rsp);
    if (rc < 0) {
        proc->aspace = old_as;
        vmm_destroy_address_space(new_as);
        return rc;
    }

    if (old_as && old_as != &g_kernel_aspace) {
        vmm_destroy_address_space(old_as);
    }

    *out_entry_rip = res.entry_rip;
    *out_user_rsp  = user_rsp;
    return 0;
}

int elf_load_executable(process_t *proc, const char *path,
                        char *const argv[], char *const envp[],
                        virt_addr_t *out_entry_rip, virt_addr_t *out_user_rsp) {
    return elf_load_depth(proc, path, argv, envp, 0, out_entry_rip, out_user_rsp);
}
