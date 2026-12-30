/* SPDX-FileCopyrightText: 2026 Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

/* An interpreter for programs in real mode, and in protected mode with segments
   from the GDT and an LDT. The host answers all interrupts and exceptions. It has
   no paging, gates or virtual 8086 mode, checks selectors but not the limits of
   accesses, and calculates with 64 instead of 80 bits in the FPU. It comes from
   JetFighter123, whose tests/cpu.sh compared it with Unicorn. */

#include "cpu.h"

#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#define LIKELY(x) __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)
#define INLINE static inline __attribute__((always_inline))
#define COLD static __attribute__((noinline, cold))

enum { EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI };
enum { ES, CS, SS, DS, FS, GS };
enum { FLAG_C = 1, FLAG_P = 4, FLAG_A = 0x10, FLAG_Z = 0x40, FLAG_S = 0x80, FLAG_T = 0x100,
       FLAG_D = 0x400, FLAG_O = 0x800 };
enum { FILTER_SIZE = 4096, MAX_WRITE_HOOKS = 16 };

typedef struct {
    double value;
    /* Programs copy 64-bit integers through the FPU, which needs all bits. */
    int64_t integer;
    bool exact;
} Real;

typedef struct {
    uint32_t address;
    uc_hook id;
    void (*callback)(uc_engine *, uint64_t, uint32_t, void *);
    void *user;
} CodeHook;

typedef struct {
    uint32_t begin, end; /* The last address is part of it. */
    uc_hook id;
    void (*callback)(uc_engine *, uc_mem_type, uint64_t, int, int64_t, void *);
    void *user;
} WriteHook;

struct uc_struct {
    uint32_t r[8];
    uint32_t base[6];
    /* Flags are kept as the last result, sign-extended, and carries. Bit 31
       of the carries is CF and bit 30 is CF ^ OF. Bit 3 is AF. Bit 0 inverts
       SF and bits 8 to 15 change the byte whose parity is PF. */
    uint32_t result, carries;
    uint32_t other_flags; /* The rest, in place. */
    uint8_t *memory;
    /* Accesses within the main memory but outside of the hole for the graphics
       memory are fast. The hole begins 7 bytes early, for the longest access. */
    uint32_t size, hole, hole_size;
    uint32_t fetch_limit;
    uint32_t stack_mask; /* A stack segment has 16 or 32 bits. */
    uint32_t eip;
    uint16_t selector[6];
    bool is_protected;
    bool small; /* A 16-bit code segment. */
    bool stop;
    bool interrupted; /* The last instruction is not one to step after. */
    uc_err error;
    uint32_t gdt, gdt_limit, ldt, ldt_limit;
    uint32_t debug[8];

    uint64_t cycles; /* For RDTSC. */
    /* For a run with a count */
    bool limited;
    uint64_t limit;
    uint32_t until;

    Real st[8];
    unsigned top;
    uint8_t empty; /* A bit for each physical register. */
    uint16_t control, status;

    /* The piece of memory besides the main one. */
    uint8_t *more;
    uint32_t more_begin, more_size;
    uint32_t graphics, graphics_size;
    uc_cb_mmio_read_t graphics_read;
    uc_cb_mmio_write_t graphics_write;

    void (*on_interrupt)(uc_engine *, uint32_t, void *);
    uint32_t (*on_in)(uc_engine *, uint32_t, int, void *);
    void (*on_out)(uc_engine *, uint32_t, int, uint32_t, void *);
    bool (*on_invalid)(uc_engine *, void *);
    uc_cb_hookcode_t on_block;
    uc_cb_unmapped_t on_unmapped;
    void *interrupt_user, *in_user, *out_user, *invalid_user, *block_user, *unmapped_user;
    void *graphics_read_user, *graphics_write_user;
    CodeHook *hooks;
    size_t hook_count, last_hook;
    uint8_t filter[FILTER_SIZE]; /* By the low bits of the address. */

    WriteHook writes[MAX_WRITE_HOOKS];
    size_t write_count;
    uint8_t *own_memory; /* From uc_mem_map. */
};

typedef struct uc_struct Cpu;

/* Memory */

/* The bytes at an address and how many follow, or NULL. */
static uint8_t *find_memory(const Cpu *c, uint32_t address, uint32_t *available)
{
    if (address - c->graphics < c->graphics_size)
        return NULL;
    if (address < c->size) {
        *available = (address < c->graphics ? c->graphics : c->size) - address;
        return c->memory + address;
    }
    if (address - c->more_begin < c->more_size) {
        *available = c->more_size - (address - c->more_begin);
        return c->more + (address - c->more_begin);
    }
    return NULL;
}

/* Without a hook that accepts it, the program stops at the end of the block. */
COLD void fail_access(Cpu *c, uc_mem_type type, uint32_t address)
{
    if (c->on_unmapped && c->on_unmapped(c, type, address, c->unmapped_user))
        return;
    c->error = UC_ERR_MEMORY;
    c->stop = true;
}

/* Graphics memory, the other piece of memory and what is in neither. */
static __attribute__((noinline)) uint64_t read_slowly(Cpu *c, uint32_t address, uint32_t size)
{
    uint32_t available, offset = address - c->graphics;
    if (offset < c->graphics_size && size <= c->graphics_size - offset)
        return c->graphics_read(c, offset, size, c->graphics_read_user);
    const uint8_t *from = find_memory(c, address, &available);
    uint64_t value = 0;
    if (from && size <= available)
        memcpy(&value, from, size);
    else if (size > 1)
        for (uint32_t i = 0; i < size; ++i)
            value |= read_slowly(c, address + i, 1) << (8 * i);
    else {
        fail_access(c, UC_MEM_READ_UNMAPPED, address);
        value = 0xff; /* Nothing drives the bus. */
    }
    return value;
}

static void store_slowly(Cpu *c, uint32_t address, uint64_t value, uint32_t size)
{
    uint32_t available, offset = address - c->graphics;
    if (offset < c->graphics_size && size <= c->graphics_size - offset) {
        c->graphics_write(c, offset, size, value, c->graphics_write_user);
        return;
    }
    uint8_t *to = find_memory(c, address, &available);
    if (to && size <= available)
        memcpy(to, &value, size);
    else if (size > 1)
        for (uint32_t i = 0; i < size; ++i)
            store_slowly(c, address + i, value >> (8 * i) & 0xff, 1);
    else
        fail_access(c, UC_MEM_WRITE_UNMAPPED, address);
}

/* The hooks run before the write, as in Unicorn. */
static __attribute__((noinline)) void write_slowly(Cpu *c, uint32_t address, uint64_t value,
                                                   uint32_t size)
{
    for (size_t i = 0; i < c->write_count; ++i) {
        const WriteHook *h = &c->writes[i];
        if (address <= h->end && address + size - 1 >= h->begin)
            h->callback(c, UC_MEM_WRITE, address, (int)size, (int64_t)value, h->user);
    }
    store_slowly(c, address, value, size);
}

#define FAST(c, address, size_) \
    LIKELY((address) - (c)->hole >= (c)->hole_size && (address) <= (c)->size - (size_))

#define ACCESS(bits, type) \
    INLINE type read##bits(Cpu *c, uint32_t address) \
    { \
        type value; \
        if (!FAST(c, address, sizeof value)) \
            return (type)read_slowly(c, address, sizeof value); \
        memcpy(&value, c->memory + address, sizeof value); \
        return value; \
    } \
    INLINE void write##bits(Cpu *c, uint32_t address, type value) \
    { \
        if (!FAST(c, address, sizeof value)) \
            write_slowly(c, address, value, sizeof value); \
        else \
            memcpy(c->memory + address, &value, sizeof value); \
    }

ACCESS(8, uint8_t)
ACCESS(16, uint16_t)
ACCESS(32, uint32_t)
ACCESS(64, uint64_t)

INLINE uint32_t fetch32(const uint8_t *at)
{
    uint32_t value;
    memcpy(&value, at, 4);
    return value;
}

INLINE uint16_t fetch16(const uint8_t *at)
{
    uint16_t value;
    memcpy(&value, at, 2);
    return value;
}

/* Registers */

INLINE uint8_t get8(const Cpu *c, unsigned index)
{
    return (uint8_t)(c->r[index & 3] >> (index & 4) * 2);
}

INLINE void set8(Cpu *c, unsigned index, uint8_t value)
{
    unsigned shift = (index & 4) * 2;
    uint32_t *r = &c->r[index & 3];
    *r = (*r & ~(0xffu << shift)) | (uint32_t)value << shift;
}

INLINE uint16_t get16(const Cpu *c, unsigned index)
{
    return (uint16_t)c->r[index];
}

INLINE void set16(Cpu *c, unsigned index, uint16_t value)
{
    c->r[index] = (c->r[index] & 0xffff0000) | value;
}

INLINE uint32_t get32(const Cpu *c, unsigned index)
{
    return c->r[index];
}

INLINE void set32(Cpu *c, unsigned index, uint32_t value)
{
    c->r[index] = value;
}

/* Flags */

INLINE uint32_t flag_c(const Cpu *c) { return c->carries >> 31; }
INLINE uint32_t flag_o(const Cpu *c) { return (c->carries ^ c->carries << 1) >> 31; }
INLINE uint32_t flag_z(const Cpu *c) { return c->result == 0; }
INLINE uint32_t flag_s(const Cpu *c) { return c->result >> 31 ^ (c->carries & 1); }
INLINE uint32_t flag_a(const Cpu *c) { return c->carries >> 3 & 1; }
INLINE uint32_t flag_p(const Cpu *c)
{
    return !__builtin_parity((c->result ^ c->carries >> 8) & 0xff);
}

INLINE uint32_t make_carries(uint32_t carry, uint32_t overflow)
{
    return carry << 31 | (carry ^ overflow) << 30;
}

/* Changes CF and OF only. */
INLINE void set_co(Cpu *c, uint32_t carry, uint32_t overflow)
{
    c->carries = (c->carries & 0x3fffffff) | make_carries(carry, overflow);
}

static uint32_t get_flags(const Cpu *c)
{
    return c->other_flags | 2 | flag_c(c) | flag_p(c) << 2 | flag_a(c) << 4 | flag_z(c) << 6 |
           flag_s(c) << 7 | flag_o(c) << 11;
}

static void set_status(Cpu *c, uint32_t flags)
{
    c->result = flags & FLAG_Z ? 0 : 0x100;
    c->carries = make_carries(flags & FLAG_C, flags >> 11 & 1) | (flags & FLAG_A ? 8 : 0) |
                 (flags >> 7 & 1) | (flags & FLAG_P ? 0 : 0x100);
}

static void set_flags(Cpu *c, uint32_t flags)
{
    set_status(c, flags);
    c->other_flags = flags & 0x247700;
}

INLINE bool condition(const Cpu *c, unsigned code)
{
    bool value;
    switch (code >> 1 & 7) {
    case 0: value = flag_o(c); break;
    case 1: value = flag_c(c); break;
    case 2: value = flag_z(c); break;
    case 3: value = flag_c(c) | flag_z(c); break;
    case 4: value = flag_s(c); break;
    case 5: value = flag_p(c); break;
    case 6: value = flag_s(c) ^ flag_o(c); break;
    default: value = flag_z(c) | (flag_s(c) ^ flag_o(c)); break;
    }
    return value ^ (code & 1);
}

/* Arithmetic for each operand size */

#define ARITHMETIC(bits, type, signed_type) \
    INLINE void set_result##bits(Cpu *c, uint32_t value, uint32_t carries) \
    { \
        c->result = (uint32_t)(int32_t)(signed_type)value; \
        c->carries = (carries << (32 - bits) & 0xc0000000) | (carries & 8); \
    } \
    INLINE type add##bits(Cpu *c, type a, type b, uint32_t carry) \
    { \
        type r = (type)(a + b + carry); \
        set_result##bits(c, r, (uint32_t)((a & b) | ((a | b) & ~r))); \
        return r; \
    } \
    INLINE type sub##bits(Cpu *c, type a, type b, uint32_t borrow) \
    { \
        type r = (type)(a - b - borrow); \
        set_result##bits(c, r, (uint32_t)((~a & b) | (~(a ^ b) & r))); \
        return r; \
    } \
    INLINE type logic##bits(Cpu *c, type r) \
    { \
        c->result = (uint32_t)(int32_t)(signed_type)r; \
        c->carries = 0; \
        return r; \
    } \
    /* INC and DEC keep CF. */ \
    INLINE type inc##bits(Cpu *c, type a) \
    { \
        uint32_t carry = flag_c(c); \
        type r = add##bits(c, a, 1, 0); \
        c->carries = (c->carries & 8) | make_carries(carry, flag_o(c)); \
        return r; \
    } \
    INLINE type dec##bits(Cpu *c, type a) \
    { \
        uint32_t carry = flag_c(c); \
        type r = sub##bits(c, a, 1, 0); \
        c->carries = (c->carries & 8) | make_carries(carry, flag_o(c)); \
        return r; \
    } \
    INLINE type alu##bits(Cpu *c, unsigned operation, type a, type b) \
    { \
        switch (operation) { \
        case 0: return add##bits(c, a, b, 0); \
        case 1: return logic##bits(c, a | b); \
        case 2: return add##bits(c, a, b, flag_c(c)); \
        case 3: return sub##bits(c, a, b, flag_c(c)); \
        case 4: return logic##bits(c, a & b); \
        case 5: return sub##bits(c, a, b, 0); \
        case 6: return logic##bits(c, a ^ b); \
        default: sub##bits(c, a, b, 0); return a; /* CMP */ \
        } \
    } \
    static type shift##bits(Cpu *c, unsigned operation, type a, unsigned count) \
    { \
        const type top = (type)((type)1 << (bits - 1)); \
        count &= 31; \
        if (!count) \
            return a; \
        type r, last; \
        uint32_t carry; \
        switch (operation) { \
        case 0: /* ROL */ \
            count %= bits; \
            r = count ? (type)(a << count | a >> (bits - count)) : a; \
            carry = r & 1; \
            set_co(c, carry, carry ^ (r >> (bits - 1) & 1)); \
            return r; \
        case 1: /* ROR */ \
            count %= bits; \
            r = count ? (type)(a >> count | a << (bits - count)) : a; \
            set_co(c, r >> (bits - 1) & 1, (r ^ (type)(r << 1)) >> (bits - 1) & 1); \
            return r; \
        case 2: /* RCL */ \
        case 3: { /* RCR */ \
            count %= bits + 1; \
            if (!count) \
                return a; \
            uint64_t all = (uint64_t)flag_c(c) << bits | a, mask = ((uint64_t)2 << bits) - 1; \
            unsigned left = operation == 2 ? count : bits + 1 - count; \
            all = (all << left | all >> (bits + 1 - left)) & mask; \
            r = (type)all; \
            /* Like QEMU for counts above one. */ \
            set_co(c, (uint32_t)(all >> bits), (r ^ a) >> (bits - 1) & 1); \
            return r; \
        } \
        case 5: /* SHR */ \
            last = count > bits ? 0 : (type)(a >> (count - 1)); \
            r = (type)(last >> 1); \
            carry = last & 1; \
            break; \
        case 7: /* SAR */ \
            last = (type)((int32_t)(signed_type)a >> (count - 1)); \
            r = (type)((int32_t)(signed_type)a >> count); \
            carry = last & 1; \
            break; \
        default: /* SHL */ \
            last = count > bits ? 0 : (type)(a << (count - 1)); \
            r = (type)(last << 1); \
            carry = !!(last & top); \
            break; \
        } \
        c->result = (uint32_t)(int32_t)(signed_type)r; \
        c->carries = make_carries(carry, !!((last ^ r) & top)); \
        return r; \
    }

