/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "hires.h"
#include "signature.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* The renderer sends each 3D primitive to the graphics driver, which fills
   it into a 320x200 draw buffer. Hooks capture the camera-space vertices of
   each primitive and draw it again, in floating point, into a scaled copy of
   the draw buffer. A write hook on each draw buffer records every pixel the
   game changes. Changes made by a primitive that was drawn here are dropped;
   all others are copied into the scaled image with nearest-neighbor
   scaling. */

enum {
    WIDTH = 320,
    HEIGHT = 200,
    PIXELS = WIDTH * HEIGHT,
    MAX_VERTICES = 32,
    MAX_SURFACES = 4,
    MAX_HOOKS = 40
};

/* Offsets in the renderer's data segment. Several of them also appear in
   the signatures below. */
enum {
    SPANS = 0x1952,
    TERRAIN_COUNT = 0x1968,
    TERRAIN_LIST = 0x196a,
    CLIP = 0x41c0,
    CENTER = 0x41c8,
    FLAT_COLOR = 0x41e8,
    LINE_COLOR = 0x41ea,
    SHADES = 0x4250,
    VERTICES = 0x4450,
    BLACK = 0x806c,
    CAMERA = 0x8084,
    MATRIX = 0x80c0
};

typedef enum {
    POLY_UNCLIPPED,
    POLY_CLIPPED,
    LINE_A,
    LINE_B,
    FLAT_THUNK,
    GOURAUD_THUNK,
    LINE_THUNK,
    TERRAIN_THUNK,
    SKY_ENTRY,
    SKY_POINT,
    SKY_POINT_DONE,
    SKY_BAND,
    SKY_BAND_LINE,
    RET_FLAT_FIRST,
    RET_FLAT_LAST = RET_FLAT_FIRST + 4,
    RET_GOURAUD_FIRST,
    RET_GOURAUD_LAST = RET_GOURAUD_FIRST + 2,
    RET_LINE,
    RET_TERRAIN,
    RET_SKY_FIRST,
    RET_SKY_LAST = RET_SKY_FIRST + 3,
    RET_DISC,
    RET_SUN,
    SITE_COUNT
} SiteId;

typedef struct {
    Signature signature;
    /* Offset of the hooked instruction from the start of the signature. */
    int delta;
    /* Return sites: the thunk called by the far call that starts the
       signature. */
    int thunk;
} Site;

#define CALL_FAR 0x9a, ANY, ANY, ANY, ANY
#define ENTRY(...) { SIGNATURE(__VA_ARGS__), 0, -1 }
#define RETURN(thunk, ...) { SIGNATURE(CALL_FAR, __VA_ARGS__), 5, thunk }

/* The offsets in the comments are in the original release, where the
   renderer's code segment is 1f59h and the driver thunks are in segment
   1000h. */
