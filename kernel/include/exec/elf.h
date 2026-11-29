/*
 * RotexOS - ELF64 Dynamic & Static Application Loader + `.sys` Ring-3 Driver Loader
 *
 * Supports:
 *   1. Static & PIE ELF64 executables (`ET_EXEC`, `ET_DYN`)
 *   2. Dynamic ELF64 executables via `PT_INTERP` (e.g., `/lib64/ld-linux-x86-64.so.2`
 *      from Arch Linux glibc or `/lib/ld-musl-x86_64.so.1`), populating the complete
 *      System V AMD64 ABI Auxiliary Vector (`AT_PHDR`, `AT_PHENT`, `AT_PHNUM`,
 *      `AT_PAGESZ`, `AT_BASE`, `AT_ENTRY`, `AT_UID`, `AT_EUID`, `AT_SECURE`,
 *      `AT_RANDOM`, `AT_EXECFN`, `AT_SYSINFO_EHDR`)
 *   3. Shebang `#!` script interpreter recursion (e.g., `#!/bin/sh`, `#!/usr/bin/bash`)
 *   4. Relocatable & Dynamic `.sys` Ring-3 Driver Modules (`ET_REL` & `ET_DYN`),
 *      mapped into the shared Ring-3 Pot (`PML4[255]`), linked against the
 *      RotexOS Driver & Linux Kernel Compatibility Symbol Table!
 */

#ifndef ROTEX_EXEC_ELF_H
#define ROTEX_EXEC_ELF_H

#include <rotex/types.h>
#include <sched/sched.h>

#define EI_NIDENT       16
#define ELFMAG0         0x7F
#define ELFMAG1         'E'
#define ELFMAG2         'L'
#define ELFMAG3         'F'
#define ELFCLASS64      2
#define ELFDATA2LSB     1

/* e_type */
#define ET_NONE         0
#define ET_REL          1
#define ET_EXEC         2
#define ET_DYN          3

/* e_machine */
#define EM_X86_64       62

/* Program header types */
#define PT_NULL         0
#define PT_LOAD         1
#define PT_DYNAMIC      2
#define PT_INTERP       3
#define PT_NOTE         4
#define PT_SHLIB        5
#define PT_PHDR         6
#define PT_TLS          7
#define PT_GNU_EH_FRAME 0x6474e550
#define PT_GNU_STACK    0x6474e551
#define PT_GNU_RELRO    0x6474e552

/* Program header flags */
#define PF_X            0x1
#define PF_W            0x2
#define PF_R            0x4

/* Section header types */
#define SHT_NULL        0
#define SHT_PROGBITS    1
#define SHT_SYMTAB      2
#define SHT_STRTAB      3
#define SHT_RELA        4
#define SHT_NOBITS      8
#define SHT_REL         9
#define SHT_DYNSYM      11

/* x86_64 Relocations */
#define R_X86_64_NONE       0
#define R_X86_64_64         1
#define R_X86_64_PC32       2
#define R_X86_64_GOT32      3
#define R_X86_64_PLT32      4
#define R_X86_64_COPY       5
#define R_X86_64_GLOB_DAT   6
#define R_X86_64_JUMP_SLOT  7
#define R_X86_64_RELATIVE   8
#define R_X86_64_GOTPCREL   9
#define R_X86_64_32         10
#define R_X86_64_32S        11
#define R_X86_64_PC64       24
#define R_X86_64_REX_GOTPCRELX 42
#define R_X86_64_GOTPCRELX  41

/* System V AMD64 ABI Auxiliary Vector tags (glibc / musl / Qt6 / KDE Plasma) */
#define AT_NULL         0
#define AT_IGNORE       1
#define AT_EXECFD       2
#define AT_PHDR         3
#define AT_PHENT        4
#define AT_PHNUM        5
#define AT_PAGESZ       6
#define AT_BASE         7
#define AT_FLAGS        8
#define AT_ENTRY        9
#define AT_NOTELF       10
#define AT_UID          11
#define AT_EUID         12
#define AT_GID          13
#define AT_EGID         14
#define AT_PLATFORM     15
#define AT_HWCAP        16
#define AT_CLKTCK       17
#define AT_SECURE       23
#define AT_BASE_PLATFORM 24
#define AT_RANDOM       25
#define AT_HWCAP2       26
#define AT_EXECFN       31
#define AT_SYSINFO_EHDR 33

typedef struct {
    uint8_t  e_ident[EI_NIDENT];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} PACKED Elf64_Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} PACKED Elf64_Phdr;

typedef struct {
    uint32_t sh_name;
    uint32_t sh_type;
    uint64_t sh_flags;
    uint64_t sh_addr;
    uint64_t sh_offset;
    uint64_t sh_size;
    uint32_t sh_link;
    uint32_t sh_info;
    uint64_t sh_addralign;
    uint64_t sh_entsize;
} PACKED Elf64_Shdr;

typedef struct {
    uint32_t st_name;
    uint8_t  st_info;
    uint8_t  st_other;
    uint16_t st_shndx;
    uint64_t st_value;
    uint64_t st_size;
} PACKED Elf64_Sym;

typedef struct {
    uint64_t r_offset;
    uint64_t r_info;
    int64_t  r_addend;
} PACKED Elf64_Rela;

typedef struct {
    int64_t  d_tag;
    uint64_t d_val;
} PACKED Elf64_Dyn;

#define ELF64_R_SYM(i)  ((uint32_t)((i) >> 32))
#define ELF64_R_TYPE(i) ((uint32_t)((i) & 0xFFFFFFFFULL))

struct elf_load_result {
    virt_addr_t entry_rip;      /* Entry point (either interpreter or executable) */
    virt_addr_t prog_entry;     /* Executable's own e_entry (for AT_ENTRY) */
    virt_addr_t interp_base;    /* Base of PT_INTERP dynamic linker (AT_BASE) */
    virt_addr_t phdr_vaddr;     /* User VA of program headers (AT_PHDR) */
    uint16_t    phent;          /* sizeof(Elf64_Phdr) */
    uint16_t    phnum;          /* Number of program headers */
    virt_addr_t vdso_base;      /* Mapped Linux vDSO page (AT_SYSINFO_EHDR) */
    virt_addr_t max_vaddr;      /* Initial brk base */
};

int elf_load_executable(process_t *proc, const char *path,
                        char *const argv[], char *const envp[],
                        virt_addr_t *out_entry_rip, virt_addr_t *out_user_rsp);

int sys_execve_internal(const char *path, char *const argv[], char *const envp[],
                        struct interrupt_frame *frame);

/* Linux x86_64 vDSO image setup (__vdso_clock_gettime, __vdso_gettimeofday, __vdso_time, __vdso_getcpu) */
void vdso_init(void);
virt_addr_t vdso_map_into_aspace(address_space_t *as);

#endif /* ROTEX_EXEC_ELF_H */