ARITHMETIC(8, uint8_t, int8_t)
ARITHMETIC(16, uint16_t, int16_t)
ARITHMETIC(32, uint32_t, int32_t)

static uint32_t double_shift(Cpu *c, bool left, int bits, uint32_t a, uint32_t b, unsigned count)
{
    count &= 31;
    if (!count)
        return a;
    uint32_t last, r;
    if (bits == 32) {
        uint64_t all = left ? (uint64_t)a << 32 | b : (uint64_t)b << 32 | a;
        last = (uint32_t)(left ? all << (count - 1) >> 32 : all >> (count - 1));
        r = (uint32_t)(left ? all << count >> 32 : all >> count);
        c->result = r;
    } else {
        /* More than 16 bits come from the first operand again. */
        uint64_t all = left ? (uint64_t)a << 32 | b << 16 | a : (uint64_t)a << 32 | b << 16 | a;
        last = (uint32_t)(left ? all << (count - 1) >> 32 : all >> (count - 1)) & 0xffff;
        r = (uint32_t)(left ? all << count >> 32 : all >> count) & 0xffff;
        c->result = (uint32_t)(int32_t)(int16_t)r;
    }
    uint32_t top = 1u << (bits - 1);
    c->carries = make_carries(left ? !!(last & top) : last & 1, !!((last ^ r) & top));
    return r;
}

INLINE void multiply_flags(Cpu *c, uint32_t low, bool overflow)
{
    c->result = low;
    c->carries = overflow ? 0x80000000 : 0; /* CF and OF. */
}

/* Segments */

INLINE unsigned privilege(const Cpu *c)
{
    return c->is_protected ? c->selector[CS] & 3 : 0;
}

INLINE uint32_t control0(const Cpu *c)
{
    return 0x10 | c->is_protected;
}

/* POPF and IRET. IOPL is always high enough for the other flags. */
INLINE void restore_flags(Cpu *c, uint32_t flags)
{
    if (privilege(c))
        flags = (flags & ~0x3000u) | (c->other_flags & 0x3000);
    set_flags(c, flags);
}

/* A descriptor in memory, or NULL. */
static uint8_t *find_descriptor(const Cpu *c, uint16_t selector)
{
    const bool local = selector & 4;
    const uint32_t at = selector & ~7u;
    if (!(selector & ~3) || at + 7 > (local ? c->ldt_limit : c->gdt_limit))
        return NULL;
    const uint32_t address = (local ? c->ldt : c->gdt) + at;
    return address > c->size - 8 ? NULL : c->memory + address;
}

static uint32_t descriptor_limit(const uint8_t *entry)
{
    const uint32_t limit = (uint32_t)fetch16(entry) | (uint32_t)(entry[6] & 15) << 16;
    return entry[6] & 0x80 ? limit << 12 | 0xfff : limit;
}

static void set_segment(Cpu *c, unsigned index, uint16_t selector, uint8_t *entry)
{
    c->selector[index] = selector;
    c->base[index] = !entry ? 0
                            : (uint32_t)entry[2] | (uint32_t)entry[3] << 8 |
                                  (uint32_t)entry[4] << 16 | (uint32_t)entry[7] << 24;
    if (entry)
        entry[5] |= 1; /* Accessed. */
    const bool big = entry && entry[6] & 0x40;
    if (index == CS)
        c->small = !big;
    else if (index == SS)
        c->stack_mask = big ? 0xffffffff : 0xffff;
}

/* Loads a segment register other than CS. Returns the exception, or 0. */
static uint32_t load_segment(Cpu *c, unsigned index, uint16_t selector)
{
    if (!c->is_protected) {
        c->selector[index] = selector;
        c->base[index] = selector * 16u;
        return 0;
    }
    uint8_t *entry = find_descriptor(c, selector);
    if (!(selector & ~3) && index != SS) {
        set_segment(c, index, selector, NULL);
        return 0;
    }
    if (!entry || !(entry[5] & 0x10))
        return 13;
    const unsigned level = entry[5] >> 5 & 3, wanted = selector & 3, own = privilege(c);
    const bool is_code = entry[5] & 8;
    if (index == SS) {
        if (is_code || !(entry[5] & 2) || wanted != own || level != own)
            return 13;
    } else if ((is_code && !(entry[5] & 2)) ||
               ((entry[5] & 0xc) != 0xc && (level < own || level < wanted)))
        return 13;
    if (!(entry[5] & 0x80))
        return index == SS ? 12 : 11;
    set_segment(c, index, selector, entry);
    return 0;
}

/* Whether a far jump, call or return may go there: the exception, or 0. */
static uint32_t check_code(const Cpu *c, uint16_t selector, uint32_t eip, bool is_return)
{
    if (!c->is_protected)
        return 0;
    const uint8_t *entry = find_descriptor(c, selector);
    if (!entry || (entry[5] & 0x18) != 0x18)
        return 13;
    const unsigned level = entry[5] >> 5 & 3, wanted = selector & 3, own = privilege(c);
    const bool conforming = entry[5] & 4;
    /* There are no gates or returns to other levels. */
    if (is_return ? wanted != own : !conforming && wanted > own)
        return 13;
    if (conforming ? level > own : level != own)
        return 13;
    if (!(entry[5] & 0x80))
        return 11;
    return eip > descriptor_limit(entry) ? 13 : 0;
}

/* After check_code. */
static void load_code(Cpu *c, uint16_t selector)
{
    if (c->is_protected) {
        set_segment(c, CS, (uint16_t)((selector & ~3) | privilege(c)), find_descriptor(c, selector));
    } else {
        c->selector[CS] = selector;
        c->base[CS] = selector * 16u;
    }
}

/* The host is free to change the level. */
static bool load_by_host(Cpu *c, unsigned index, uint16_t selector)
{
    if (!c->is_protected || (index != CS && index != SS))
        return !load_segment(c, index, selector);
    uint8_t *entry = find_descriptor(c, selector);
    if (!entry || !(entry[5] & 0x80) ||
        (index == CS ? (entry[5] & 0x18) != 0x18 : (entry[5] & 0x1a) != 0x12))
        return false;
    set_segment(c, index, selector, entry);
    return true;
}

/* LAR, LSL, VERR and VERW. Returns whether the selector is valid. */
static bool describe(Cpu *c, uint16_t selector, uint32_t *rights, uint32_t *limit)
{
    const uint8_t *entry = find_descriptor(c, selector);
    if (!entry || !(entry[5] & 0x10))
        return false;
    const unsigned level = entry[5] >> 5 & 3;
    if ((entry[5] & 0xc) != 0xc && (level < privilege(c) || level < (selector & 3u)))
        return false;
    *rights = fetch32(entry + 4) & 0xf0ff00;
    *limit = descriptor_limit(entry);
    return true;
}

/* FPU */

enum { FPU_C0 = 0x100, FPU_C1 = 0x200, FPU_C2 = 0x400, FPU_C3 = 0x4000 };

INLINE Real *st(Cpu *c, unsigned i)
{
    return &c->st[(c->top + i) & 7];
}

INLINE void set_real(Real *r, double value)
{
    r->value = value;
    r->exact = false;
}

static void push_real(Cpu *c, double value)
{
    c->top = (c->top - 1) & 7;
    c->empty &= (uint8_t)~(1u << c->top);
    set_real(st(c, 0), value);
}

static void pop_real(Cpu *c)
{
    c->empty |= (uint8_t)(1u << c->top);
    c->top = (c->top + 1) & 7;
}

/* The control word may ask for the precision of a float. */
INLINE double narrow(const Cpu *c, double value)
{
    return c->control & 0x300 ? value : (float)value;
}

static double round_real(const Cpu *c, double value)
{
    switch (c->control >> 10 & 3) {
    case 0: return nearbyint(value);
    case 1: return floor(value);
    case 2: return ceil(value);
    default: return trunc(value);
    }
}

static double calculate(const Cpu *c, unsigned operation, double a, double b)
{
    switch (operation) {
    case 0: return narrow(c, a + b);
    case 1: return narrow(c, a * b);
    case 4: return narrow(c, a - b);
    case 5: return narrow(c, b - a);
    case 6: return narrow(c, a / b);
    default: return narrow(c, b / a);
    }
}

static unsigned compare(double a, double b)
{
    return isnan(a) || isnan(b) ? FPU_C0 | FPU_C2 | FPU_C3 : a < b ? FPU_C0 : a == b ? FPU_C3 : 0;
}

static void compare_real(Cpu *c, double value)
{
    c->status = (uint16_t)((c->status & ~(FPU_C0 | FPU_C1 | FPU_C2 | FPU_C3)) |
                           compare(st(c, 0)->value, value));
}

/* FCOMI */
static void compare_flags(Cpu *c, double value)
{
    unsigned r = compare(st(c, 0)->value, value);
    set_status(c, (r & FPU_C0 ? FLAG_C : 0u) | (r & FPU_C2 ? FLAG_P : 0u) | (r & FPU_C3 ? FLAG_Z : 0u));
}

static uint16_t fpu_status(const Cpu *c)
{
    return (uint16_t)((c->status & ~0x3800) | c->top << 11);
}

static uint16_t fpu_tags(const Cpu *c)
{
    unsigned tags = 0;
    for (unsigned i = 0; i < 8; ++i)
        tags |= (c->empty >> i & 1 ? 3u : c->st[i].value == 0 ? 1u : isfinite(c->st[i].value) ? 0u : 2u)
                << (2 * i);
    return (uint16_t)tags;
}

static void set_fpu_tags(Cpu *c, unsigned tags)
{
    c->empty = 0;
    for (unsigned i = 0; i < 8; ++i)
        c->empty |= (uint8_t)((tags >> (2 * i) & 3) == 3) << i;
}

static void set_fpu_status(Cpu *c, uint16_t status)
{
    c->status = status;
    c->top = status >> 11 & 7;
}

/* The format with 80 bits, in 10 bytes. */
static void store_extended(const Real *r, uint8_t out[10])
{
    uint64_t mantissa = 0;
    unsigned exponent = 0;
    double value = r->value;
    bool negative = signbit(value);
    if (r->exact && r->integer) {
        negative = r->integer < 0;
        mantissa = negative ? -(uint64_t)r->integer : (uint64_t)r->integer;
        int shift = __builtin_clzll(mantissa);
        mantissa <<= shift;
        exponent = (unsigned)(16383 + 63 - shift);
    } else if (isnan(value)) {
        mantissa = 0xc000000000000000;
        exponent = 0x7fff;
    } else if (isinf(value)) {
        mantissa = 0x8000000000000000;
        exponent = 0x7fff;
    } else if (value != 0) {
        int power;
        double fraction = frexp(fabs(value), &power);
        mantissa = (uint64_t)ldexp(fraction, 64);
        exponent = (unsigned)(power + 16382);
    }
    exponent |= negative ? 0x8000 : 0;
    memcpy(out, &mantissa, 8);
    out[8] = (uint8_t)exponent;
    out[9] = (uint8_t)(exponent >> 8);
}

static void load_extended(Real *r, const uint8_t in[10])
{
    uint64_t mantissa;
    memcpy(&mantissa, in, 8);
    unsigned exponent = in[8] | (in[9] & 0x7fu) << 8;
    double value;
    if (exponent == 0x7fff)
        value = mantissa << 1 ? NAN : INFINITY;
    else
        value = ldexp((double)mantissa, (int)exponent - 16383 - 63);
    bool negative = in[9] & 0x80;
    set_real(r, negative ? -value : value);
    /* Integers from FILD that lost bits above. */
    int shift = 16383 + 63 - (int)exponent;
    if (mantissa && shift > 0 && shift < 11 && !(mantissa & ((1ull << shift) - 1))) {
        r->integer = (int64_t)(mantissa >> shift);
        if (negative)
            r->integer = -r->integer;
        r->exact = true;
    }
}

static void store_environment(Cpu *c, uint32_t at, bool wide)
{
    const uint16_t values[] = { c->control, fpu_status(c), fpu_tags(c), 0, 0, 0, 0 };
    for (uint32_t i = 0; i < 7; ++i)
        if (wide)
            write16(c, at + 2 * i, values[i]);
        else
            write32(c, at + 4 * i, i < 3 ? 0xffff0000 | values[i] : 0);
}