static const Site sites[SITE_COUNT] = {
    /* 1f59:4794 and 42ce: polygon setup, ES:SI points to the vertex count
       and the vertex offsets. */
    [POLY_UNCLIPPED] = ENTRY(0x26, 0xad, 0x8b, 0xc8, 0xc1, 0xe0, 0x02, 0x8b, 0xe8, 0xbf, 0x50,
                             0x42, 0x26, 0xad, 0x8b, 0xd8),
    [POLY_CLIPPED] = ENTRY(0x2e, 0xc7, 0x06, 0xee, 0x03, 0x43, 0x46, 0x89, 0x36, 0xf2, 0x41,
                           0xc6, 0x06, 0x2c, 0x81, 0xff),
    /* 1f59:3994 and 3943: line setup, AX and BX are vertex offsets. */
    [LINE_A] = ENTRY(0x8b, 0xf8, 0x8b, 0x8d, 0x56, 0x44, 0x8b, 0x95, 0x58, 0x44, 0x8b, 0x87,
                     0x56, 0x44, 0x8b, 0x9f),
    [LINE_B] = ENTRY(0x8b, 0xf8, 0x8a, 0x85, 0x5a, 0x44, 0x84, 0xc0, 0x74, 0x23, 0x84, 0x87,
                     0x5a, 0x44, 0x75, 0x31),
    /* 1000:f365, e930, f327, and f3be: the flat, Gouraud, line, and terrain
       fill thunks. */
    [FLAT_THUNK] = ENTRY(0x56, 0x8b, 0x36, 0x52, 0x19, 0x80, 0x3e, 0x6c, 0x80, 0x00, 0x75,
                         0x13, 0x8b, 0x0e, 0xe8, 0x41),
    [GOURAUD_THUNK] = ENTRY(0x1e, 0xbd, ANY, ANY, 0x8e, 0xdd, 0x8e, 0x06, 0x18, 0x92, 0x83,
                            0xc6, 0x04, 0x83, 0xc3, 0x0a),
    [LINE_THUNK] = ENTRY(0x80, 0x3e, 0x6c, 0x80, 0x00, 0x75, 0x12, 0x8b, 0x3e, 0xea, 0x41,
                         0x1e, 0x06, 0xbd, ANY, ANY),
    [TERRAIN_THUNK] = ENTRY(0xbd, ANY, ANY, 0x8e, 0xdd, 0xff, 0x16, 0x95, 0x91, 0xcb, 0x1e,
                            0xbd, ANY, ANY, 0x8e, 0xdd),
    /* 1f59:0a05: sky bands. 0be3 rotates a band point, 0c28 returns whether
       it is in front of the camera, and 0c2c fills one band. 0b36 is the
       return address of the call that passes a new band line. */
    [SKY_ENTRY] = ENTRY(0x1e, 0xbd, ANY, ANY, 0x8e, 0xdd, 0x32, 0xc9, 0xa1, 0xc2, 0x80, 0x85,
                        0xc0, 0x79, 0x02, 0xf7),
    [SKY_POINT] = ENTRY(0xbe, 0xc0, 0x80, 0xe8, ANY, ANY, 0x81, 0xff, 0x00, 0x01, 0x7c, 0x3b,
                        0x8a, 0xc6, 0x98, 0x92),
    [SKY_POINT_DONE] = ENTRY(0x5d, 0xc3, 0xf9, 0xc3, 0xb8, 0xef, 0x00, 0x2b, 0x06, 0xb8, 0x41,
                             0x3d, 0xef, 0x00, 0x75, 0x0e),
    [SKY_BAND] = ENTRY(0xb8, 0xef, 0x00, 0x2b, 0x06, 0xb8, 0x41, 0x3d, 0xef, 0x00, 0x75, 0x0e,
                       0xff, 0x0e, 0xc6, 0x41),
    [SKY_BAND_LINE] = { SIGNATURE(0xe8, ANY, ANY, 0xa1, 0x5c, 0x74, 0xa3, 0x50, 0x74, 0xa1,
                                  0x5e, 0x74, 0xa3, 0x52, 0x74, 0xa1), 3, -1 },
    /* Return sites of the fill thunk calls. */
    [RET_FLAT_FIRST] = RETURN(FLAT_THUNK, 0x26, 0xad, 0xff, 0xe0, 0xff, 0x16, 0x80, 0x80, 0x26,
                              0xad, 0x8b),
    [RET_FLAT_FIRST + 1] = RETURN(FLAT_THUNK, 0x26, 0xad, 0x25, 0x0f, 0x00, 0xd1, 0xe0, 0x03,
                                  0xf0, 0x26, 0xad, 0xff, 0xe0, 0x80, 0x3e, 0x6b, 0x80, 0x00,
                                  0x75, 0x24),
    [RET_FLAT_FIRST + 2] = RETURN(FLAT_THUNK, 0xeb, 0xc8, 0x89, 0x36, 0xf2, 0x41, 0xc6, 0x06,
                                  0x2d, 0x81, 0xff),
    [RET_FLAT_FIRST + 3] = RETURN(FLAT_THUNK, 0x26, 0xad, 0x25, 0x0f, 0x00, 0xd1, 0xe0, 0x03,
                                  0xf0, 0x26, 0xad, 0xff, 0xe0, 0x80, 0x3e, 0x6b, 0x80, 0x00,
                                  0x75, 0x2b),
    [RET_FLAT_FIRST + 4] = RETURN(FLAT_THUNK, 0xeb, 0xc1, 0x89, 0x36, 0xf2, 0x41, 0xc6, 0x06,
                                  0x2d, 0x81, 0xff),
    [RET_GOURAUD_FIRST] = RETURN(GOURAUD_THUNK, 0x07, 0x5e, 0x8f, 0x06, 0x52, 0x19, 0x26, 0xad,
                                 0xff, 0xe0, 0x80),
    [RET_GOURAUD_FIRST + 1] = RETURN(GOURAUD_THUNK, 0x07, 0x5e, 0x8f, 0x06, 0x52, 0x19, 0x26,
                                     0xad, 0xff, 0xe0, 0xe8),
    [RET_GOURAUD_FIRST + 2] = RETURN(GOURAUD_THUNK, 0x5e, 0x8f, 0x06, 0x52, 0x19, 0x26, 0xad,
                                     0xff, 0xe0, 0x26, 0xad),
    [RET_LINE] = RETURN(LINE_THUNK, 0x5e, 0xc3, 0x8b, 0xe8, 0x8b, 0xfa, 0x8b, 0x36, 0xc0, 0x41,
                        0x3b),
    [RET_TERRAIN] = RETURN(TERRAIN_THUNK, 0x1f, 0xcb, 0x83, 0xc4, 0x02, 0x1f, 0xcb, 0x89, 0x36,
                           0xf2, 0x41),
    [RET_SKY_FIRST] = RETURN(FLAT_THUNK, 0xc3, 0xa1, 0x64, 0x74, 0xab, 0xa1, 0x52, 0x74, 0x48,
                             0xab, 0x33),
    [RET_SKY_FIRST + 1] = RETURN(FLAT_THUNK, 0xc3, 0x83, 0x3e, 0xc8, 0x80, 0x00, 0x78, 0x77,
                                 0xa1, 0x52, 0x74),
    [RET_SKY_FIRST + 2] = RETURN(FLAT_THUNK, 0xc3, 0xa1, 0x5e, 0x74, 0xab, 0xa1, 0x58, 0x74,
                                 0x48, 0xab, 0x33),
    [RET_SKY_FIRST + 3] = RETURN(FLAT_THUNK, 0xc3, 0xa1, 0x78, 0x80, 0x8b, 0x1e, 0x7a, 0x80,
                                 0x8b, 0x0e, 0x7c),
    /* Opcode 28 discs and the sun pass a span table to the flat thunk. */
    [RET_DISC] = RETURN(FLAT_THUNK, 0x26, 0xad, 0xff, 0xe0, 0x83, 0xc6, 0x06, 0x26, 0xad, 0xff,
                        0xe0),
    [RET_SUN] = RETURN(FLAT_THUNK, 0xc3, 0x1e, 0xbf, ANY, ANY, 0x8e, 0xdf, 0xa3, 0x72, 0x80,
                       0x89),
};

