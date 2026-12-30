/* SPDX-FileCopyrightText: 2026 Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

/* The CPU: an interpreter for real mode and for programs in protected mode, with
   the part of Unicorn's interface that this program uses. */

#include <stddef.h>
#include <stdint.h>

#include <stdbool.h>

typedef struct uc_struct uc_engine;
typedef size_t uc_hook;

typedef enum { UC_ARCH_X86 = 4 } uc_arch;
/* Real mode, and protected mode with segments of 16 and 32 bits. */
typedef enum { UC_MODE_16 = 1 << 1, UC_MODE_32 = 1 << 2 } uc_mode;
typedef enum {
    UC_ERR_OK,
    UC_ERR_NOMEM,
    UC_ERR_ARG,
    UC_ERR_MEMORY,
    UC_ERR_INSN_INVALID,
    UC_ERR_EXCEPTION, /* Also for a selector that cannot be loaded. */
} uc_err;

typedef enum {
    UC_MEM_WRITE = 17,
    UC_MEM_READ_UNMAPPED = 19,
    UC_MEM_WRITE_UNMAPPED,
} uc_mem_type;

enum {
    UC_PROT_ALL = 7,
    UC_HOOK_INTR = 1 << 0, /* Interrupts and exceptions other than 6. */
    UC_HOOK_INSN = 1 << 1,
    UC_HOOK_CODE = 1 << 2, /* For a single address. */
    UC_HOOK_BLOCK = 1 << 3,
    UC_HOOK_MEM_UNMAPPED = 1 << 4, /* Not in Unicorn, see uc_cb_unmapped_t. */
    UC_HOOK_MEM_WRITE = 1 << 11, /* Up to 16, but not together with uc_mmio_map. */
    UC_HOOK_INSN_INVALID = 1 << 14,
    UC_X86_INS_IN = 1,
    UC_X86_INS_OUT,
};

enum {
    /* In the order of the instruction encoding. */
    UC_X86_REG_EAX, UC_X86_REG_ECX, UC_X86_REG_EDX, UC_X86_REG_EBX,
    UC_X86_REG_ESP, UC_X86_REG_EBP, UC_X86_REG_ESI, UC_X86_REG_EDI,
    UC_X86_REG_ES, UC_X86_REG_CS, UC_X86_REG_SS, UC_X86_REG_DS, UC_X86_REG_FS, UC_X86_REG_GS,
    UC_X86_REG_AX, UC_X86_REG_CX, UC_X86_REG_DX, UC_X86_REG_BX,
    UC_X86_REG_SP, UC_X86_REG_BP, UC_X86_REG_SI, UC_X86_REG_DI,
    UC_X86_REG_AL, UC_X86_REG_CL, UC_X86_REG_DL, UC_X86_REG_BL,
    UC_X86_REG_AH, UC_X86_REG_CH, UC_X86_REG_DH, UC_X86_REG_BH,
    UC_X86_REG_EIP, UC_X86_REG_EFLAGS, UC_X86_REG_IP, UC_X86_REG_FLAGS,
    UC_X86_REG_GDTR, UC_X86_REG_LDTR,
    UC_X86_REG_FPCW, UC_X86_REG_FPSW, UC_X86_REG_FPTAG,
    /* By number, not from the top of the stack; ten bytes each. */
    UC_X86_REG_FP0, UC_X86_REG_FP1, UC_X86_REG_FP2, UC_X86_REG_FP3,
    UC_X86_REG_FP4, UC_X86_REG_FP5, UC_X86_REG_FP6, UC_X86_REG_FP7,
};

typedef struct {
    uint16_t selector;
    uint64_t base;
    uint32_t limit, flags;
} uc_x86_mmr;

typedef uint64_t (*uc_cb_mmio_read_t)(uc_engine *uc, uint64_t offset, unsigned size, void *user);
typedef void (*uc_cb_mmio_write_t)(uc_engine *uc, uint64_t offset, unsigned size, uint64_t value,
                                   void *user);

/* A block ends with an instruction that may jump or repeat, STI, POPF or an interrupt. The hook runs
   before the one at address, and once at the start. Unlike in Unicorn, size is that of
   the block before, without its last instruction, but with all repetitions. */
typedef void (*uc_cb_hookcode_t)(uc_engine *uc, uint64_t address, uint32_t size, void *user);
/* Outside of all memory. If it returns true the program goes on: reads give ones, and
   writes have no effect. */
typedef bool (*uc_cb_unmapped_t)(uc_engine *uc, uc_mem_type type, uint32_t address, void *user);

uc_err uc_open(uc_arch arch, uc_mode mode, uc_engine **uc);
uc_err uc_close(uc_engine *uc);
const char *uc_strerror(uc_err error);

/* First the main memory, which begins at 0, then maybe one more piece. The
   graphics memory may lie on top of the main memory. */
uc_err uc_mem_map_ptr(uc_engine *uc, uint64_t address, uint64_t size, uint32_t permissions,
                      void *memory);
/* The same with memory that belongs to the CPU, once. */
uc_err uc_mem_map(uc_engine *uc, uint64_t address, uint64_t size, uint32_t permissions);
uc_err uc_mmio_map(uc_engine *uc, uint64_t address, size_t size, uc_cb_mmio_read_t read,
                   void *read_user, uc_cb_mmio_write_t write, void *write_user);
uc_err uc_mem_read(uc_engine *uc, uint64_t address, void *bytes, size_t size);
uc_err uc_mem_write(uc_engine *uc, uint64_t address, const void *bytes, size_t size);

/* The size of the value is that of the register. */
uc_err uc_reg_read(uc_engine *uc, int reg, void *value);
uc_err uc_reg_write(uc_engine *uc, int reg, const void *value);
uc_err uc_reg_read_batch(uc_engine *uc, const int *registers, void **values, int count);
uc_err uc_reg_write_batch(uc_engine *uc, const int *registers, void *const *values, int count);

/* All that the program can notice of the CPU, but for the memory. To be
   used while it does not run. What a segment register has loaded is part of it, so
   restoring one does not look at the descriptor tables. */
typedef struct {
    uint32_t r[8], base[6], debug[8];
    uint32_t result, carries, other_flags, stack_mask, eip;
    uint32_t gdt, gdt_limit, ldt, ldt_limit, top;
    double real[8];
    int64_t integer[8];
    uint16_t selector[6], control, status;
    uint8_t exact[8], empty, small;
} uc_context;
uc_err uc_context_alloc(uc_engine *uc, uc_context **context);
void uc_context_free(uc_context *context);
uc_err uc_context_save(uc_engine *uc, uc_context *context);
uc_err uc_context_restore(uc_engine *uc, const uc_context *context);

uc_err uc_hook_add(uc_engine *uc, uc_hook *hook, int type, void *callback, void *user,
                   uint64_t begin, uint64_t end, ...);
uc_err uc_hook_del(uc_engine *uc, uc_hook hook); /* For UC_HOOK_CODE and UC_HOOK_MEM_WRITE. */

/* As in Unicorn, begin is a linear address in real mode, but EIP in protected
   mode. Only with a count, of about so many instructions, does it stop at the linear
   address until, if a block begins there. */
uc_err uc_emu_start(uc_engine *uc, uint64_t begin, uint64_t until, uint64_t timeout, size_t count);
/* From a hook: stops at the end of the block. */
uc_err uc_emu_stop(uc_engine *uc);