static void load_environment(Cpu *c, uint32_t at, bool wide)
{
    const uint32_t step = wide ? 2 : 4;
    c->control = read16(c, at);
    set_fpu_status(c, read16(c, at + step));
    set_fpu_tags(c, read16(c, at + 2 * step));
}

static void fpu_reset(Cpu *c)
{
    c->control = 0x37f;
    c->status = 0;
    c->top = 0;
    c->empty = 0xff;
}

static void store_integer(Cpu *c, uint32_t at, int size, bool truncate)
{
    const Real *r = st(c, 0);
    if (size == 8 && r->exact) {
        write64(c, at, (uint64_t)r->integer);
        return;
    }
    double value = truncate ? trunc(r->value) : round_real(c, r->value);
    double limit = size == 2 ? 32768.0 : size == 4 ? 2147483648.0 : 9223372036854775808.0;
    bool fits = value >= -limit && value < limit;
    int64_t integer = fits ? (int64_t)value : INT64_MIN >> (64 - 8 * size);
    if (size == 2)
        write16(c, at, (uint16_t)integer);
    else if (size == 4)
        write32(c, at, (uint32_t)integer);
    else
        write64(c, at, (uint64_t)integer);
}

static void push_integer(Cpu *c, int64_t value)
{
    push_real(c, (double)value);
    st(c, 0)->integer = value;
    st(c, 0)->exact = true;
}

static float read_float(Cpu *c, uint32_t at)
{
    uint32_t bits = read32(c, at);
    float value;
    memcpy(&value, &bits, 4);
    return value;
}

static double read_double(Cpu *c, uint32_t at)
{
    uint64_t bits = read64(c, at);
    double value;
    memcpy(&value, &bits, 8);
    return value;
}

static void write_float(Cpu *c, uint32_t at, double number)
{
    float value = (float)number;
    uint32_t bits;
    memcpy(&bits, &value, 4);
    write32(c, at, bits);
}

static void write_double(Cpu *c, uint32_t at, double value)
{
    uint64_t bits;
    memcpy(&bits, &value, 8);
    write64(c, at, bits);
}

static void load_packed(Cpu *c, uint32_t at)
{
    int64_t value = 0;
    for (uint32_t i = 9; i-- > 0;) {
        uint8_t byte = read8(c, at + i);
        value = value * 100 + (byte >> 4) * 10 + (byte & 15);
    }
    push_integer(c, read8(c, at + 9) & 0x80 ? -value : value);
}

static void store_packed(Cpu *c, uint32_t at)
{
    double value = round_real(c, st(c, 0)->value);
    uint64_t rest = (uint64_t)fmin(fabs(value), 999999999999999999.0);
    for (uint32_t i = 0; i < 9; ++i) {
        write8(c, at + i, (uint8_t)(rest % 10 | rest / 10 % 10 << 4));
        rest /= 100;
    }
    write8(c, at + 9, signbit(value) ? 0x80 : 0);
}

static void fpu_memory(Cpu *c, unsigned opcode, unsigned operation, uint32_t at, bool wide)
{
    double value;
    switch ((opcode & 7) << 3 | operation) {
    default: /* D8, DA, DC, DE: arithmetic. */
        if (opcode & 1)
            return;
        value = opcode == 0xd8 ? read_float(c, at) : opcode == 0xda ? (int32_t)read32(c, at)
                : opcode == 0xdc ? read_double(c, at) : (int16_t)read16(c, at);
        if (operation == 2 || operation == 3)
            compare_real(c, value);
        else
            set_real(st(c, 0), calculate(c, operation, st(c, 0)->value, value));
        if (operation == 3)
            pop_real(c);
        return;
    case 010: push_real(c, read_float(c, at)); return;
    case 013: write_float(c, at, st(c, 0)->value); pop_real(c); return;
    case 012: write_float(c, at, st(c, 0)->value); return;
    case 014: load_environment(c, at, wide); return;
    case 015: c->control = read16(c, at); return;
    case 016: store_environment(c, at, wide); return;
    case 017: write16(c, at, c->control); return;
    case 030: push_integer(c, (int32_t)read32(c, at)); return;
    case 031: store_integer(c, at, 4, true); pop_real(c); return;
    case 032: store_integer(c, at, 4, false); return;
    case 033: store_integer(c, at, 4, false); pop_real(c); return;
    case 035: {
        uint8_t bytes[10];
        for (uint32_t i = 0; i < 10; ++i)
            bytes[i] = read8(c, at + i);
        push_real(c, 0);
        load_extended(st(c, 0), bytes);
        return;
    }
    case 037: {
        uint8_t bytes[10];
        store_extended(st(c, 0), bytes);
        for (uint32_t i = 0; i < 10; ++i)
            write8(c, at + i, bytes[i]);
        pop_real(c);
        return;
    }
    case 050: push_real(c, read_double(c, at)); return;
    case 051: store_integer(c, at, 8, true); pop_real(c); return;
    case 052: write_double(c, at, st(c, 0)->value); return;
    case 053: write_double(c, at, st(c, 0)->value); pop_real(c); return;
    case 054: /* FRSTOR */
    case 056: /* FNSAVE */
        if (operation == 4)
            load_environment(c, at, wide);
        else
            store_environment(c, at, wide);
        at += wide ? 14 : 28;
        for (unsigned i = 0; i < 8; ++i) {
            uint8_t bytes[10];
            if (operation == 6)
                store_extended(st(c, i), bytes);
            for (uint32_t k = 0; k < 10; ++k) {
                if (operation == 6)
                    write8(c, at + 10 * i + k, bytes[k]);
                else
                    bytes[k] = read8(c, at + 10 * i + k);
            }
            if (operation == 4)
                load_extended(st(c, i), bytes);
        }
        if (operation == 6)
            fpu_reset(c);
        return;
    case 057: write16(c, at, fpu_status(c)); return;
    case 070: push_integer(c, (int16_t)read16(c, at)); return;
    case 071: store_integer(c, at, 2, true); pop_real(c); return;
    case 072: store_integer(c, at, 2, false); return;
    case 073: store_integer(c, at, 2, false); pop_real(c); return;
    case 074: load_packed(c, at); return;
    case 075: push_integer(c, (int64_t)read64(c, at)); return;
    case 076: store_packed(c, at); pop_real(c); return;
    case 077: store_integer(c, at, 8, false); pop_real(c); return;
    }
}

/* D9 E0 to D9 FF. */
static bool fpu_function(Cpu *c, unsigned number)
{
    static const double constants[] = { 1, 3.32192809488736234787, 1.44269504088896340736,
                                        3.14159265358979323846, 0.30102999566398119521,
                                        0.69314718055994530942, 0 };
    Real *a = st(c, 0), *b = st(c, 1);
    double x = a->value, y = b->value;
    switch (number) {
    case 0x00: set_real(a, -x); return true;
    case 0x01: set_real(a, fabs(x)); return true;
    case 0x04: compare_real(c, 0); return true;
    case 0x05: { /* FXAM */
        unsigned kind = c->empty >> c->top & 1 ? FPU_C3 | FPU_C0 : isnan(x) ? FPU_C0
                        : isinf(x) ? FPU_C2 | FPU_C0 : x == 0 ? FPU_C3 : FPU_C2;
        c->status = (uint16_t)((c->status & ~(FPU_C0 | FPU_C1 | FPU_C2 | FPU_C3)) | kind |
                               (signbit(x) ? FPU_C1 : 0));
        return true;
    }
    case 0x08: case 0x09: case 0x0a: case 0x0b: case 0x0c: case 0x0d: case 0x0e:
        push_real(c, constants[number - 8]);
        return true;
    case 0x10: set_real(a, exp2(x) - 1); return true;
    case 0x11: set_real(b, y * log2(x)); pop_real(c); return true;
    case 0x12: set_real(a, tan(x)); push_real(c, 1); break;
    case 0x13: set_real(b, atan2(y, x)); pop_real(c); return true;
    case 0x14: /* FXTRACT */
        set_real(a, logb(x));
        push_real(c, scalbn(x, -ilogb(x)));
        return true;
    case 0x15: case 0x18: { /* FPREM1, FPREM: always complete. */
        double quotient = number == 0x15 ? nearbyint(x / y) : trunc(x / y);
        unsigned bits = (unsigned)(uint64_t)fabs(fmod(quotient, 8));
        set_real(a, number == 0x15 ? remainder(x, y) : fmod(x, y));
        c->status = (uint16_t)((c->status & ~(FPU_C0 | FPU_C1 | FPU_C2 | FPU_C3)) |
                               (bits & 4 ? FPU_C0 : 0) | (bits & 2 ? FPU_C3 : 0) | (bits & 1 ? FPU_C1 : 0));
        return true;
    }
    case 0x16: c->top = (c->top - 1) & 7; return true;
    case 0x17: c->top = (c->top + 1) & 7; return true;
    case 0x19: set_real(b, y * log1p(x) * constants[2]); pop_real(c); return true;
    case 0x1a: set_real(a, narrow(c, sqrt(x))); return true;
    case 0x1b: set_real(a, sin(x)); push_real(c, cos(x)); break;
    case 0x1c:
        if (!a->exact)
            set_real(a, round_real(c, x));
        return true;
    case 0x1d: set_real(a, scalbn(x, (int)trunc(fmax(fmin(y, 40000), -40000)))); return true;
    case 0x1e: set_real(a, sin(x)); break;
    case 0x1f: set_real(a, cos(x)); break;
    default: return false;
    }
    c->status &= (uint16_t)~FPU_C2; /* The argument was in range. */
    return true;
}

/* Returns false for invalid instructions. */
static bool fpu_registers(Cpu *c, unsigned opcode, unsigned modrm)
{
    unsigned operation = modrm >> 3 & 7, i = modrm & 7;
    Real *a = st(c, 0), *b = st(c, i);
    switch (opcode) {
    case 0xd8:
        if (operation == 2 || operation == 3)
            compare_real(c, b->value);
        else
            set_real(a, calculate(c, operation, a->value, b->value));
        if (operation == 3)
            pop_real(c);
        return true;
    case 0xdc:
    case 0xde:
        if (operation == 2 || operation == 3) {
            compare_real(c, b->value);
            if (operation == 3)
                pop_real(c);
        } else {
            /* The encodings of the subtractions and divisions are swapped. */
            set_real(b, calculate(c, operation >= 4 ? operation ^ 1 : operation, b->value, a->value));
        }
        if (opcode == 0xde)
            pop_real(c);
        return true;
    case 0xd9:
        if (operation == 0) {
            Real copy = *b;
            push_real(c, 0);
            *st(c, 0) = copy;
        } else if (operation == 1) {
            Real copy = *a;
            *a = *b;
            *b = copy;
        } else if (operation >= 4) {
            return fpu_function(c, modrm - 0xe0);
        } else {
            return modrm == 0xd0; /* FNOP */
        }
        return true;
    case 0xda:
    case 0xdb:
        if (operation < 4) { /* FCMOV */
            static const uint8_t codes[] = { 2, 4, 6, 10 };
            if (condition(c, codes[operation] | (opcode == 0xdb)))
                *a = *b;
            return true;
        }
        if (modrm == 0xe9 && opcode == 0xda) { /* FUCOMPP */
            compare_real(c, st(c, 1)->value);
            pop_real(c);
            pop_real(c);
            return true;
        }
        if (opcode == 0xda)
            return false;
        if (operation == 5 || operation == 6)
            compare_flags(c, b->value);
        else if (modrm == 0xe2)
            c->status &= 0x7f00;
        else if (modrm == 0xe3)
            fpu_reset(c);
        else /* FENI, FDISI and FSETPM do nothing. */
            return modrm < 0xe5;
        return true;
    case 0xdd:
        switch (operation) {
        case 0: c->empty |= (uint8_t)(1u << ((c->top + i) & 7)); return true;
        case 2: *b = *a; c->empty &= (uint8_t)~(1u << ((c->top + i) & 7)); return true;
        case 3: *b = *a; c->empty &= (uint8_t)~(1u << ((c->top + i) & 7)); pop_real(c); return true;
        case 4: compare_real(c, b->value); return true;
        case 5: compare_real(c, b->value); pop_real(c); return true;
        }
        return false;
    default: /* DF */
        if (modrm == 0xe0) {
            set16(c, EAX, fpu_status(c));
        } else if (operation == 5 || operation == 6) {
            compare_flags(c, b->value);
            pop_real(c);
        } else {
            return false;
        }
        return true;
    }
}

/* Rare instructions */

static void adjust_decimal(Cpu *c, unsigned opcode, unsigned base)
{
    uint8_t al = (uint8_t)c->r[EAX], ah = (uint8_t)(c->r[EAX] >> 8);
    uint32_t carry = flag_c(c), adjust = (al & 15) > 9 || flag_a(c);
    switch (opcode) {
    case 0x27: /* DAA */
    case 0x2f: { /* DAS */
        uint8_t change = adjust ? 6 : 0;
        if (al > 0x99 || carry) {
            change |= 0x60;
            carry = 1;
        } else if (opcode == 0x2f && al < change) {
            carry = 1;
        }
        al = (uint8_t)(opcode == 0x27 ? al + change : al - change);
        set8(c, EAX, al);
        c->result = (uint32_t)(int8_t)al;
        c->carries = make_carries(carry, 0) | adjust << 3;
        break;
    }
    case 0x37: /* AAA */
    case 0x3f: { /* AAS */
        uint32_t ax = c->r[EAX] & 0xffff, flags = get_flags(c) & ~(uint32_t)(FLAG_C | FLAG_A);
        if (adjust)
            ax = opcode == 0x37 ? ax + 0x106 : ax - 0x106;
        set16(c, EAX, (uint16_t)(ax & 0xff0f));
        set_status(c, flags | (adjust ? FLAG_C | FLAG_A : 0));
        break;
    }
    case 0xd4: /* AAM, base is not 0. */
        set16(c, EAX, (uint16_t)(al / base << 8 | al % base));
        logic8(c, (uint8_t)(al % base));
        break;
    case 0xd5: /* AAD */
        al = (uint8_t)(al + ah * base);
        set16(c, EAX, al);
        logic8(c, al);
        break;
    }
}