typedef struct {
    double x, y, z;
} Vertex;

typedef struct {
    int count;
    bool valid;
    Vertex v[MAX_VERTICES];
} Primitive;

typedef struct {
    double x, y, shade;
} Point;

/* A sky band edge: a line n·p = t in screen space, or the start or end edge
   of the view. */
typedef struct {
    enum { EDGE_LINE, EDGE_START, EDGE_END } kind;
    double t;
} Edge;

typedef struct {
    uint16_t segment;
    bool stale;
    uc_hook hook;
    uint32_t dirty_first, dirty_last;
    uint8_t shadow[PIXELS], dirty[PIXELS];
    uint8_t *image;
} Surface;

struct Hires {
    uc_engine *cpu;
    int scale;
    uint32_t sites[SITE_COUNT];
    uint16_t data, graphics, draw_buffer, front_buffer;
    Surface surfaces[MAX_SURFACES];
    bool absorb;
    Primitive polygon, line;
    struct {
        bool point_valid;
        double point_t, nx, ny;
        Edge previous, a, b;
    } sky;
    uc_hook hooks[MAX_HOOKS];
    int hook_count;
    /* The state a side pass changes, saved by hires_pass_begin. */
    struct {
        Surface *surface;
        int left, width;
        Surface saved;
        uint8_t *image;
        bool absorb;
        Primitive polygon, line;
    } pass;
};

static uint16_t read16(uc_engine *cpu, uint32_t address)
{
    uint8_t bytes[2] = {0};
    uc_mem_read(cpu, address, bytes, sizeof(bytes));
    return (uint16_t)(bytes[0] | bytes[1] << 8);
}

static int16_t data16(const Hires *h, uint16_t offset)
{
    return (int16_t)read16(h->cpu, (uint32_t)h->data * 16 + offset);
}

static uint8_t data8(const Hires *h, uint16_t offset)
{
    uint8_t value = 0;
    uc_mem_read(h->cpu, (uint32_t)h->data * 16 + offset, &value, 1);
    return value;
}

static uint16_t reg16(uc_engine *cpu, int reg)
{
    uint16_t value = 0;
    uc_reg_read(cpu, reg, &value);
    return value;
}

/* Linear return address of a far call, at the callee's first instruction. */
static uint32_t far_return(uc_engine *cpu)
{
    uint32_t stack = (uint32_t)reg16(cpu, UC_X86_REG_SS) * 16;
    uint16_t sp = reg16(cpu, UC_X86_REG_SP);
    return (uint32_t)read16(cpu, stack + (uint16_t)(sp + 2)) * 16 + read16(cpu, stack + sp);
}

static bool returns_to(const Hires *h, uint32_t address, SiteId first, SiteId last)
{
    for (int site = first; site <= (int)last; ++site) {
        if (h->sites[site] == address)
            return true;
    }
    return false;
}

static void scale_pixel(const Hires *h, Surface *s, size_t pixel, uint8_t color)
{
    size_t k = (size_t)h->scale, pitch = WIDTH * k;
    uint8_t *block = s->image + pixel / WIDTH * k * pitch + pixel % WIDTH * k;
    for (size_t row = 0; row < k; ++row)
        memset(block + row * pitch, color, k);
}

static void copy_pixel(const Hires *h, Surface *to, const Surface *from, size_t pixel)
{
    size_t k = (size_t)h->scale, pitch = WIDTH * k;
    size_t offset = pixel / WIDTH * k * pitch + pixel % WIDTH * k;
    for (size_t row = 0; row < k; ++row)
        memcpy(to->image + offset + row * pitch, from->image + offset + row * pitch, k);
}

static void on_write(uc_engine *cpu, uc_mem_type type, uint64_t address, int size,
                     int64_t value, void *user)
{
    (void)cpu;
    (void)type;
    (void)value;
    Surface *s = user;
    uint64_t base = (uint64_t)s->segment * 16;
    for (int byte = 0; byte < size; ++byte) {
        if (address + byte < base || address + byte >= base + PIXELS)
            continue;
        uint32_t pixel = (uint32_t)(address + byte - base);
        s->dirty[pixel] = 1;
        if (pixel < s->dirty_first)
            s->dirty_first = pixel;
        if (pixel > s->dirty_last)
            s->dirty_last = pixel;
    }
}

static void clear_dirty(Surface *s)
{
    memset(s->dirty, 0, sizeof(s->dirty));
    s->dirty_first = PIXELS;
    s->dirty_last = 0;
}

static Surface *find_surface(Hires *h, uint16_t segment)
{
    for (int index = 0; index < MAX_SURFACES; ++index) {
        if (h->surfaces[index].image && h->surfaces[index].segment == segment)
            return &h->surfaces[index];
    }
    return NULL;
}