/* A Pentium without MMX. */
static void identify(Cpu *c)
{
    uint32_t leaf = c->r[EAX];
    c->r[EAX] = c->r[EBX] = c->r[ECX] = c->r[EDX] = 0;
    if (leaf == 0) {
        c->r[EAX] = 1;
        memcpy(&c->r[EBX], "Genu", 4);
        memcpy(&c->r[EDX], "ineI", 4);
        memcpy(&c->r[ECX], "ntel", 4);
    } else {
        c->r[EAX] = 0x543; /* A Pentium with FPU and time stamp counter. */
        c->r[EDX] = 0x11;
    }
}

/* A hook may change where the program goes on. */
COLD void run_code_hooks(Cpu *c, uint32_t address)
{
    for (size_t i = 0; i < c->hook_count; ++i)
        if (c->hooks[i].address == address)
            c->hooks[i].callback(c, address, 1, c->hooks[i].user);
}

/* The loop */

#define EIP() ((uint32_t)(pc - code))
#define R(i) (c->r[i])

/* An effective address without its segment, whose number goes to where. */
INLINE uint32_t effective(Cpu *c, const uint8_t **at, unsigned modrm, bool small, unsigned *where)
{
    const uint8_t *pc = *at;
    unsigned mod = modrm >> 6, rm = modrm & 7;
    uint32_t address;
    *where = DS;
    if (UNLIKELY(small)) {
        static const uint8_t first[] = { EBX, EBX, EBP, EBP, ESI, EDI, EBP, EBX };
        if (!mod && rm == 6) {
            address = fetch16(pc);
            pc += 2;
        } else {
            address = c->r[first[rm]];
            if (rm < 4)
                address += c->r[rm & 1 ? EDI : ESI];
            if (rm == 2 || rm == 3 || rm == 6)
                *where = SS;
            if (mod == 1)
                address += (uint32_t)(int8_t)*pc++;
            else if (mod == 2) {
                address += fetch16(pc);
                pc += 2;
            }
        }
        *at = pc;
        return address & 0xffff;
    }
    if (rm == 4) {
        unsigned sib = *pc++, base = sib & 7, index = sib >> 3 & 7;
        if (base == 5 && !mod) {
            address = fetch32(pc);
            pc += 4;
        } else {
            address = c->r[base];
            if (base == ESP || base == EBP)
                *where = SS;
        }
        if (index != 4)
            address += c->r[index] << (sib >> 6);
    } else if (rm == 5 && !mod) {
        address = fetch32(pc);
        pc += 4;
    } else {
        address = c->r[rm];
        if (rm == EBP)
            *where = SS;
    }
    if (mod == 1) {
        address += (uint32_t)(int8_t)*pc++;
    } else if (mod == 2) {
        address += fetch32(pc);
        pc += 4;
    }
    *at = pc;
    return address;
}

INLINE void set_stack(Cpu *c, uint32_t value)
{
    c->r[ESP] = (c->r[ESP] & ~c->stack_mask) | (value & c->stack_mask);
}

INLINE void move_stack(Cpu *c, uint32_t by)
{
    set_stack(c, c->r[ESP] + by);
}

/* What is so many bytes above the top. */
INLINE uint32_t stack32(Cpu *c, uint32_t offset)
{
    return read32(c, c->base[SS] + ((c->r[ESP] + offset) & c->stack_mask));
}

INLINE uint16_t stack16(Cpu *c, uint32_t offset)
{
    return read16(c, c->base[SS] + ((c->r[ESP] + offset) & c->stack_mask));
}

INLINE void push32(Cpu *c, uint32_t value)
{
    write32(c, c->base[SS] + ((c->r[ESP] - 4) & c->stack_mask), value);
    move_stack(c, -4u);
}

INLINE uint32_t pop32(Cpu *c)
{
    uint32_t value = stack32(c, 0);
    move_stack(c, 4);
    return value;
}

INLINE void push16(Cpu *c, uint16_t value)
{
    write16(c, c->base[SS] + ((c->r[ESP] - 2) & c->stack_mask), value);
    move_stack(c, -2u);
}

INLINE uint16_t pop16(Cpu *c)
{
    uint16_t value = stack16(c, 0);
    move_stack(c, 2);
    return value;
}

/* String instructions. The size is in bytes. Returns how often it repeated. */
static uint32_t string(Cpu *c, unsigned opcode, uint32_t size, int repeat, int segment, bool small)
{
    uint32_t step = c->other_flags & FLAG_D ? -size : size;
    uint32_t mask = small ? 0xffff : 0xffffffff;
    uint32_t count = repeat ? R(ECX) & mask : 1;
    uint32_t from = c->base[segment < 0 ? DS : segment], to = c->base[ES];
    const uint32_t all = count;
    unsigned kind = opcode & 0xfe;
    if (!count)
        return 0;

#define READ(at) (size == 1 ? read8(c, at) : size == 2 ? read16(c, at) : read32(c, at))
#define WRITE(at, value) \
    (size == 1 ? write8(c, at, (uint8_t)(value)) : size == 2 ? write16(c, at, (uint16_t)(value)) \
                                                             : write32(c, at, value))
#define ADVANCE(index) (R(index) = (R(index) & ~mask) | ((R(index) + step) & mask))
    bool done = false;
    while (!done && !c->error) {
        uint32_t source = from + (R(ESI) & mask), target = to + (R(EDI) & mask), value;
        switch (kind) {
        case 0xa4: /* MOVS */
            value = READ(source);
            WRITE(target, value);
            ADVANCE(ESI);
            ADVANCE(EDI);
            break;
        case 0xa6: /* CMPS */
        case 0xae: { /* SCAS */
            uint32_t a = kind == 0xa6 ? READ(source) : R(EAX), b = READ(target);
            if (size == 1)
                sub8(c, (uint8_t)a, (uint8_t)b, 0);
            else if (size == 2)
                sub16(c, (uint16_t)a, (uint16_t)b, 0);
            else
                sub32(c, a, b, 0);
            if (kind == 0xa6)
                ADVANCE(ESI);
            ADVANCE(EDI);
            done = repeat && flag_z(c) != (repeat == 0xf3);
            break;
        }
        case 0xaa: /* STOS */
            WRITE(target, R(EAX));
            ADVANCE(EDI);
            break;
        case 0xac: /* LODS */
            value = READ(source);
            if (size == 1)
                set8(c, EAX, (uint8_t)value);
            else if (size == 2)
                set16(c, EAX, (uint16_t)value);
            else
                R(EAX) = value;
            ADVANCE(ESI);
            break;
        case 0x6c: /* INS */
            value = c->on_in ? c->on_in(c, R(EDX) & 0xffff, (int)size, c->in_user) : 0xffffffff;
            WRITE(target, value);
            ADVANCE(EDI);
            break;
        default: /* OUTS */
            value = READ(source);
            if (c->on_out)
                c->on_out(c, R(EDX) & 0xffff, (int)size, value, c->out_user);
            ADVANCE(ESI);
            break;
        }
        if (!repeat)
            return 0;
        --count;
        R(ECX) = (R(ECX) & ~mask) | count;
        done = done || !count;
    }
#undef READ
#undef WRITE
#undef ADVANCE
    return all - count;
}

/* If single is set, this returns after one instruction. */
INLINE void execute(Cpu *c, const bool single)
{
    const uint8_t *code = c->memory + c->base[CS];
    const uint8_t *pc = code + c->eip;
    const uint8_t *begin = pc;
    unsigned opcode, modrm = 0, where, wide;
    int segment, repeat;
    bool small;
    uint32_t address = 0, value, repeated = 0;

#define SEGMENT() c->base[segment < 0 ? where : (unsigned)segment]
#define DECODE() \
    do { \
        modrm = *pc++; \
        if (modrm < 0xc0) { \
            address = effective(c, &pc, modrm, small, &where); \
            address += SEGMENT(); \
        } \
    } while (0)
#define REG (modrm >> 3 & 7)
#define RM (modrm & 7)
#define GET(bits) (modrm >= 0xc0 ? get##bits(c, RM) : read##bits(c, address))
#define PUT(bits, value) (modrm >= 0xc0 ? set##bits(c, RM, value) : write##bits(c, address, value))
/* Cases for 32 and 16 bits. The body uses BITS, TYPE and so on. */
#define W(n) (0x100 | (n)) /* With 16-bit operands. */
#define X(n) (0x200 | (n)) /* After 0F. */
#define IMMEDIATE8() ((uint32_t)(int8_t)*pc++)
#define IMMEDIATE16() (pc += 2, fetch16(pc - 2))
#define IMMEDIATE32() (pc += 4, fetch32(pc - 4))
#define IMMEDIATE_ADDRESS() (small ? IMMEDIATE16() : IMMEDIATE32())
/* Leaves the block for another address. */
#define JUMP(target) \
    do { \
        pc = code + (uint32_t)(target); \
        goto block; \
    } while (0)
#define RAISE(number) \
    do { \
        vector = (number); \
        goto interrupt; \
    } while (0)

    uint32_t vector;
    const uint8_t *start = pc; /* Of the block. */
    bool started = false;
    if (!single && c->on_block) {
        c->on_block(c, c->base[CS] + c->eip, 0, c->block_user);
        if (c->stop)
            return;
    }

    for (;;) {
        if (single && started) {
            c->eip = EIP();
            return;
        }
        started = true;
        begin = pc;
        size_t at = (size_t)(pc - c->memory);
        if (UNLIKELY(at >= c->fetch_limit)) {
            /* The sum of base and offset may have to wrap. */
            c->eip = EIP();
            at = c->base[CS] + c->eip;
            if (at >= c->fetch_limit) {
                c->error = UC_ERR_MEMORY;
                return;
            }
            start = begin = pc = c->memory + at;
            code = pc - c->eip;
        }
        if (UNLIKELY(c->filter[at % FILTER_SIZE])) {
            const uint32_t eip = c->eip = EIP();
            run_code_hooks(c, (uint32_t)at);
            if (c->stop)
                return;
            if (c->eip != eip || c->memory + c->base[CS] + eip != pc) {
                code = c->memory + c->base[CS];
                start = pc = code + c->eip;
                continue;
            }
        }
        segment = -1;
        repeat = 0;
        small = c->small;
        wide = small ? 0x100 : 0;
        opcode = *pc++;
again:
        switch (opcode | wide) {
        /* Prefixes */
#define BOTH(n) case n: case W(n)
        BOTH(0x26): segment = ES; opcode = *pc++; goto again;
        BOTH(0x2e): segment = CS; opcode = *pc++; goto again;
        BOTH(0x36): segment = SS; opcode = *pc++; goto again;
        BOTH(0x3e): segment = DS; opcode = *pc++; goto again;
        BOTH(0x64): segment = FS; opcode = *pc++; goto again;
        BOTH(0x65): segment = GS; opcode = *pc++; goto again;
        BOTH(0x66): wide = c->small ? 0 : 0x100; opcode = *pc++; goto again;
        BOTH(0x67): small = !c->small; opcode = *pc++; goto again;
        BOTH(0xf0): opcode = *pc++; goto again;
        BOTH(0xf2):
        BOTH(0xf3): repeat = (int)opcode; opcode = *pc++; goto again;
        BOTH(0x0f): opcode = X(*pc++); goto again;

        /* The eight operations in their six forms */
#define ALU(n, operation) \
        BOTH(n + 0): { \
            DECODE(); \
            uint8_t r = alu8(c, operation, GET(8), get8(c, REG)); \
            if (operation != 7) \
                PUT(8, r); \
            break; \
        } \
        case n + 1: { \
            DECODE(); \
            uint32_t r = alu32(c, operation, GET(32), get32(c, REG)); \
            if (operation != 7) \
                PUT(32, r); \
            break; \
        } \
        case W(n + 1): { \
            DECODE(); \
            uint16_t r = alu16(c, operation, GET(16), get16(c, REG)); \
            if (operation != 7) \
                PUT(16, r); \
            break; \
        } \
        BOTH(n + 2): DECODE(); set8(c, REG, alu8(c, operation, get8(c, REG), GET(8))); break; \
        case n + 3: DECODE(); set32(c, REG, alu32(c, operation, get32(c, REG), GET(32))); break; \
        case W(n + 3): DECODE(); set16(c, REG, alu16(c, operation, get16(c, REG), GET(16))); break; \
        BOTH(n + 4): set8(c, EAX, alu8(c, operation, get8(c, EAX), *pc)); ++pc; break; \
        case n + 5: value = IMMEDIATE32(); R(EAX) = alu32(c, operation, R(EAX), value); break; \
        case W(n + 5): value = IMMEDIATE16(); \
            set16(c, EAX, alu16(c, operation, get16(c, EAX), (uint16_t)value)); break;
        ALU(0x00, 0)
        ALU(0x08, 1)
        ALU(0x10, 2)
        ALU(0x18, 3)
        ALU(0x20, 4)
        ALU(0x28, 5)
        ALU(0x30, 6)
        ALU(0x38, 7)

        BOTH(0x27): BOTH(0x2f): BOTH(0x37): BOTH(0x3f): adjust_decimal(c, opcode, 10); break;

#define EACH(n) case n: case n + 1: case n + 2: case n + 3: case n + 4: case n + 5: case n + 6: case n + 7
        EACH(0x40): R(opcode & 7) = inc32(c, R(opcode & 7)); break;
        EACH(W(0x40)): set16(c, opcode & 7, inc16(c, get16(c, opcode & 7))); break;
        EACH(0x48): R(opcode & 7) = dec32(c, R(opcode & 7)); break;
        EACH(W(0x48)): set16(c, opcode & 7, dec16(c, get16(c, opcode & 7))); break;
        EACH(0x50): push32(c, R(opcode & 7)); break;
        EACH(W(0x50)): push16(c, get16(c, opcode & 7)); break;
        EACH(0x58): value = pop32(c); R(opcode & 7) = value; break;
        EACH(W(0x58)): value = pop16(c); set16(c, opcode & 7, (uint16_t)value); break;

        /* Segment registers */
        case 0x06: push32(c, c->selector[ES]); break;
        case 0x0e: push32(c, c->selector[CS]); break;
        case 0x16: push32(c, c->selector[SS]); break;
        case 0x1e: push32(c, c->selector[DS]); break;
        case X(0xa0): push32(c, c->selector[FS]); break;
        case X(0xa8): push32(c, c->selector[GS]); break;
        case W(0x06): push16(c, c->selector[ES]); break;
        case W(0x0e): push16(c, c->selector[CS]); break;
        case W(0x16): push16(c, c->selector[SS]); break;
        case W(0x1e): push16(c, c->selector[DS]); break;
        case W(X(0xa0)): push16(c, c->selector[FS]); break;
        case W(X(0xa8)): push16(c, c->selector[GS]); break;
#define LOAD_SEGMENT(index, selector) \
        do { \
            if (UNLIKELY((vector = load_segment(c, index, selector)))) \
                goto interrupt; \
        } while (0)
        /* The stack pointer changes only if there was no exception, and by the
           size that the stack had. */
#define POP_SEGMENT(n, index) \
        BOTH(n): { \
            const uint32_t mask = c->stack_mask; \
            LOAD_SEGMENT(index, stack16(c, 0)); \
            c->r[ESP] = (c->r[ESP] & ~mask) | ((c->r[ESP] + (wide ? 2 : 4)) & mask); \
            c->interrupted = index == SS; \
            break; \
        }
        POP_SEGMENT(0x07, ES)
        POP_SEGMENT(0x17, SS)
        POP_SEGMENT(0x1f, DS)
        POP_SEGMENT(X(0xa1), FS)
        POP_SEGMENT(X(0xa9), GS)
        BOTH(0x8c):
            DECODE();
            if (REG > 5)
                RAISE(6);
            if (modrm >= 0xc0 && !wide)
                R(RM) = c->selector[REG];
            else
                PUT(16, c->selector[REG]);
            break;
        BOTH(0x8e):
            DECODE();
            if (REG > 5 || REG == CS)
                RAISE(6);
            value = GET(16);
            LOAD_SEGMENT(REG, (uint16_t)value);
            c->interrupted = REG == SS; /* No single step after it. */
            break;
#define LOAD_FAR(n, index) \
        BOTH(n): \
            DECODE(); \
            if (modrm >= 0xc0) \
                RAISE(6); \
            value = wide ? read16(c, address) : read32(c, address); \
            LOAD_SEGMENT(index, read16(c, address + (wide ? 2 : 4))); \
            if (wide) \
                set16(c, REG, (uint16_t)value); \
            else \
                R(REG) = value; \
            break;
        LOAD_FAR(0xc4, ES)
        LOAD_FAR(0xc5, DS)
        LOAD_FAR(X(0xb2), SS)
        LOAD_FAR(X(0xb4), FS)
        LOAD_FAR(X(0xb5), GS)

        /* Stack */
        case 0x60: {
            uint32_t old = R(ESP);
            for (unsigned i = 0; i < 8; ++i)
                push32(c, i == ESP ? old : R(i));
            break;
        }
        case W(0x60): {
            uint16_t old = get16(c, ESP);
            for (unsigned i = 0; i < 8; ++i)
                push16(c, i == ESP ? old : get16(c, i));
            break;
        }
        case 0x61:
            for (unsigned i = 8; i-- > 0;) {
                value = pop32(c);
                if (i != ESP)
                    R(i) = value;
            }
            break;
        case W(0x61):
            for (unsigned i = 8; i-- > 0;) {
                value = pop16(c);
                if (i != ESP)
                    set16(c, i, (uint16_t)value);
            }
            break;
        case 0x68: value = IMMEDIATE32(); push32(c, value); break;
        case W(0x68): value = IMMEDIATE16(); push16(c, (uint16_t)value); break;
        case 0x6a: value = IMMEDIATE8(); push32(c, value); break;
        case W(0x6a): value = IMMEDIATE8(); push16(c, (uint16_t)value); break;
        case 0x8f: /* The address is calculated after ESP changed. */
            value = pop32(c);
            DECODE();
            PUT(32, value);
            break;
        case W(0x8f):
            value = pop16(c);
            DECODE();
            PUT(16, (uint16_t)value);
            break;
        case 0x9c: push32(c, get_flags(c)); break;
        case W(0x9c): push16(c, (uint16_t)get_flags(c)); break;
        case 0x9d: value = pop32(c); restore_flags(c, value); goto block;
        case W(0x9d): value = pop16(c); restore_flags(c, (c->other_flags & 0xffff0000) | value); goto block;
        BOTH(0xc8): {
            const uint32_t size = fetch16(pc), step = wide ? 2 : 4;
            const unsigned level = pc[2] & 31;
            pc += 3;
            if (wide)
                push16(c, get16(c, EBP));
            else
                push32(c, R(EBP));
            const uint32_t frame = R(ESP);
            for (unsigned i = 1; i < level; ++i) {
                const uint32_t from = c->base[SS] + ((R(EBP) - i * step) & c->stack_mask);
                if (wide)
                    push16(c, read16(c, from));
                else
                    push32(c, read32(c, from));
            }
            if (level && wide)
                push16(c, (uint16_t)frame);
            else if (level)
                push32(c, frame);
            R(EBP) = (R(EBP) & ~c->stack_mask) | (frame & c->stack_mask);
            move_stack(c, -size);
            break;
        }
        case 0xc9: set_stack(c, R(EBP)); value = pop32(c); R(EBP) = value; break;
        case W(0xc9): set_stack(c, R(EBP)); value = pop16(c); set16(c, EBP, (uint16_t)value); break;

        BOTH(0x62): { /* BOUND */
            DECODE();
            if (modrm >= 0xc0)
                RAISE(6);
            int32_t index = wide ? (int16_t)R(REG) : (int32_t)R(REG);
            int32_t low = wide ? (int16_t)read16(c, address) : (int32_t)read32(c, address);
            int32_t high = wide ? (int16_t)read16(c, address + 2) : (int32_t)read32(c, address + 4);
            if (index < low || index > high)
                RAISE(5);
            break;
        }
        BOTH(0x63): { /* ARPL */
            if (!c->is_protected)
                RAISE(6);
            DECODE();
            uint16_t target = GET(16), source = get16(c, REG);
            uint32_t flags = get_flags(c) & ~(uint32_t)FLAG_Z;
            if ((target & 3) < (source & 3)) {
                PUT(16, (uint16_t)((target & ~3) | (source & 3)));
                flags |= FLAG_Z;
            }
            set_status(c, flags);
            break;
        }

        /* Multiplication and division */
        case 0x69: {
            DECODE();
            uint32_t a = GET(32);
            int64_t r = (int64_t)(int32_t)a * (int32_t)IMMEDIATE32();
            R(REG) = (uint32_t)r;
            multiply_flags(c, (uint32_t)r, r != (int32_t)r);
            break;
        }
        case 0x6b: {
            DECODE();
            uint32_t a = GET(32);
            int64_t r = (int64_t)(int32_t)a * (int32_t)IMMEDIATE8();
            R(REG) = (uint32_t)r;
            multiply_flags(c, (uint32_t)r, r != (int32_t)r);
            break;
        }
        case X(0xaf): {
            DECODE();
            int64_t r = (int64_t)(int32_t)R(REG) * (int32_t)GET(32);
            R(REG) = (uint32_t)r;
            multiply_flags(c, (uint32_t)r, r != (int32_t)r);
            break;
        }
        case W(0x69):
        case W(0x6b):
        case W(X(0xaf)): {
            DECODE();
            int32_t r = (int16_t)GET(16);
            r *= opcode == 0x69 ? (int16_t)IMMEDIATE16() : opcode == 0x6b ? (int32_t)IMMEDIATE8()
                                                                          : (int16_t)get16(c, REG);
            set16(c, REG, (uint16_t)r);
            multiply_flags(c, (uint32_t)(int32_t)(int16_t)r, r != (int16_t)r);
            break;
        }
        BOTH(0xf6): {
            DECODE();
            uint8_t a = GET(8);
            uint32_t ax = R(EAX) & 0xffff;
            switch (REG) {
            case 0: case 1: logic8(c, a & *pc); ++pc; break;
            case 2: PUT(8, (uint8_t)~a); break;
            case 3: PUT(8, sub8(c, 0, a, 0)); break;
            case 4: {
                uint32_t r = (ax & 0xff) * a;
                set16(c, EAX, (uint16_t)r);
                multiply_flags(c, (uint32_t)(int8_t)r, r > 0xff);
                break;
            }
            case 5: {
                int32_t r = (int8_t)ax * (int8_t)a;
                set16(c, EAX, (uint16_t)r);
                multiply_flags(c, (uint32_t)(int8_t)r, r != (int8_t)r);
                break;
            }
            case 6:
                if (!a || ax / a > 0xff)
                    RAISE(0);
                set16(c, EAX, (uint16_t)(ax % a << 8 | ax / a));
                break;
            case 7: {
                int32_t n = (int16_t)ax, d = (int8_t)a;
                if (!d || n / d != (int8_t)(n / d))
                    RAISE(0);
                set16(c, EAX, (uint16_t)((uint32_t)(n % d) << 8 | (uint8_t)(n / d)));
                break;
            }
            }
            break;
        }
        case 0xf7: {
            DECODE();
            uint32_t a = GET(32);
            switch (REG) {
            case 0: case 1: value = IMMEDIATE32(); logic32(c, a & value); break;
            case 2: PUT(32, ~a); break;
            case 3: PUT(32, sub32(c, 0, a, 0)); break;
            case 4: {
                uint64_t r = (uint64_t)R(EAX) * a;
                R(EAX) = (uint32_t)r;
                R(EDX) = (uint32_t)(r >> 32);
                multiply_flags(c, (uint32_t)r, r >> 32);
                break;
            }
            case 5: {
                int64_t r = (int64_t)(int32_t)R(EAX) * (int32_t)a;
                R(EAX) = (uint32_t)r;
                R(EDX) = (uint32_t)((uint64_t)r >> 32);
                multiply_flags(c, (uint32_t)r, r != (int32_t)r);
                break;
            }
            case 6: {
                uint64_t n = (uint64_t)R(EDX) << 32 | R(EAX);
                if (R(EDX) >= a) /* Also if a is 0. */
                    RAISE(0);
                R(EAX) = (uint32_t)(n / a);
                R(EDX) = (uint32_t)(n % a);
                break;
            }
            case 7: {
                int64_t n = (int64_t)((uint64_t)R(EDX) << 32 | R(EAX));
                int32_t d = (int32_t)a;
                if (!d || (n == INT64_MIN && d == -1) || n / d != (int32_t)(n / d))
                    RAISE(0);
                R(EAX) = (uint32_t)(n / d);
                R(EDX) = (uint32_t)(n % d);
                break;
            }
            }
            break;
        }
        case W(0xf7): {
            DECODE();
            uint16_t a = GET(16);
            switch (REG) {
            case 0: case 1: value = IMMEDIATE16(); logic16(c, a & (uint16_t)value); break;
            case 2: PUT(16, (uint16_t)~a); break;
            case 3: PUT(16, sub16(c, 0, a, 0)); break;
            case 4: {
                uint32_t r = (R(EAX) & 0xffff) * a;
                set16(c, EAX, (uint16_t)r);
                set16(c, EDX, (uint16_t)(r >> 16));
                multiply_flags(c, (uint32_t)(int16_t)r, r >> 16);
                break;
            }
            case 5: {
                int32_t r = (int16_t)R(EAX) * (int16_t)a;
                set16(c, EAX, (uint16_t)r);
                set16(c, EDX, (uint16_t)((uint32_t)r >> 16));
                multiply_flags(c, (uint32_t)(int16_t)r, r != (int16_t)r);
                break;
            }
            case 6: {
                uint32_t n = R(EDX) << 16 | (R(EAX) & 0xffff);
                if (!a || n / a > 0xffff)
                    RAISE(0);
                set16(c, EAX, (uint16_t)(n / a));
                set16(c, EDX, (uint16_t)(n % a));
                break;
            }
            case 7: {
                int64_t n = (int32_t)(R(EDX) << 16 | (R(EAX) & 0xffff)), d = (int16_t)a;
                if (!d || n / d != (int16_t)(n / d))
                    RAISE(0);
                set16(c, EAX, (uint16_t)(n / d));
                set16(c, EDX, (uint16_t)(n % d));
                break;
            }
            }
            break;
        }

        /* Ports */
#define IN(number, size) \
        (c->eip = (uint32_t)(begin - code), \
         value = c->on_in ? c->on_in(c, number, size, c->in_user) : 0xffffffff)
#define OUT(number, size, what) \
        do { c->eip = (uint32_t)(begin - code); if (c->on_out) c->on_out(c, number, size, what, c->out_user); } while (0)
        BOTH(0xe4): IN(*pc, 1); ++pc; set8(c, EAX, (uint8_t)value); break;
        case 0xe5: IN(*pc, 4); ++pc; R(EAX) = value; break;
        case W(0xe5): IN(*pc, 2); ++pc; set16(c, EAX, (uint16_t)value); break;
        BOTH(0xe6): OUT(*pc, 1, get8(c, EAX)); ++pc; break;
        case 0xe7: OUT(*pc, 4, R(EAX)); ++pc; break;
        case W(0xe7): OUT(*pc, 2, get16(c, EAX)); ++pc; break;
        BOTH(0xec):
            IN(get16(c, EDX), 1);
            set8(c, EAX, (uint8_t)value);
            break;
        case 0xed: IN(get16(c, EDX), 4); R(EAX) = value; break;
        case W(0xed): IN(get16(c, EDX), 2); set16(c, EAX, (uint16_t)value); break;
        BOTH(0xee): OUT(get16(c, EDX), 1, get8(c, EAX)); break;
        case 0xef: OUT(get16(c, EDX), 4, R(EAX)); break;
        case W(0xef): OUT(get16(c, EDX), 2, get16(c, EAX)); break;

        /* Strings */
        BOTH(0x6c): BOTH(0x6e): BOTH(0xa4): BOTH(0xa6): BOTH(0xaa): BOTH(0xac): BOTH(0xae):
            c->eip = (uint32_t)(begin - code);
            repeated = string(c, opcode, 1, repeat, segment, small) * (uint32_t)(pc - begin);
            if (repeat)
                goto block;
            break;
        case 0x6d: case 0x6f: case 0xa5: case 0xa7: case 0xab: case 0xad: case 0xaf:
        case W(0x6d): case W(0x6f): case W(0xa5): case W(0xa7): case W(0xab): case W(0xad): case W(0xaf):
            c->eip = (uint32_t)(begin - code);
            repeated = string(c, opcode, wide ? 2 : 4, repeat, segment, small) * (uint32_t)(pc - begin);
            if (repeat)
                goto block;
            break;

        /* Jumps. Not taken, they also end a block. */
#define JCC(n) \
        case n: \
            value = IMMEDIATE8(); \
            if (condition(c, n & 15)) \
                pc += (int32_t)value; \
            goto block; \
        case X(n + 0x10): \
            value = IMMEDIATE32(); \
            if (condition(c, n & 15)) \
                pc += (int32_t)value; \
            goto block;
        JCC(0x70) JCC(0x71) JCC(0x72) JCC(0x73) JCC(0x74) JCC(0x75) JCC(0x76) JCC(0x77)
        JCC(0x78) JCC(0x79) JCC(0x7a) JCC(0x7b) JCC(0x7c) JCC(0x7d) JCC(0x7e) JCC(0x7f)
        EACH(W(0x70)):
        EACH(W(0x78)):
            value = IMMEDIATE8();
            if (condition(c, opcode & 15))
                JUMP((EIP() + value) & 0xffff);
            goto block;
        EACH(W(X(0x80))):
        EACH(W(X(0x88))):
            value = IMMEDIATE16();
            if (condition(c, opcode & 15))
                JUMP((EIP() + value) & 0xffff);
            goto block;
        BOTH(0xe0):
        BOTH(0xe1):
        BOTH(0xe2):
        BOTH(0xe3): {
            value = IMMEDIATE8();
            uint32_t count = small ? get16(c, ECX) : R(ECX);
            bool taken = !count;
            if (opcode != 0xe3) {
                --count;
                if (small)
                    set16(c, ECX, (uint16_t)count);
                else
                    R(ECX) = count;
                taken = small ? count & 0xffff : count;
                if (opcode != 0xe2)
                    taken = taken && flag_z(c) == (opcode & 1);
            }
            if (taken && wide)
                JUMP((EIP() + value) & 0xffff);
            if (taken)
                pc += (int32_t)value;
            goto block;
        }
        case 0xeb: value = IMMEDIATE8(); pc += (int32_t)value; goto block;
        case 0xe9: value = IMMEDIATE32(); pc += (int32_t)value; goto block;
        case W(0xeb): value = IMMEDIATE8(); JUMP((EIP() + value) & 0xffff);
        case W(0xe9): value = IMMEDIATE16(); JUMP((EIP() + value) & 0xffff);
        case 0xe8: value = IMMEDIATE32(); push32(c, EIP()); pc += (int32_t)value; goto block;
        case W(0xe8): value = IMMEDIATE16(); push16(c, (uint16_t)EIP()); JUMP((EIP() + value) & 0xffff);
        case 0xc2: value = IMMEDIATE16(); address = pop32(c); move_stack(c, value); JUMP(address);
        case 0xc3: address = pop32(c); JUMP(address);
        case W(0xc2): value = IMMEDIATE16(); address = pop16(c); move_stack(c, value); JUMP(address);
        case W(0xc3): address = pop16(c); JUMP(address);
        BOTH(0x9a):
        BOTH(0xea):
            address = wide ? IMMEDIATE16() : IMMEDIATE32();
            value = IMMEDIATE16();
far_jump:
            if ((vector = check_code(c, (uint16_t)value, address, false)))
                goto interrupt;
            if (opcode == 0x9a || (opcode == 0xff && REG == 3)) {
                if (wide) {
                    push16(c, c->selector[CS]);
                    push16(c, (uint16_t)EIP());
                } else {
                    push32(c, c->selector[CS]);
                    push32(c, EIP());
                }
            }
            load_code(c, (uint16_t)value);
            code = c->memory + c->base[CS];
            JUMP(address);
        BOTH(0xca):
        BOTH(0xcb):
        BOTH(0xcf): {
            const uint32_t step = wide ? 2 : 4;
            uint32_t extra = opcode == 0xca ? fetch16(pc) : opcode == 0xcf ? step : 0;
            address = wide ? stack16(c, 0) : stack32(c, 0);
            value = stack16(c, step);
            const uint32_t flags = opcode != 0xcf ? 0 : wide ? stack16(c, 4) : stack32(c, 8);
            if ((vector = check_code(c, (uint16_t)value, address, true)))
                goto interrupt;
            move_stack(c, 2 * step + extra);
            if (opcode == 0xcf)
                restore_flags(c, wide ? (c->other_flags & 0xffff0000) | flags : flags);
            load_code(c, (uint16_t)value);
            code = c->memory + c->base[CS];
            JUMP(address);
        }
        BOTH(0xcc): RAISE(3);
        BOTH(0xcd): value = *pc++; RAISE(value);
        BOTH(0xce): if (flag_o(c)) RAISE(4); break;
        BOTH(0xf1): RAISE(1);

        BOTH(0xfe): {
            DECODE();
            uint8_t a = GET(8);
            if (REG == 0)
                PUT(8, inc8(c, a));
            else if (REG == 1)
                PUT(8, dec8(c, a));
            else
                RAISE(6);
            break;
        }
        case 0xff:
            DECODE();
            if (REG == 3 || REG == 5) {
                if (modrm >= 0xc0)
                    RAISE(6);
                value = read16(c, address + 4);
                address = read32(c, address);
                goto far_jump;
            }
            value = GET(32);
            switch (REG) {
            case 0: PUT(32, inc32(c, value)); break;
            case 1: PUT(32, dec32(c, value)); break;
            case 2: push32(c, EIP()); JUMP(value);
            case 4: JUMP(value);
            case 6: push32(c, value); break;
            default: RAISE(6);
            }
            break;
        case W(0xff):
            DECODE();
            if (REG == 3 || REG == 5) {
                if (modrm >= 0xc0)
                    RAISE(6);
                value = read16(c, address + 2);
                address = read16(c, address);
                goto far_jump;
            }
            value = GET(16);
            switch (REG) {
            case 0: PUT(16, inc16(c, (uint16_t)value)); break;
            case 1: PUT(16, dec16(c, (uint16_t)value)); break;
            case 2: push16(c, (uint16_t)EIP()); JUMP(value);
            case 4: JUMP(value);
            case 6: push16(c, (uint16_t)value); break;
            default: RAISE(6);
            }
            break;

        /* Moves */
        BOTH(0x80):
        BOTH(0x82): {
            DECODE();
            uint8_t r = alu8(c, REG, GET(8), *pc);
            ++pc;
            if (REG != 7)
                PUT(8, r);
            break;
        }
        case 0x81:
        case 0x83: {
            DECODE();
            value = opcode == 0x81 ? IMMEDIATE32() : IMMEDIATE8();
            uint32_t r = alu32(c, REG, GET(32), value);
            if (REG != 7)
                PUT(32, r);
            break;
        }
        case W(0x81):
        case W(0x83): {
            DECODE();
            value = opcode == 0x81 ? IMMEDIATE16() : IMMEDIATE8();
            uint16_t r = alu16(c, REG, GET(16), (uint16_t)value);
            if (REG != 7)
                PUT(16, r);
            break;
        }
        BOTH(0x84): DECODE(); logic8(c, GET(8) & get8(c, REG)); break;
        case 0x85: DECODE(); logic32(c, GET(32) & R(REG)); break;
        case W(0x85): DECODE(); logic16(c, GET(16) & get16(c, REG)); break;
        BOTH(0x86): DECODE(); value = GET(8); PUT(8, get8(c, REG)); set8(c, REG, (uint8_t)value); break;
        case 0x87: DECODE(); value = GET(32); PUT(32, R(REG)); R(REG) = value; break;
        case W(0x87): DECODE(); value = GET(16); PUT(16, get16(c, REG)); set16(c, REG, (uint16_t)value); break;
        BOTH(0x88): DECODE(); PUT(8, get8(c, REG)); break;
        case 0x89: DECODE(); PUT(32, R(REG)); break;
        case W(0x89): DECODE(); PUT(16, get16(c, REG)); break;
        BOTH(0x8a): DECODE(); set8(c, REG, GET(8)); break;
        case 0x8b: DECODE(); R(REG) = GET(32); break;
        case W(0x8b): DECODE(); set16(c, REG, GET(16)); break;
        case 0x8d:
        case W(0x8d):
            modrm = *pc++;
            if (modrm >= 0xc0)
                RAISE(6);
            address = effective(c, &pc, modrm, small, &where);
            if (wide)
                set16(c, REG, (uint16_t)address);
            else
                R(REG) = address;
            break;
        EACH(0x90): value = R(opcode & 7); R(opcode & 7) = R(EAX); R(EAX) = value; break;
        EACH(W(0x90)):
            value = R(opcode & 7);
            set16(c, opcode & 7, get16(c, EAX));
            set16(c, EAX, (uint16_t)value);
            break;
        case 0x98: R(EAX) = (uint32_t)(int16_t)R(EAX); break;
        case W(0x98): set16(c, EAX, (uint16_t)(int8_t)R(EAX)); break;
        case 0x99: R(EDX) = (uint32_t)((int32_t)R(EAX) >> 31); break;
        case W(0x99): set16(c, EDX, (uint16_t)((int16_t)R(EAX) >> 15)); break;
        BOTH(0x9b): break;
        BOTH(0x9e): set_status(c, (get_flags(c) & FLAG_O) | (R(EAX) >> 8 & 0xd5)); break;
        BOTH(0x9f): set8(c, 4, (uint8_t)get_flags(c)); break;
        BOTH(0xa0): address = IMMEDIATE_ADDRESS(); where = DS; set8(c, EAX, read8(c, address + SEGMENT())); break;
        case 0xa1: address = IMMEDIATE_ADDRESS(); where = DS; R(EAX) = read32(c, address + SEGMENT()); break;
        case W(0xa1): address = IMMEDIATE_ADDRESS(); where = DS; set16(c, EAX, read16(c, address + SEGMENT())); break;
        BOTH(0xa2): address = IMMEDIATE_ADDRESS(); where = DS; write8(c, address + SEGMENT(), get8(c, EAX)); break;
        case 0xa3: address = IMMEDIATE_ADDRESS(); where = DS; write32(c, address + SEGMENT(), R(EAX)); break;
        case W(0xa3): address = IMMEDIATE_ADDRESS(); where = DS; write16(c, address + SEGMENT(), get16(c, EAX)); break;
        BOTH(0xa8): logic8(c, get8(c, EAX) & *pc); ++pc; break;
        case 0xa9: value = IMMEDIATE32(); logic32(c, R(EAX) & value); break;
        case W(0xa9): value = IMMEDIATE16(); logic16(c, (uint16_t)(R(EAX) & value)); break;
        EACH(0xb0): EACH(W(0xb0)): set8(c, opcode & 7, *pc); ++pc; break;
        EACH(0xb8): R(opcode & 7) = IMMEDIATE32(); break;
        EACH(W(0xb8)): value = IMMEDIATE16(); set16(c, opcode & 7, (uint16_t)value); break;
        BOTH(0xc6): DECODE(); value = *pc++; PUT(8, (uint8_t)value); break;
        case 0xc7: DECODE(); value = IMMEDIATE32(); PUT(32, value); break;
        case W(0xc7): DECODE(); value = IMMEDIATE16(); PUT(16, (uint16_t)value); break;
        BOTH(0xd6): set8(c, EAX, flag_c(c) ? 0xff : 0); break;
        BOTH(0xd7):
            where = DS;
            address = R(EBX) + (R(EAX) & 0xff);
            set8(c, EAX, read8(c, (small ? address & 0xffff : address) + SEGMENT()));
            break;

        /* Shifts */
#define SHIFT(n, bits, count) \
        do { \
            DECODE(); \
            value = (count); \
            PUT(bits, shift##bits(c, REG, GET(bits), value)); \
        } while (0)
        BOTH(0xc0): SHIFT(0xc0, 8, *pc++); break;
        case 0xc1: SHIFT(0xc1, 32, *pc++); break;
        case W(0xc1): SHIFT(0xc1, 16, *pc++); break;
        BOTH(0xd0): SHIFT(0xd0, 8, 1); break;
        case 0xd1: SHIFT(0xd1, 32, 1); break;
        case W(0xd1): SHIFT(0xd1, 16, 1); break;
        BOTH(0xd2): SHIFT(0xd2, 8, get8(c, ECX)); break;
        case 0xd3: SHIFT(0xd3, 32, get8(c, ECX)); break;
        case W(0xd3): SHIFT(0xd3, 16, get8(c, ECX)); break;
        case X(0xa4): case X(0xa5): case X(0xac): case X(0xad):
        case W(X(0xa4)): case W(X(0xa5)): case W(X(0xac)): case W(X(0xad)):
            DECODE();
            value = opcode & 1 ? get8(c, ECX) : *pc++;
            if (wide)
                PUT(16, (uint16_t)double_shift(c, opcode < X(0xa8), 16, GET(16), get16(c, REG), value));
            else
                PUT(32, double_shift(c, opcode < X(0xa8), 32, GET(32), R(REG), value));
            break;

        /* FPU */
        EACH(0xd8):
        EACH(W(0xd8)):
            DECODE();
            if (modrm < 0xc0)
                fpu_memory(c, opcode, REG, address, wide);
            else if (!fpu_registers(c, opcode, modrm))
                RAISE(6);
            break;

        BOTH(0xd4):
            value = *pc++;
            if (!value)
                RAISE(0);
            adjust_decimal(c, opcode, value);
            break;
        BOTH(0xd5): adjust_decimal(c, opcode, *pc); ++pc; break;
        BOTH(0xf4): /* Waits for an interrupt. */
            if (privilege(c))
                RAISE(13);
            c->stop = true;
            goto block;
        BOTH(0xf5): set_co(c, !flag_c(c), flag_o(c)); break;
        BOTH(0xf8): set_co(c, 0, flag_o(c)); break;
        BOTH(0xf9): set_co(c, 1, flag_o(c)); break;
        BOTH(0xfa): c->other_flags &= ~0x200u; break;
        BOTH(0xfb): c->other_flags |= 0x200; goto block;
        BOTH(0xfc): c->other_flags &= ~(uint32_t)FLAG_D; break;
        BOTH(0xfd): c->other_flags |= FLAG_D; break;

        /* After 0F */
        BOTH(X(0x00)): { /* SLDT, STR, VERR and VERW */
            DECODE();
            if (!c->is_protected || REG > 5)
                RAISE(6);
            if (REG < 2) {
                if (modrm >= 0xc0 && !wide)
                    R(RM) = 0;
                else
                    PUT(16, 0);
                break;
            }
            if (REG < 4)
                RAISE(13);
            uint32_t rights, limit, flags = get_flags(c) & ~(uint32_t)FLAG_Z;
            if (describe(c, GET(16), &rights, &limit) &&
                (REG == 4 ? (rights & 0xa00) != 0x800 : (rights & 0xa00) == 0x200))
                flags |= FLAG_Z;
            set_status(c, flags);
            break;
        }
        BOTH(X(0x01)): /* SGDT, SIDT, LGDT, LIDT, SMSW, LMSW and INVLPG */
            DECODE();
            if (REG == 4) {
                if (modrm >= 0xc0 && !wide)
                    R(RM) = control0(c);
                else
                    PUT(16, (uint16_t)control0(c));
                break;
            }
            if (REG == 5 || (modrm >= 0xc0 && REG != 6))
                RAISE(6);
            if (REG < 2) {
                write16(c, address, REG ? 0x3ff : (uint16_t)c->gdt_limit);
                write32(c, address + 2, (REG ? 0 : c->gdt) & (wide ? 0xffffff : 0xffffffff));
                break;
            }
            if (privilege(c))
                RAISE(13);
            if (REG == 6 && !c->is_protected && GET(16) & 1)
                RAISE(6); /* The host has to change the mode. */
            break;
        BOTH(X(0x02)): /* LAR */
        BOTH(X(0x03)): { /* LSL */
            if (!c->is_protected)
                RAISE(6);
            DECODE();
            uint32_t rights, limit, flags = get_flags(c) & ~(uint32_t)FLAG_Z;
            if (describe(c, GET(16), &rights, &limit)) {
                value = opcode == X(0x02) ? rights : limit;
                if (wide)
                    set16(c, REG, (uint16_t)value);
                else
                    R(REG) = value;
                flags |= FLAG_Z;
            }
            set_status(c, flags);
            break;
        }
        BOTH(X(0x06)): /* CLTS */
        BOTH(X(0x08)):
        BOTH(X(0x09)): /* The caches. */
            if (privilege(c))
                RAISE(13);
            break;
        BOTH(X(0x20)):
        BOTH(X(0x21)):
        BOTH(X(0x22)):
        BOTH(X(0x23)): /* Control and debug registers */
            modrm = *pc++;
            if (privilege(c))
                RAISE(13);
            if (opcode == X(0x20))
                R(RM) = REG ? 0 : control0(c);
            else if (opcode == X(0x21))
                R(RM) = c->debug[REG];
            else if (opcode == X(0x23))
                c->debug[REG] = R(RM);
            else if (!REG && (R(RM) ^ control0(c)) & 0x80000001)
                RAISE(6); /* The host has to change the mode. */
            break;
        BOTH(X(0x31)): {
            const uint64_t now = c->cycles;
            R(EAX) = (uint32_t)now;
            R(EDX) = (uint32_t)(now >> 32);
            break;
        }
        EACH(X(0x40)):
        EACH(X(0x48)): DECODE(); value = GET(32); if (condition(c, opcode & 15)) R(REG) = value; break;
        EACH(W(X(0x40))):
        EACH(W(X(0x48))):
            DECODE();
            value = GET(16);
            if (condition(c, opcode & 15))
                set16(c, REG, (uint16_t)value);
            break;
        EACH(X(0x90)): EACH(X(0x98)): EACH(W(X(0x90))): EACH(W(X(0x98))):
            DECODE();
            PUT(8, condition(c, opcode & 15));
            break;
        BOTH(X(0xa2)): identify(c); break;
        case X(0xa3): case X(0xab): case X(0xb3): case X(0xbb): case X(0xba):
        case W(X(0xa3)): case W(X(0xab)): case W(X(0xb3)): case W(X(0xbb)): case W(X(0xba)): {
            DECODE();
            unsigned bits = wide ? 16 : 32, operation = opcode >> 3 & 3;
            if (opcode == X(0xba)) {
                if (REG < 4)
                    RAISE(6);
                operation = REG & 3;
                value = *pc++;
            } else {
                value = wide ? (uint32_t)(int16_t)R(REG) : R(REG);
                /* The bit may be outside of the operand. */
                if (modrm < 0xc0)
                    address += (uint32_t)((int32_t)value >> (wide ? 4 : 5)) * (bits / 8);
            }
            value &= bits - 1;
            uint32_t a = wide ? GET(16) : GET(32), bit = 1u << value;
            set_co(c, !!(a & bit), flag_o(c));
            if (!operation)
                break;
            a = operation == 1 ? a | bit : operation == 2 ? a & ~bit : a ^ bit;
            if (wide)
                PUT(16, (uint16_t)a);
            else
                PUT(32, a);
            break;
        }
        BOTH(X(0xb0)): {
            DECODE();
            uint8_t a = GET(8);
            sub8(c, get8(c, EAX), a, 0);
            if (flag_z(c))
                PUT(8, get8(c, REG));
            else
                set8(c, EAX, a);
            break;
        }
        case X(0xb1): {
            DECODE();
            uint32_t a = GET(32);
            sub32(c, R(EAX), a, 0);
            if (flag_z(c))
                PUT(32, R(REG));
            else
                R(EAX) = a;
            break;
        }
        case W(X(0xb1)): {
            DECODE();
            uint16_t a = GET(16);
            sub16(c, get16(c, EAX), a, 0);
            if (flag_z(c))
                PUT(16, get16(c, REG));
            else
                set16(c, EAX, a);
            break;
        }
        case X(0xb6): DECODE(); R(REG) = GET(8); break;
        case X(0xb7): DECODE(); R(REG) = GET(16); break;
        case X(0xbe): DECODE(); R(REG) = (uint32_t)(int8_t)GET(8); break;
        case X(0xbf): DECODE(); R(REG) = (uint32_t)(int16_t)GET(16); break;
        case W(X(0xb6)): DECODE(); set16(c, REG, GET(8)); break;
        case W(X(0xbe)): DECODE(); set16(c, REG, (uint16_t)(int8_t)GET(8)); break;
        case W(X(0xb7)): case W(X(0xbf)): DECODE(); set16(c, REG, GET(16)); break;
        BOTH(X(0xbc)): /* BSF */
        BOTH(X(0xbd)): /* BSR */
            DECODE();
            value = wide ? GET(16) : GET(32);
            logic32(c, value);
            if (!value)
                break;
            value = (uint32_t)(opcode == X(0xbc) ? __builtin_ctz(value) : 31 - __builtin_clz(value));
            if (wide)
                set16(c, REG, (uint16_t)value);
            else
                R(REG) = value;
            break;
        BOTH(X(0xc0)): {
            DECODE();
            uint8_t a = GET(8), r = add8(c, a, get8(c, REG), 0);
            set8(c, REG, a);
            PUT(8, r);
            break;
        }
        case X(0xc1): {
            DECODE();
            uint32_t a = GET(32), r = add32(c, a, R(REG), 0);
            R(REG) = a;
            PUT(32, r);
            break;
        }
        case W(X(0xc1)): {
            DECODE();
            uint16_t a = GET(16), r = add16(c, a, get16(c, REG), 0);
            set16(c, REG, a);
            PUT(16, r);
            break;
        }
        EACH(X(0xc8)): EACH(W(X(0xc8))): R(opcode & 7) = __builtin_bswap32(R(opcode & 7)); break;

        default:
            RAISE(6);
        }
        continue;

block:
        /* Every instruction that may jump or let interrupts in comes here, with
           pc where it goes on. */
        c->cycles += (uint32_t)(begin - start + 5) / 3;
        value = (uint32_t)(begin - start) + repeated;
        repeated = 0;
        start = pc;
        c->eip = EIP();
        if (UNLIKELY(c->limited))
            c->stop |= c->cycles >= c->limit || c->base[CS] + c->eip == c->until;
        if (single || UNLIKELY(c->stop | (c->other_flags & FLAG_T)))
            return;
        if (c->on_block) {
            c->on_block(c, c->base[CS] + c->eip, value, c->block_user);
            if (UNLIKELY(c->stop))
                return;
        }
        continue;

interrupt:
        /* Software interrupts return to the next instruction, but errors to
           the one that failed. */
        if ((opcode < 0xcc || opcode > 0xce) && opcode != 0xf1)
            pc = begin;
        c->cycles += (uint32_t)(begin - start + 5) / 3;
        c->eip = EIP();
        c->interrupted = true;
        if (vector == 6 && pc == begin) {
            if (!c->on_invalid || !c->on_invalid(c, c->invalid_user)) {
                c->error = UC_ERR_INSN_INVALID;
                return;
            }
        } else if (c->on_interrupt) {
            c->on_interrupt(c, vector, c->interrupt_user);
        } else {
            c->error = UC_ERR_EXCEPTION;
            return;
        }
        if (single || c->stop || c->other_flags & FLAG_T)
            return;
        code = c->memory + c->base[CS];
        value = (uint32_t)(begin - start);
        start = pc = code + c->eip;
        if (c->on_block) {
            c->on_block(c, c->base[CS] + c->eip, value, c->block_user);
            if (UNLIKELY(c->stop))
                return;
        }
    }
}

/* The interface */

uc_err uc_open(uc_arch arch, uc_mode mode, uc_engine **uc)
{
    if (arch != UC_ARCH_X86 || (mode != UC_MODE_16 && mode != UC_MODE_32))
        return UC_ERR_ARG;
    Cpu *c = calloc(1, sizeof *c);
    if (!c)
        return UC_ERR_NOMEM;
    c->is_protected = mode == UC_MODE_32;
    c->small = !c->is_protected;
    c->stack_mask = c->small ? 0xffff : 0xffffffff;
    fpu_reset(c);
    set_flags(c, 0);
    *uc = c;
    return UC_ERR_OK;
}

uc_err uc_close(uc_engine *uc)
{
    if (uc) {
        free(uc->hooks);
        free(uc->own_memory);
    }
    free(uc);
    return UC_ERR_OK;
}

const char *uc_strerror(uc_err error)
{
    static const char *const names[] = {
        "OK", "Out of memory", "Invalid argument", "Invalid memory access", "Invalid instruction",
        "Unhandled CPU exception",
    };
    return (size_t)error < sizeof names / sizeof *names ? names[error] : "Unknown error";
}

uc_err uc_mem_map_ptr(uc_engine *uc, uint64_t address, uint64_t size, uint32_t permissions,
                      void *memory)
{
    (void)permissions;
    if (size < 4096 || address + size > UINT32_MAX)
        return UC_ERR_ARG;
    if (!address) {
        uc->memory = memory;
        uc->size = (uint32_t)size;
        uc->fetch_limit = uc->size - 16;
    } else {
        if (uc->more || address < uc->size)
            return UC_ERR_ARG;
        uc->more = memory;
        uc->more_begin = (uint32_t)address;
        uc->more_size = (uint32_t)size;
    }
    return UC_ERR_OK;
}

uc_err uc_mem_map(uc_engine *uc, uint64_t address, uint64_t size, uint32_t permissions)
{
    if (uc->own_memory)
        return UC_ERR_ARG;
    uint8_t *memory = calloc(1, size);
    if (!memory)
        return UC_ERR_NOMEM;
    const uc_err error = uc_mem_map_ptr(uc, address, size, permissions, memory);
    if (error)
        free(memory);
    else
        uc->own_memory = memory;
    return error;
}

uc_err uc_mmio_map(uc_engine *uc, uint64_t address, size_t size, uc_cb_mmio_read_t read,
                   void *read_user, uc_cb_mmio_write_t write, void *write_user)
{
    if (uc->graphics_size || uc->write_count || address < 8 || address + size > UINT32_MAX)
        return UC_ERR_ARG;
    uc->graphics = (uint32_t)address;
    uc->graphics_size = (uint32_t)size;
    uc->hole = uc->graphics - 7;
    uc->hole_size = uc->graphics_size + 7;
    uc->graphics_read = read;
    uc->graphics_read_user = read_user;
    uc->graphics_write = write;
    uc->graphics_write_user = write_user;
    return UC_ERR_OK;
}

uc_err uc_mem_read(uc_engine *uc, uint64_t address, void *bytes, size_t size)
{
    uint8_t *to = bytes;
    while (size) {
        uint32_t available = 1;
        const uint32_t offset = (uint32_t)address - uc->graphics;
        const uint8_t *from = find_memory(uc, (uint32_t)address, &available);
        if (address > UINT32_MAX || (!from && offset >= uc->graphics_size))
            return UC_ERR_MEMORY;
        const size_t count = available < size ? available : size;
        if (from)
            memcpy(to, from, count);
        else
            *to = (uint8_t)uc->graphics_read(uc, offset, 1, uc->graphics_read_user);
        to += count;
        address += count;
        size -= count;
    }
    return UC_ERR_OK;
}

uc_err uc_mem_write(uc_engine *uc, uint64_t address, const void *bytes, size_t size)
{
    const uint8_t *from = bytes;
    while (size) {
        uint32_t available = 1;
        const uint32_t offset = (uint32_t)address - uc->graphics;
        uint8_t *to = find_memory(uc, (uint32_t)address, &available);
        if (address > UINT32_MAX || (!to && offset >= uc->graphics_size))
            return UC_ERR_MEMORY;
        const size_t count = available < size ? available : size;
        if (to)
            memcpy(to, from, count);
        else
            uc->graphics_write(uc, offset, 1, *from, uc->graphics_write_user);
        from += count;
        address += count;
        size -= count;
    }
    return UC_ERR_OK;
}

uc_err uc_reg_read(uc_engine *uc, int reg, void *value)
{
    uint32_t wide;
    uint16_t narrow;
    if (reg >= UC_X86_REG_FP0 && reg <= UC_X86_REG_FP7) {
        store_extended(&uc->st[reg - UC_X86_REG_FP0], value);
        return UC_ERR_OK;
    }
    if (reg >= UC_X86_REG_AL && reg <= UC_X86_REG_BH) {
        *(uint8_t *)value = get8(uc, (unsigned)(reg - UC_X86_REG_AL));
        return UC_ERR_OK;
    }
    switch (reg) {
    case UC_X86_REG_EIP: wide = uc->eip; break;
    case UC_X86_REG_EFLAGS: wide = get_flags(uc); break;
    case UC_X86_REG_IP: narrow = (uint16_t)uc->eip; goto store_narrow;
    case UC_X86_REG_FLAGS: narrow = (uint16_t)get_flags(uc); goto store_narrow;
    case UC_X86_REG_FPCW: narrow = uc->control; goto store_narrow;
    case UC_X86_REG_FPSW: narrow = fpu_status(uc); goto store_narrow;
    case UC_X86_REG_FPTAG: narrow = fpu_tags(uc); goto store_narrow;
    default:
        if (reg >= UC_X86_REG_EAX && reg <= UC_X86_REG_EDI) {
            wide = uc->r[reg];
        } else if (reg >= UC_X86_REG_ES && reg <= UC_X86_REG_GS) {
            narrow = uc->selector[reg - UC_X86_REG_ES];
            goto store_narrow;
        } else if (reg >= UC_X86_REG_AX && reg <= UC_X86_REG_DI) {
            narrow = get16(uc, (unsigned)(reg - UC_X86_REG_AX));
            goto store_narrow;
        } else {
            return UC_ERR_ARG;
        }
    }
    memcpy(value, &wide, 4);
    return UC_ERR_OK;
store_narrow:
    memcpy(value, &narrow, 2);
    return UC_ERR_OK;
}

uc_err uc_reg_write(uc_engine *uc, int reg, const void *value)
{
    uint32_t wide = 0;
    uint16_t narrow = 0;
    if (reg >= UC_X86_REG_FP0 && reg <= UC_X86_REG_FP7) {
        load_extended(&uc->st[reg - UC_X86_REG_FP0], value);
        return UC_ERR_OK;
    }
    if (reg >= UC_X86_REG_AL && reg <= UC_X86_REG_BH) {
        set8(uc, (unsigned)(reg - UC_X86_REG_AL), *(const uint8_t *)value);
        return UC_ERR_OK;
    }
    if (reg == UC_X86_REG_GDTR || reg == UC_X86_REG_LDTR) {
        const uc_x86_mmr *table = value;
        *(reg == UC_X86_REG_GDTR ? &uc->gdt : &uc->ldt) = (uint32_t)table->base;
        *(reg == UC_X86_REG_GDTR ? &uc->gdt_limit : &uc->ldt_limit) = table->limit;
        return UC_ERR_OK;
    }
    if (reg <= UC_X86_REG_EDI || reg == UC_X86_REG_EIP || reg == UC_X86_REG_EFLAGS)
        memcpy(&wide, value, 4);
    else
        memcpy(&narrow, value, 2);
    switch (reg) {
    case UC_X86_REG_EIP: uc->eip = wide; break;
    case UC_X86_REG_EFLAGS: set_flags(uc, wide); break;
    case UC_X86_REG_IP: uc->eip = narrow; break;
    case UC_X86_REG_FLAGS: set_flags(uc, (uc->other_flags & 0xffff0000) | narrow); break;
    case UC_X86_REG_FPCW: uc->control = narrow; break;
    case UC_X86_REG_FPSW: set_fpu_status(uc, narrow); break;
    case UC_X86_REG_FPTAG: set_fpu_tags(uc, narrow); break;
    default:
        if (reg >= UC_X86_REG_EAX && reg <= UC_X86_REG_EDI) {
            uc->r[reg] = wide;
        } else if (reg >= UC_X86_REG_ES && reg <= UC_X86_REG_GS) {
            if (!load_by_host(uc, (unsigned)(reg - UC_X86_REG_ES), narrow))
                return UC_ERR_EXCEPTION;
        } else if (reg >= UC_X86_REG_AX && reg <= UC_X86_REG_DI) {
            set16(uc, (unsigned)(reg - UC_X86_REG_AX), narrow);
        } else {
            return UC_ERR_ARG;
        }
    }
    return UC_ERR_OK;
}

uc_err uc_reg_read_batch(uc_engine *uc, const int *registers, void **values, int count)
{
    uc_err error = UC_ERR_OK;
    for (int i = 0; i < count && !error; ++i)
        error = uc_reg_read(uc, registers[i], values[i]);
    return error;
}

uc_err uc_reg_write_batch(uc_engine *uc, const int *registers, void *const *values, int count)
{
    uc_err error = UC_ERR_OK;
    for (int i = 0; i < count && !error; ++i)
        error = uc_reg_write(uc, registers[i], values[i]);
    return error;
}

uc_err uc_context_save(uc_engine *uc, uc_context *state)
{
    memset(state, 0, sizeof *state);
    memcpy(state->r, uc->r, sizeof state->r);
    memcpy(state->base, uc->base, sizeof state->base);
    memcpy(state->debug, uc->debug, sizeof state->debug);
    memcpy(state->selector, uc->selector, sizeof state->selector);
    state->result = uc->result;
    state->carries = uc->carries;
    state->other_flags = uc->other_flags;
    state->stack_mask = uc->stack_mask;
    state->eip = uc->eip;
    state->gdt = uc->gdt;
    state->gdt_limit = uc->gdt_limit;
    state->ldt = uc->ldt;
    state->ldt_limit = uc->ldt_limit;
    for (int i = 0; i < 8; ++i) {
        state->real[i] = uc->st[i].value;
        state->integer[i] = uc->st[i].integer;
        state->exact[i] = uc->st[i].exact;
    }
    state->top = uc->top;
    state->empty = uc->empty;
    state->control = uc->control;
    state->status = uc->status;
    state->small = uc->small;
    return UC_ERR_OK;
}

uc_err uc_context_restore(uc_engine *uc, const uc_context *state)
{
    memcpy(uc->r, state->r, sizeof state->r);
    memcpy(uc->base, state->base, sizeof state->base);
    memcpy(uc->debug, state->debug, sizeof state->debug);
    memcpy(uc->selector, state->selector, sizeof state->selector);
    uc->result = state->result;
    uc->carries = state->carries;
    uc->other_flags = state->other_flags;
    uc->stack_mask = state->stack_mask;
    uc->eip = state->eip;
    uc->gdt = state->gdt;
    uc->gdt_limit = state->gdt_limit;
    uc->ldt = state->ldt;
    uc->ldt_limit = state->ldt_limit;
    for (int i = 0; i < 8; ++i) {
        uc->st[i].value = state->real[i];
        uc->st[i].integer = state->integer[i];
        uc->st[i].exact = state->exact[i];
    }
    uc->top = state->top & 7;
    uc->empty = state->empty;
    uc->control = state->control;
    uc->status = state->status;
    uc->small = state->small;
    return UC_ERR_OK;
}

uc_err uc_context_alloc(uc_engine *uc, uc_context **context)
{
    (void)uc;
    *context = calloc(1, sizeof **context);
    return *context ? UC_ERR_OK : UC_ERR_NOMEM;
}

void uc_context_free(uc_context *context)
{
    free(context);
}

/* Accesses from the first to the last address with a hook are slow. */
static void find_hole(Cpu *c)
{
    uint32_t begin = UINT32_MAX, end = 0;
    for (size_t i = 0; i < c->write_count; ++i) {
        begin = c->writes[i].begin < begin ? c->writes[i].begin : begin;
        end = c->writes[i].end > end ? c->writes[i].end : end;
    }
    /* For the longest access before it. */
    c->hole = !c->write_count ? 0 : begin > 7 ? begin - 7 : 0;
    c->hole_size = !c->write_count ? 0 : end - c->hole + 1;
}

uc_err uc_hook_add(uc_engine *uc, uc_hook *hook, int type, void *callback, void *user,
                   uint64_t begin, uint64_t end, ...)
{
    *hook = 0;
    switch (type) {
    case UC_HOOK_INTR:
        *(void **)&uc->on_interrupt = callback;
        uc->interrupt_user = user;
        return UC_ERR_OK;
    case UC_HOOK_INSN: {
        va_list arguments;
        va_start(arguments, end);
        int instruction = va_arg(arguments, int);
        va_end(arguments);
        if (instruction == UC_X86_INS_IN) {
            *(void **)&uc->on_in = callback;
            uc->in_user = user;
        } else {
            *(void **)&uc->on_out = callback;
            uc->out_user = user;
        }
        return UC_ERR_OK;
    }
    case UC_HOOK_INSN_INVALID:
        *(void **)&uc->on_invalid = callback;
        uc->invalid_user = user;
        return UC_ERR_OK;
    case UC_HOOK_BLOCK:
        *(void **)&uc->on_block = callback;
        uc->block_user = user;
        return UC_ERR_OK;
    case UC_HOOK_MEM_UNMAPPED:
        *(void **)&uc->on_unmapped = callback;
        uc->unmapped_user = user;
        return UC_ERR_OK;
    case UC_HOOK_MEM_WRITE: {
        if (begin > end || uc->graphics_size || uc->write_count == MAX_WRITE_HOOKS)
            return UC_ERR_ARG;
        WriteHook *added = &uc->writes[uc->write_count++];
        added->begin = (uint32_t)begin;
        added->end = (uint32_t)end;
        added->user = user;
        *(void **)&added->callback = callback;
        *hook = added->id = ++uc->last_hook;
        find_hole(uc);
        return UC_ERR_OK;
    }
    case UC_HOOK_CODE: {
        if (begin != end)
            return UC_ERR_ARG;
        CodeHook *hooks = realloc(uc->hooks, (uc->hook_count + 1) * sizeof *hooks);
        if (!hooks)
            return UC_ERR_NOMEM;
        uc->hooks = hooks;
        CodeHook *added = &hooks[uc->hook_count++];
        *hook = added->id = ++uc->last_hook;
        added->address = (uint32_t)begin;
        *(void **)&added->callback = callback;
        added->user = user;
        uc->filter[begin % FILTER_SIZE] = 1;
        return UC_ERR_OK;
    }
    }
    return UC_ERR_ARG;
}

uc_err uc_hook_del(uc_engine *uc, uc_hook hook)
{
    for (size_t i = 0; i < uc->write_count; ++i)
        if (uc->writes[i].id == hook) {
            uc->writes[i] = uc->writes[--uc->write_count];
            find_hole(uc);
            return UC_ERR_OK;
        }
    size_t kept = 0;
    memset(uc->filter, 0, sizeof uc->filter);
    for (size_t i = 0; i < uc->hook_count; ++i)
        if (uc->hooks[i].id != hook) {
            uc->filter[uc->hooks[i].address % FILTER_SIZE] = 1;
            uc->hooks[kept++] = uc->hooks[i];
        }
    const bool found = kept != uc->hook_count;
    uc->hook_count = kept;
    return found ? UC_ERR_OK : UC_ERR_ARG;
}

uc_err uc_emu_start(uc_engine *uc, uint64_t begin, uint64_t until, uint64_t timeout, size_t count)
{
    (void)timeout;
    uc->eip = uc->is_protected ? (uint32_t)begin : (uint16_t)(begin - uc->base[CS]);
    uc->stop = false;
    uc->error = UC_ERR_OK;
    uc->limited = count;
    uc->limit = uc->cycles + count;
    uc->until = (uint32_t)until;
    while (!uc->stop && !uc->error) {
        const bool step = uc->other_flags & FLAG_T;
        uc->interrupted = false;
        execute(uc, step);
        if (step && !uc->interrupted && !uc->error) {
            if (uc->on_interrupt)
                uc->on_interrupt(uc, 1, uc->interrupt_user);
            else
                uc->error = UC_ERR_EXCEPTION;
        }
    }
    return uc->error;
}

uc_err uc_emu_stop(uc_engine *uc)
{
    uc->stop = true;
    return UC_ERR_OK;
}