/* The surface of the current draw buffer. */
static Surface *surface(Hires *h)
{
    uint16_t segment = read16(h->cpu, (uint32_t)h->graphics * 16 + h->draw_buffer);
    Surface *s = find_surface(h, segment);
    if (s)
        return s;
    s = &h->surfaces[0];
    for (int index = 0; index < MAX_SURFACES; ++index) {
        if (!h->surfaces[index].image) {
            s = &h->surfaces[index];
            break;
        }
    }
    if (s->image) {
        uc_hook_del(h->cpu, s->hook);
    } else {
        s->image = malloc((size_t)PIXELS * h->scale * h->scale);
        if (!s->image)
            return NULL;
    }
    s->segment = segment;
    s->stale = true;
    clear_dirty(s);
    uint64_t base = (uint64_t)segment * 16;
    if (uc_hook_add(h->cpu, &s->hook, UC_HOOK_MEM_WRITE, on_write, s, base,
                    base + PIXELS - 1) != UC_ERR_OK) {
        free(s->image);
        s->image = NULL;
        return NULL;
    }
    return s;
}

/* Brings the surface up to date with the pixels the game wrote since the
   last sync. With absorb set they belong to a primitive that was already
   drawn here, so only the shadow copy takes them. */
static Surface *sync(Hires *h)
{
    Surface *s = surface(h);
    if (!s)
        return NULL;
    uint32_t base = (uint32_t)s->segment * 16;
    if (s->stale) {
        uc_mem_read(h->cpu, base, s->shadow, PIXELS);
        for (size_t pixel = 0; pixel < PIXELS; ++pixel)
            scale_pixel(h, s, pixel, s->shadow[pixel]);
        s->stale = false;
        clear_dirty(s);
    } else if (s->dirty_first <= s->dirty_last) {
        uint32_t first = s->dirty_first, count = s->dirty_last - first + 1;
        uint8_t now[PIXELS];
        uc_mem_read(h->cpu, base + first, now, count);
        for (uint32_t index = 0; index < count; ++index) {
            uint32_t pixel = first + index;
            if (!s->dirty[pixel])
                continue;
            if (!h->absorb)
                scale_pixel(h, s, pixel, now[index]);
            s->shadow[pixel] = now[index];
            s->dirty[pixel] = 0;
        }
        s->dirty_first = PIXELS;
        s->dirty_last = 0;
    }
    h->absorb = false;
    return s;
}

static void clip_rect(const Hires *h, double *x0, double *x1, double *y0, double *y1)
{
    *x0 = data16(h, CLIP) * h->scale;
    *x1 = (data16(h, CLIP + 2) + 1) * h->scale;
    if (h->pass.surface) {
        *x0 = fmax(*x0, h->pass.left * h->scale);
        *x1 = fmin(*x1, (h->pass.left + h->pass.width) * h->scale);
    }
    *y0 = data16(h, CLIP + 4) * h->scale;
    *y1 = (data16(h, CLIP + 6) + 1) * h->scale;
}

/* Clips a camera-space polygon to z >= 1 and projects it with the game's
   formula, sx = 256x/z + cx and sy = 256y/z + cy, into scaled pixels. */
static int project(const Hires *h, const Vertex *in, const double *shade, int count, Point *out)
{
    const double near = 1.0;
    double cx = data16(h, CENTER), cy = data16(h, CENTER + 2), k = h->scale;
    int n = 0;
    for (int index = 0; index < count; ++index) {
        const Vertex *a = &in[index], *b = &in[(index + 1) % count];
        double sa = shade ? shade[index] : 0, sb = shade ? shade[(index + 1) % count] : 0;
        bool a_in = a->z >= near, b_in = b->z >= near;
        if (a_in)
            out[n++] = (Point){ (a->x * 256 / a->z + cx) * k, (a->y * 256 / a->z + cy) * k, sa };
        if (a_in != b_in) {
            double t = (near - a->z) / (b->z - a->z);
            double x = a->x + t * (b->x - a->x), y = a->y + t * (b->y - a->y);
            out[n++] = (Point){ (x * 256 / near + cx) * k, (y * 256 / near + cy) * k,
                                sa + t * (sb - sa) };
        }
    }
    return n;
}

/* Fills a convex polygon at pixel centers. With gouraud set, the shade
   holds 8.8 fixed-point colors. */
static void fill(const Hires *h, Surface *s, const Point *p, int n, int color, bool gouraud)
{
    if (n < 3)
        return;
    double x0, x1, y0, y1;
    clip_rect(h, &x0, &x1, &y0, &y1);
    double top = p[0].y, bottom = p[0].y;
    for (int index = 1; index < n; ++index) {
        top = fmin(top, p[index].y);
        bottom = fmax(bottom, p[index].y);
    }
    int first = (int)fmax(ceil(top - 0.5), y0), last = (int)fmin(ceil(bottom - 0.5), y1);
    size_t pitch = (size_t)WIDTH * h->scale;
    for (int y = first; y < last; ++y) {
        double center = y + 0.5, xs[2] = { INFINITY, -INFINITY }, shades[2] = { 0, 0 };
        for (int index = 0; index < n; ++index) {
            const Point *a = &p[index], *b = &p[(index + 1) % n];
            if ((a->y <= center) == (b->y <= center))
                continue;
            double t = (center - a->y) / (b->y - a->y);
            double x = a->x + t * (b->x - a->x), shade = a->shade + t * (b->shade - a->shade);
            if (x < xs[0]) {
                xs[0] = x;
                shades[0] = shade;
            }
            if (x > xs[1]) {
                xs[1] = x;
                shades[1] = shade;
            }
        }
        if (xs[0] > xs[1])
            continue;
        int left = (int)fmax(ceil(xs[0] - 0.5), x0), right = (int)fmin(ceil(xs[1] - 0.5), x1);
        uint8_t *row = s->image + (size_t)y * pitch;
        for (int x = left; x < right; ++x) {
            int c = color;
            if (gouraud) {
                double t = xs[1] > xs[0] ? (x + 0.5 - xs[0]) / (xs[1] - xs[0]) : 0;
                c = (int)((shades[0] + t * (shades[1] - shades[0])) / 256);
            }
            row[x] = (uint8_t)c;
        }
    }
}

/* Draws a line about half a low-resolution pixel wide. */
static void draw_line(const Hires *h, Surface *s, Point a, Point b, int color)
{
    double x0, x1, y0, y1;
    clip_rect(h, &x0, &x1, &y0, &y1);
    double dx = b.x - a.x, dy = b.y - a.y;
    int steps = (int)ceil(fmax(fabs(dx), fabs(dy))) + 1;
    int width = h->scale > 1 ? h->scale / 2 : 1;
    size_t pitch = (size_t)WIDTH * h->scale;
    for (int step = 0; step <= steps; ++step) {
        double t = (double)step / steps;
        int cx = (int)floor(a.x + t * dx) - width / 2, cy = (int)floor(a.y + t * dy) - width / 2;
        for (int y = cy; y < cy + width; ++y) {
            for (int x = cx; x < cx + width; ++x) {
                if (x >= x0 && x < x1 && y >= y0 && y < y1)
                    s->image[(size_t)y * pitch + x] = (uint8_t)color;
            }
        }
    }
}

static int fill_color(const Hires *h, uint16_t offset)
{
    return data8(h, BLACK) ? 0 : data8(h, offset);
}

/* Model vertex records at VERTICES: 16-bit x, y, z relative to the camera
   translation, then the projected sx and sy. */
static void read_vertex(const Hires *h, uint16_t offset, Vertex *v)
{
    v->x = (int16_t)(data16(h, VERTICES + offset) + data16(h, CAMERA));
    v->y = (int16_t)(data16(h, VERTICES + offset + 2) + data16(h, CAMERA + 2));
    v->z = (int16_t)(data16(h, VERTICES + offset + 4) + data16(h, CAMERA + 4));
}

static void on_polygon_setup(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)address;
    (void)size;
    Hires *h = user;
    uint32_t list = (uint32_t)reg16(cpu, UC_X86_REG_ES) * 16;
    uint16_t si = reg16(cpu, UC_X86_REG_SI);
    int count = read16(cpu, list + si);
    h->polygon.valid = count >= 3 && count <= MAX_VERTICES;
    h->polygon.count = count;
    for (int index = 0; h->polygon.valid && index < count; ++index)
        read_vertex(h, read16(cpu, list + (uint16_t)(si + 2 + 2 * index)), &h->polygon.v[index]);
}

static void on_line_setup(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)address;
    (void)size;
    Hires *h = user;
    h->line.count = 2;
    h->line.valid = true;
    read_vertex(h, reg16(cpu, UC_X86_REG_AX), &h->line.v[0]);
    read_vertex(h, reg16(cpu, UC_X86_REG_BX), &h->line.v[1]);
}

static void on_sky_entry(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)cpu;
    (void)address;
    (void)size;
    Hires *h = user;
    h->sky.previous = (Edge){ EDGE_START, 0 };
    h->sky.nx = data16(h, MATRIX + 2);
    h->sky.ny = data16(h, MATRIX + 8);
}

/* AX, BX, CX hold a band point in world space. Rotate it by the camera
   matrix and keep its projection along the horizon normal. */
static void on_sky_point(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)address;
    (void)size;
    Hires *h = user;
    double r[3] = { (int16_t)reg16(cpu, UC_X86_REG_AX), (int16_t)reg16(cpu, UC_X86_REG_BX),
                    (int16_t)reg16(cpu, UC_X86_REG_CX) };
    double c[3];
    for (int row = 0; row < 3; ++row) {
        c[row] = 0;
        for (int col = 0; col < 3; ++col)
            c[row] += data16(h, MATRIX + 2 * (3 * row + col)) * r[col];
    }
    double sx = c[0] * 256 / c[2] + data16(h, CENTER);
    double sy = c[1] * 256 / c[2] + data16(h, CENTER + 2);
    h->sky.point_t = h->sky.nx * sx + h->sky.ny * sy;
}

static void on_sky_point_done(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)address;
    (void)size;
    Hires *h = user;
    uint32_t flags = 0;
    uc_reg_read(cpu, UC_X86_REG_EFLAGS, &flags);
    h->sky.point_valid = !(flags & 1);
}

static void on_sky_band(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)address;
    (void)size;
    Hires *h = user;
    uint32_t stack = (uint32_t)reg16(cpu, UC_X86_REG_SS) * 16;
    uint32_t ret = (uint32_t)reg16(cpu, UC_X86_REG_CS) * 16 +
                   read16(cpu, stack + reg16(cpu, UC_X86_REG_SP));
    Edge edge = { EDGE_END, 0 };
    if (ret == h->sites[SKY_BAND_LINE] && h->sky.point_valid)
        edge = (Edge){ EDGE_LINE, h->sky.point_t };
    h->sky.a = h->sky.previous;
    h->sky.b = edge;
    h->sky.previous = edge;
}

static void fill_sky_band(const Hires *h, Surface *s, int color)
{
    double ta = h->sky.a.kind == EDGE_LINE ? h->sky.a.t : -INFINITY;
    double tb = h->sky.b.kind == EDGE_LINE ? h->sky.b.t : INFINITY;
    if (ta > tb) {
        double t = ta;
        ta = tb;
        tb = t;
    }
    double x0, x1, y0, y1, k = h->scale;
    clip_rect(h, &x0, &x1, &y0, &y1);
    /* The sky routine extends the bottom clip row by one while it runs. */
    y1 -= k;
    /* Solve ta <= slope * (x + 0.5) + py < tb for each row. */
    double slope = h->sky.nx / k;
    size_t pitch = (size_t)WIDTH * h->scale;
    for (int y = (int)y0; y < (int)y1; ++y) {
        double py = h->sky.ny * (y + 0.5) / k;
        double left = x0, right = x1;
        if (slope > 0) {
            left = fmax(left, ceil((ta - py) / slope - 0.5));
            right = fmin(right, ceil((tb - py) / slope - 0.5));
        } else if (slope < 0) {
            left = fmax(left, floor((tb - py) / slope - 0.5) + 1);
            right = fmin(right, floor((ta - py) / slope - 0.5) + 1);
        } else if (py < ta || py >= tb) {
            continue;
        }
        if (left < right)
            memset(s->image + (size_t)y * pitch + (int)left, color, (size_t)(right - left));
    }
}

/* The span table at SPANS holds xmin, xmax, ymin, ymax, and a zero word,
   then an inclusive (left, right) pair per row. Smooth it into a polygon
   through the row centers, which gives convex shapes such as discs clean
   edges. */
static void fill_spans(const Hires *h, Surface *s, int color)
{
    uint32_t table = (uint32_t)h->graphics * 16 + (uint16_t)data16(h, SPANS);
    int top = (int16_t)read16(h->cpu, table + 4), bottom = (int16_t)read16(h->cpu, table + 6);
    int rows = bottom - top + 1;
    if (rows <= 0 || rows > HEIGHT)
        return;
    static Point p[2 * HEIGHT + 4];
    double k = h->scale;
    int n = 0;
#define LEFT(row) ((int16_t)read16(h->cpu, table + 10 + 4 * (row)) * k)
#define RIGHT(row) (((int16_t)read16(h->cpu, table + 12 + 4 * (row)) + 1.0) * k)
    p[n++] = (Point){ LEFT(0), top * k, 0 };
    for (int row = 0; row < rows; ++row)
        p[n++] = (Point){ LEFT(row), (top + row + 0.5) * k, 0 };
    p[n++] = (Point){ LEFT(rows - 1), (bottom + 1) * k, 0 };
    p[n++] = (Point){ RIGHT(rows - 1), (bottom + 1) * k, 0 };
    for (int row = rows - 1; row >= 0; --row)
        p[n++] = (Point){ RIGHT(row), (top + row + 0.5) * k, 0 };
    p[n++] = (Point){ RIGHT(0), top * k, 0 };
#undef LEFT
#undef RIGHT
    fill(h, s, p, n, color, false);
}

static void on_flat(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)address;
    (void)size;
    Hires *h = user;
    uint32_t ret = far_return(cpu);
    bool sky = returns_to(h, ret, RET_SKY_FIRST, RET_SKY_LAST);
    bool spans = returns_to(h, ret, RET_DISC, RET_SUN);
    bool polygon = h->polygon.valid && returns_to(h, ret, RET_FLAT_FIRST, RET_FLAT_LAST);
    if (!sky && !spans && !polygon)
        return;
    Surface *s = sync(h);
    if (!s)
        return;
    int color = fill_color(h, FLAT_COLOR);
    if (sky) {
        fill_sky_band(h, s, color);
    } else if (spans) {
        fill_spans(h, s, color);
    } else {
        Point p[2 * MAX_VERTICES];
        fill(h, s, p, project(h, h->polygon.v, NULL, h->polygon.count, p), color, false);
        h->polygon.valid = false;
    }
    h->absorb = true;
}

/* SHADES holds a (y, 8.8 color) pair per polygon vertex. */
static void on_gouraud(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)address;
    (void)size;
    Hires *h = user;
    if (!h->polygon.valid || !returns_to(h, far_return(cpu), RET_GOURAUD_FIRST, RET_GOURAUD_LAST))
        return;
    Surface *s = sync(h);
    if (!s)
        return;
    double shade[MAX_VERTICES];
    for (int index = 0; index < h->polygon.count; ++index)
        shade[index] = (uint16_t)data16(h, SHADES + 4 * index + 2);
    Point p[2 * MAX_VERTICES];
    fill(h, s, p, project(h, h->polygon.v, shade, h->polygon.count, p), 0, true);
    h->polygon.valid = false;
    h->absorb = true;
}

static void on_line(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)address;
    (void)size;
    Hires *h = user;
    if (!h->line.valid || far_return(cpu) != h->sites[RET_LINE])
        return;
    Surface *s = sync(h);
    if (!s)
        return;
    Point p[4];
    int n = project(h, h->line.v, NULL, 2, p);
    if (n == 2 || n == 3)
        draw_line(h, s, p[0], p[n - 1], fill_color(h, LINE_COLOR));
    h->line.valid = false;
    h->absorb = true;
}

/* Terrain polygons: TERRAIN_LIST holds TERRAIN_COUNT offsets of 22-byte
   records at VERTICES with 32-bit camera-space x, y, and z. CX is the
   color. */
static void on_terrain(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)address;
    (void)size;
    Hires *h = user;
    if (far_return(cpu) != h->sites[RET_TERRAIN])
        return;
    int count = data16(h, TERRAIN_COUNT);
    if (count < 3 || count > MAX_VERTICES)
        return;
    Surface *s = sync(h);
    if (!s)
        return;
    Vertex v[MAX_VERTICES];
    for (int index = 0; index < count; ++index) {
        uint16_t offset = (uint16_t)data16(h, TERRAIN_LIST + 2 * index);
        int32_t xyz[3];
        uc_mem_read(cpu, (uint32_t)h->data * 16 + VERTICES + offset, xyz, sizeof(xyz));
        v[index] = (Vertex){ xyz[0], xyz[1], xyz[2] };
    }
    Point p[2 * MAX_VERTICES];
    fill(h, s, p, project(h, v, NULL, count, p), reg16(cpu, UC_X86_REG_CX) & 0xff, false);
    h->absorb = true;
}

/* The primitive's return site: drop the pixels the driver drew. */
static void on_return(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)cpu;
    (void)address;
    (void)size;
    Hires *h = user;
    if (h->absorb)
        sync(h);
}

static void on_flip(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)cpu;
    (void)address;
    (void)size;
    sync(user);
}

/* The flip copied the dirty rectangles of the new front buffer into the new
   draw buffer. Copy them in high resolution where the pixels agree. */
void hires_flip_done(Hires *h, uc_engine *cpu)
{
    (void)cpu;
    Surface *s = surface(h);
    if (!s)
        return;
    h->absorb = false;
    Surface *front = find_surface(h, read16(h->cpu, (uint32_t)h->graphics * 16 + h->front_buffer));
    if (s->stale || !front || front->stale || s->dirty_first > s->dirty_last) {
        sync(h);
        return;
    }
    uint32_t first = s->dirty_first, count = s->dirty_last - first + 1;
    uint8_t now[PIXELS];
    uc_mem_read(h->cpu, (uint32_t)s->segment * 16 + first, now, count);
    for (uint32_t index = 0; index < count; ++index) {
        uint32_t pixel = first + index;
        if (!s->dirty[pixel])
            continue;
        if (front->shadow[pixel] == now[index] && !front->dirty[pixel])
            copy_pixel(h, s, front, pixel);
        else
            scale_pixel(h, s, pixel, now[index]);
        s->shadow[pixel] = now[index];
        s->dirty[pixel] = 0;
    }
    s->dirty_first = PIXELS;
    s->dirty_last = 0;
}

uc_err hires_compose(Hires *h, uc_engine *cpu, const uint8_t *vga, uint8_t *out)
{
    (void)cpu;
    Surface *front = find_surface(h, read16(h->cpu, (uint32_t)h->graphics * 16 + h->front_buffer));
    size_t k = (size_t)h->scale, pitch = WIDTH * k;
    if (front && !front->stale)
        memcpy(out, front->image, PIXELS * k * k);
    for (size_t pixel = 0; pixel < PIXELS; ++pixel) {
        if (front && !front->stale && !front->dirty[pixel] && front->shadow[pixel] == vga[pixel])
            continue;
        uint8_t *block = out + pixel / WIDTH * k * pitch + pixel % WIDTH * k;
        for (size_t row = 0; row < k; ++row)
            memset(block + row * pitch, vga[pixel], k);
    }
    return UC_ERR_OK;
}

bool hires_pass_begin(Hires *h, int left, int width)
{
    Surface *s = surface(h);
    size_t bytes = (size_t)PIXELS * h->scale * h->scale;
    if (!s || (!h->pass.image && !(h->pass.image = malloc(bytes))))
        return false;
    h->pass.surface = s;
    h->pass.left = left;
    h->pass.width = width;
    h->pass.saved = *s;
    memcpy(h->pass.image, s->image, bytes);
    h->pass.absorb = h->absorb;
    h->pass.polygon = h->polygon;
    h->pass.line = h->line;
    return true;
}

void hires_pass_end(Hires *h, int top, int bottom, uint8_t *out, size_t pitch)
{
    Surface *s = h->pass.surface;
    if (!s)
        return;
    h->pass.surface = NULL;
    size_t k = (size_t)h->scale, from_pitch = WIDTH * k;
    /* Pixels the game wrote outside the hooked primitives. */
    if (out && sync(h) == s && top >= 0 && bottom < HEIGHT) {
        for (size_t y = (size_t)top * k; y < (size_t)(bottom + 1) * k; ++y)
            memcpy(out + y * pitch, s->image + y * from_pitch + (size_t)h->pass.left * k,
                   (size_t)h->pass.width * k);
    }
    *s = h->pass.saved;
    memcpy(s->image, h->pass.image, PIXELS * k * k);
    h->absorb = h->pass.absorb;
    h->polygon = h->pass.polygon;
    h->line = h->pass.line;
}

void hires_reset(Hires *h)
{
    for (int index = 0; index < MAX_SURFACES; ++index) {
        h->surfaces[index].stale = true;
        clear_dirty(&h->surfaces[index]);
    }
    h->absorb = false;
    h->polygon.valid = h->line.valid = false;
    h->sky.point_valid = false;
    h->sky.previous = (Edge){ EDGE_START, 0 };
}

int hires_scale(const Hires *h)
{
    return h->scale;
}

static bool add_hook(Hires *h, SiteId site, void *callback)
{
    if (h->hook_count == MAX_HOOKS)
        return false;
    uint32_t address = h->sites[site];
    if (uc_hook_add(h->cpu, &h->hooks[h->hook_count], UC_HOOK_CODE, callback, h, address,
                    address) != UC_ERR_OK)
        return false;
    ++h->hook_count;
    return true;
}

static uint16_t image_word(const uint8_t *image, size_t offset)
{
    return (uint16_t)(image[offset] | image[offset + 1] << 8);
}

Hires *hires_create(uc_engine *cpu, const uint8_t *image, size_t size, uint32_t image_address,
                    const Render *render, int scale)
{
    if (!render->active || scale < 1 || scale > HIRES_MAX_SCALE)
        return NULL;
    Hires *h = calloc(1, sizeof(*h));
    if (!h)
        return NULL;
    h->cpu = cpu;
    h->scale = scale;
    h->draw_buffer = render->draw_buffer;
    h->front_buffer = render->front_buffer;
    size_t found[SITE_COUNT] = {0};
    bool ok = true;
    for (int site = 0; site < SITE_COUNT && ok; ++site) {
        if (sites[site].thunk < 0) {
            ok = signature_find_unique(image, size, &sites[site].signature, &found[site]);
        } else {
            /* Return sites: the one match whose far call goes to the thunk.
               The thunks precede the return sites in the table. */
            uint32_t thunk = h->sites[sites[site].thunk];
            int matches = 0;
            for (size_t offset = 0; offset + 5 <= size; ++offset) {
                if (signature_matches(image, size, offset, &sites[site].signature) &&
                    (uint32_t)image_word(image, offset + 3) * 16 +
                    image_word(image, offset + 1) == thunk) {
                    found[site] = offset;
                    ++matches;
                }
            }
            ok = matches == 1;
        }
        h->sites[site] = image_address + (uint32_t)(found[site] + sites[site].delta);
    }
    if (ok) {
        /* The thunks load the graphics segment, and the sky routine loads
           the renderer's data segment. */
        h->graphics = image_word(image, found[GOURAUD_THUNK] + 2);
        h->data = image_word(image, found[SKY_ENTRY] + 2);
        ok = image_word(image, found[LINE_THUNK] + 14) == h->graphics &&
             image_word(image, found[TERRAIN_THUNK] + 1) == h->graphics &&
             image_word(image, found[TERRAIN_THUNK] + 12) == h->graphics &&
             image_word(image, found[RET_SUN] + 8) == h->data;
    }
    if (ok) {
        ok = add_hook(h, POLY_UNCLIPPED, on_polygon_setup) &&
             add_hook(h, POLY_CLIPPED, on_polygon_setup) &&
             add_hook(h, LINE_A, on_line_setup) && add_hook(h, LINE_B, on_line_setup) &&
             add_hook(h, FLAT_THUNK, on_flat) && add_hook(h, GOURAUD_THUNK, on_gouraud) &&
             add_hook(h, LINE_THUNK, on_line) && add_hook(h, TERRAIN_THUNK, on_terrain) &&
             add_hook(h, SKY_ENTRY, on_sky_entry) && add_hook(h, SKY_POINT, on_sky_point) &&
             add_hook(h, SKY_POINT_DONE, on_sky_point_done) &&
             add_hook(h, SKY_BAND, on_sky_band);
        for (int site = RET_FLAT_FIRST; site < SITE_COUNT && ok; ++site)
            ok = add_hook(h, site, on_return);
        if (ok && h->hook_count < MAX_HOOKS &&
            uc_hook_add(cpu, &h->hooks[h->hook_count], UC_HOOK_CODE, on_flip, h,
                        render->flip_entry, render->flip_entry) == UC_ERR_OK)
            ++h->hook_count;
        else
            ok = false;
    }
    hires_reset(h);
    if (!ok) {
        hires_destroy(h);
        return NULL;
    }
    return h;
}

void hires_destroy(Hires *h)
{
    if (!h)
        return;
    for (int index = 0; index < h->hook_count; ++index)
        uc_hook_del(h->cpu, h->hooks[index]);
    for (int index = 0; index < MAX_SURFACES; ++index) {
        if (h->surfaces[index].image) {
            uc_hook_del(h->cpu, h->surfaces[index].hook);
            free(h->surfaces[index].image);
        }
    }
    free(h->pass.image);
    free(h);
}
