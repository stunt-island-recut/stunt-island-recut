/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

/* Walk a Stunt Island 3D object program and keep its polygons.
 * The static walk follows tools/extract-assets.py. File +Y is down. This
 * stores Y-up feet and keeps file +Z as the nose, which is the axis
 * the game's rotation points along the view. Header byte 6 is the
 * scale shift (ES:8; d53 loads the resource at ES:2). An unrotated
 * file coordinate V is V*10/2^shift feet. The Fokker DR.1, model 0x7F04,
 * uses shift 14 and is about 20 ft across. */

#include "mesh.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SLOT_MAX 24576
#define SEEN_MAX 80000
/* The island hangs several hundred scenery models, and a film adds its
 * own shapes. The cache used to stop at 128 and then return nothing. */
#define MESH_CACHE 4096

typedef struct {
    unsigned id;
    uint8_t *data;
    size_t size;
    uint32_t first_index_offset;
    uint32_t *offs;
    int count;
} Archive;

typedef struct {
    uint16_t lo, hi;
} SpeedRange;

typedef struct {
    unsigned shape;
    struct Airframe *airframes;
    Mesh mesh;
    unsigned runtime_dependencies;
    Mesh animated;
    MeshRuntime runtime;
    unsigned animated_dependencies;
    int animated_valid;
} Cache;

static Archive archives[24];
static int archive_count;
static const FilmPack *film_pack;
static const FilmPack *extra_pack;
static float palette[256][3];
static int have_palette;
static Cache cache[MESH_CACHE];
static int cache_count;

static int i16(int value)
{
    value &= 0xffff;
    return value >= 0x8000 ? value - 0x10000 : value;
}

/* Opcode 13 keeps the high word of a 1.15 multiply, which is this
 * shift, then shifts again by the header scale. The second shift is
 * applied when the coordinate is stored as feet. */
static int obj_scale(int value)
{
    return i16(value) >> 1;
}

/* Slot values are already V>>1. feet = V*10/2^shift = slot*20/2^shift. */
static float mesh_unit(unsigned shift)
{
    if (shift > 30)
        shift = 30;
    return ldexpf(20.f, -(int)shift);
}

static int word_at(const uint8_t *data, size_t size, int offset)
{
    if (offset < 0 || (offset & 1) || (size_t)offset + 2 > size)
        return -1;
    return data[offset] | (data[offset + 1] << 8);
}

enum {
    MODEL_STUB_SIZE = 9,
    MODEL_OPCODE_COUNT = 108,
    MODEL_LINE_START = 18,
    MODEL_LINE_UNCLIPPED = 19,
    MODEL_LINE_COLOR = 20,
    MODEL_LINE = 21,
    MODEL_ROTATE_Y = 53,
    MODEL_PUSH_MATRIX = 54,
    MODEL_POP_MATRIX = 55,
    MODEL_BILLBOARD_FRAMES = 56,
    MODEL_ROTATE_X = 82,
    MODEL_ROTATE_Z = 83,
    MODEL_BRANCH_PARAM_LE = 84,
    MODEL_BRANCH_PARAM_GE = 85,
    MODEL_BILLBOARD = 90,
};

enum { GAME_ARCHIVE = 0x01, FASTSPR_ARCHIVE = 0x1f };

enum {
    MODEL_PARAM_SCENE_TIME = 0x10,
    MODEL_PARAM_PROPELLER_SPEED = 0x12,
    MODEL_PARAM_PROPELLER_ANGLE = 0x14,
    MODEL_PARAM_OBJECT = 0x16,
    MODEL_PARAM_GEAR_ANGLE = 0x18,
    MODEL_PARAM_OPPOSITE_GEAR_ANGLE = 0x1a,
};

enum {
    USE_PROPELLER_SPEED = 1 << 0,
    USE_PROPELLER_ANGLE = 1 << 1,
    USE_GEAR_ANGLE = 1 << 2,
    USE_OBJECT_PARAMETER = 1 << 3,
    USE_SCENE_TIME = 1 << 4,
};

static const int OP[MODEL_STUB_SIZE * MODEL_OPCODE_COUNT] = {
#define OP9(n) [MODEL_STUB_SIZE * (n)] = (n) + 1
    OP9(0), OP9(1), OP9(2), OP9(3), OP9(4), OP9(5), OP9(6), OP9(7), OP9(8),
    OP9(9), OP9(10), OP9(11), OP9(12), OP9(13), OP9(14), OP9(15), OP9(16),
    OP9(17), OP9(MODEL_LINE_START), OP9(MODEL_LINE_UNCLIPPED), OP9(MODEL_LINE_COLOR),
    OP9(MODEL_LINE), OP9(23), OP9(24), OP9(25),
    OP9(26), OP9(27), OP9(28), OP9(30), OP9(33), OP9(34), OP9(36), OP9(37),
    OP9(38), OP9(39), OP9(40), OP9(42), OP9(43), OP9(44), OP9(45), OP9(46),
    OP9(47), OP9(48), OP9(49), OP9(50), OP9(MODEL_ROTATE_Y),
    OP9(MODEL_PUSH_MATRIX), OP9(MODEL_POP_MATRIX), OP9(MODEL_BILLBOARD_FRAMES),
    OP9(62), OP9(77),
    OP9(78), OP9(80), OP9(81), OP9(MODEL_ROTATE_X), OP9(MODEL_ROTATE_Z),
    OP9(MODEL_BRANCH_PARAM_LE), OP9(MODEL_BRANCH_PARAM_GE), OP9(88),
    OP9(MODEL_BILLBOARD),
};

typedef struct {
    float m[3][3];
} Matrix;

static const Matrix identity = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};

typedef struct {
    int ip, bx, dx, bp, tx, ty, tz;
    Matrix rotation;
    int next;
} Seen;

/* Opcodes are word-aligned. Index by instruction address and chain
 * states for repeated calls and addresses sharing a bucket. Zero is
 * the empty link, so only the heads need clearing between walks. */
enum { SEEN_BUCKETS = 8192 };
typedef struct {
    int heads[SEEN_BUCKETS];
    Seen states[SEEN_MAX];
} SeenSet;

typedef struct {
    int16_t x, y, z;
    uint8_t used;
} Slot;

typedef struct {
    int index;
    Slot previous;
} SlotChange;

typedef struct {
    int tx, ty, tz;
    int depth;
    int stack[16][3];
    Matrix rotation;
    int matrix_depth;
    Matrix matrices[16];
    int line_start;
} Xform;

typedef struct {
    const uint8_t *data;
    size_t size;
    Slot *slots;
    SlotChange *changes;
    int change_count, change_cap, branch_depth;
    SeenSet *seen;
    int seen_n;
    int steps;
    int color;
    int ink;
    /* Opcodes 36, 37, and 77 set one flat color from a normal. The
     * polygons that follow keep it until opcode 33 replaces it. */
    int flat_on;
    int flat_at;
    int flat_shift;
    int flat_neg;
    /* Set while a polygon opcode emits, so its triangles are one-sided. */
    int sided;
    /* Opcode 49 flag triangles, file space, translation applied. */
    int (*flag_pts)[9];
    uint8_t *flag_set;
    /* 1 + the Mesh.facing entry that guards what is emitted now. */
    int facing;
    int facing_cap;
    const MeshRuntime *runtime;
    SpeedRange speed;
    unsigned runtime_dependencies;
    float unit;
    float *out;
    int verts;
    int cap;
    uint8_t *ranks;
    int rank_verts[MESH_PAINTER_RANKS];
    Mesh effects;
    int line_cap;
    int stroke_cap;
    int billboard_cap;
    int circle_cap;
    MeshPainter painter;
    /* Opcode 38 normals, addressed by the byte offset a shaded
     * polygon stores. The entries are file space, Y down. */
    int16_t *normal_x, *normal_y, *normal_z;
    uint8_t *normal_set;
    MeshLight *light;
} Walk;

/* The interpreter paints in program order. Two polygons on the same
 * plane used to overwrite each other. A depth buffer flickers unless
 * the later one is pulled forward. Rank is how many earlier polygons
 * this one lies on, capped so the pull stays a few depth steps. */
enum { PAINTER_VERTS = 32, NORMAL_SLOTS = 32768, FACING_FLAGS = 1024 };

/* How far a polygon may sit off the plane of the one beneath it, in
 * model units. The vertices are rounded after the model matrix, so a
 * wing stripe tilted by the dihedral strays two units from the skin
 * at one end and was not ranked above it. */
enum { PAINTER_SLACK = 3 };

typedef struct {
    int16_t x, y, z;
} PainterPoint;

struct PainterPoly {
    int64_t nx, ny, nz, d;
    double slack;
    int n;
    int rank;
    PainterPoint lo, hi;
    PainterPoint p[PAINTER_VERTS];
};

static int drop_axis(int64_t nx, int64_t ny, int64_t nz)
{
    int64_t ax = nx < 0 ? -nx : nx;
    int64_t ay = ny < 0 ? -ny : ny;
    int64_t az = nz < 0 ? -nz : nz;
    if (ax >= ay && ax >= az)
        return 0;
    if (ay >= az)
        return 1;
    return 2;
}

static void project_point(int axis, int x, int y, int z, int *u, int *v)
{
    if (axis == 0) {
        *u = y;
        *v = z;
    } else if (axis == 1) {
        *u = x;
        *v = z;
    } else {
        *u = x;
        *v = y;
    }
}

/* 1 is strictly inside a convex polygon, 2 is on its boundary. */
static int halfplane_class(const int *u, const int *v, int n, int x, int y)
{
    int sign = 0;
    int boundary = 0;
    for (int i = 0; i < n; i++) {
        int j = i + 1 == n ? 0 : i + 1;
        int64_t cross = (int64_t)(u[j] - u[i]) * (y - v[i]) -
                        (int64_t)(v[j] - v[i]) * (x - u[i]);
        if (!cross) {
            boundary = 1;
            continue;
        }
        int s = cross > 0 ? 1 : -1;
        if (sign && s != sign)
            return 0;
        sign = s;
    }
    if (!sign)
        return 0;
    return boundary ? 2 : 1;
}

static int orient2(int ax, int ay, int bx, int by, int cx, int cy)
{
    int64_t cross = (int64_t)(bx - ax) * (cy - ay) - (int64_t)(by - ay) * (cx - ax);
    return (cross > 0) - (cross < 0);
}

static int proper_cross(int ax, int ay, int bx, int by,
                        int cx, int cy, int dx, int dy)
{
    /* Reject disjoint edges before doing four 64-bit cross products.
     * Contact at an endpoint is not a proper crossing. */
    if ((ax <= cx && ax <= dx && bx <= cx && bx <= dx) ||
        (ax >= cx && ax >= dx && bx >= cx && bx >= dx) ||
        (ay <= cy && ay <= dy && by <= cy && by <= dy) ||
        (ay >= cy && ay >= dy && by >= cy && by >= dy))
        return 0;
    int ab_c = orient2(ax, ay, bx, by, cx, cy);
    int ab_d = orient2(ax, ay, bx, by, dx, dy);
    int cd_a = orient2(cx, cy, dx, dy, ax, ay);
    int cd_b = orient2(cx, cy, dx, dy, bx, by);
    return ab_c && ab_d && cd_a && cd_b && ab_c != ab_d && cd_a != cd_b;
}

static int area_overlap(const int *au, const int *av, int na,
                        const int *bu, const int *bv, int nb)
{
    int contained = 1;
    for (int i = 0; i < nb; i++) {
        int cls = halfplane_class(au, av, na, bu[i], bv[i]);
        if (cls == 1)
            return 1;
        if (!cls)
            contained = 0;
    }
    if (contained)
        return 1;
    for (int i = 0; i < na; i++) {
        if (halfplane_class(bu, bv, nb, au[i], av[i]) == 1)
            return 1;
    }
    for (int i = 0; i < na; i++) {
        int i2 = i + 1 == na ? 0 : i + 1;
        for (int j = 0; j < nb; j++) {
            int j2 = j + 1 == nb ? 0 : j + 1;
            if (proper_cross(au[i], av[i], au[i2], av[i2],
                             bu[j], bv[j], bu[j2], bv[j2]))
                return 1;
        }
    }
    return 0;
}

static int points_near_plane(const PainterPoly *plane, const PainterPoint *p, int n)
{
    for (int i = 0; i < n; i++) {
        double side = (double)plane->nx * p[i].x + (double)plane->ny * p[i].y +
                      (double)plane->nz * p[i].z - (double)plane->d;
        if (fabs(side) > plane->slack)
            return 0;
    }
    return 1;
}

static int projected_overlap(const PainterPoly *a, const PainterPoly *b, int axis)
{
    int au[PAINTER_VERTS], av[PAINTER_VERTS];
    int bu[PAINTER_VERTS], bv[PAINTER_VERTS];
    for (int i = 0; i < a->n; i++)
        project_point(axis, a->p[i].x, a->p[i].y, a->p[i].z, &au[i], &av[i]);
    for (int i = 0; i < b->n; i++)
        project_point(axis, b->p[i].x, b->p[i].y, b->p[i].z, &bu[i], &bv[i]);
    return area_overlap(au, av, a->n, bu, bv, b->n);
}

static int polys_overlap(const PainterPoly *a, const PainterPoly *b)
{
    if (points_near_plane(a, b->p, b->n))
        return projected_overlap(a, b, drop_axis(a->nx, a->ny, a->nz));
    if (points_near_plane(b, a->p, a->n))
        return projected_overlap(b, a, drop_axis(b->nx, b->ny, b->nz));
    return 0;
}

/* Newell's normal over every vertex. Three neighbors on a 32-sided
 * disc are nearly collinear, and their rounded cross product tilts the
 * plane enough to miss the bucket of the polygon the disc lies on. */
static int plane_of(const int *xyz, int n, int64_t *nx, int64_t *ny, int64_t *nz, int64_t *d)
{
    int64_t sx = 0, sy = 0, sz = 0;
    for (int i = 0; i < n; i++) {
        const int *a = xyz + i * 3;
        const int *b = xyz + (i + 1 == n ? 0 : i + 1) * 3;
        sx += (int64_t)(a[1] - b[1]) * (a[2] + b[2]);
        sy += (int64_t)(a[2] - b[2]) * (a[0] + b[0]);
        sz += (int64_t)(a[0] - b[0]) * (a[1] + b[1]);
    }
    if (!sx && !sy && !sz)
        return 0;
    int64_t sum = 0;
    for (int i = 0; i < n; i++)
        sum += sx * xyz[i * 3] + sy * xyz[i * 3 + 1] + sz * xyz[i * 3 + 2];
    *nx = sx;
    *ny = sy;
    *nz = sz;
    *d = sum / n;
    return 1;
}

/* A Fenwick tree over the paint order. Each entry covers the block
 * ending at that polygon whose size is the low bit of its one-based
 * index. A block keeps the union of its boxes and its highest rank.
 * Neighboring polygons usually belong to the same part of a model.
 * Build each block once, from the smaller blocks immediately before
 * it. All links are implicit and appending costs amortized O(1). */
typedef struct PainterBlock {
    PainterPoint lo, hi;
    int rank;
} PainterBlock;

static void painter_append(MeshPainter *painter, const PainterPoly *poly)
{
    painter->polys[painter->count++] = *poly;
    int end = painter->count;
    int begin = end & (end - 1);
    PainterBlock box = {poly->lo, poly->hi, poly->rank};
    for (int i = end - 1; i > begin; i &= i - 1) {
        const PainterBlock *prev = &painter->blocks[i - 1];
        if (prev->lo.x < box.lo.x) box.lo.x = prev->lo.x;
        if (prev->lo.y < box.lo.y) box.lo.y = prev->lo.y;
        if (prev->lo.z < box.lo.z) box.lo.z = prev->lo.z;
        if (prev->hi.x > box.hi.x) box.hi.x = prev->hi.x;
        if (prev->hi.y > box.hi.y) box.hi.y = prev->hi.y;
        if (prev->hi.z > box.hi.z) box.hi.z = prev->hi.z;
        if (prev->rank > box.rank) box.rank = prev->rank;
    }
    painter->blocks[end - 1] = box;
}

static int boxes_separate(PainterPoint a, PainterPoint b, PainterPoint lo, PainterPoint hi,
                          int k)
{
    return a.x > hi.x + k || lo.x > b.x + k ||
           a.y > hi.y + k || lo.y > b.y + k ||
           a.z > hi.z + k || lo.z > b.z + k;
}

/* Rank is a capped maximum, independent of the order of the hits.
 * Keep the original argument order for the asymmetric plane test.
 * Strokes use their host's normal and a tighter box around the ends. */
static int overlap_rank(const MeshPainter *painter, const PainterPoly *face,
                        PainterPoint lo, PainterPoint hi, const PainterPoint *ends)
{
    int rank = 0;
    int k = ends ? 1 : PAINTER_SLACK;
    int i = painter->count;
    while (i > 0) {
        const PainterBlock *block = &painter->blocks[i - 1];
        if (block->rank < rank || boxes_separate(block->lo, block->hi, lo, hi, k)) {
            i &= i - 1;
            continue;
        }
        /* Pop the last polygon, leaving the preceding subblocks for
         * the next iteration. An even zero-based index is a singleton,
         * so its block test already checked the polygon itself. */
        const PainterPoly *old = &painter->polys[--i];
        if ((i & 1) && (old->rank < rank || boxes_separate(old->lo, old->hi, lo, hi, k)))
            continue;
        /* Opposite faces of a thin wing share a plane. Only a
         * similarly oriented decal should be pulled forward. */
        if ((double)old->nx * face->nx + (double)old->ny * face->ny +
                (double)old->nz * face->nz <= 0)
            continue;
        if (ends ? points_near_plane(old, ends, 2) : polys_overlap(old, face)) {
            rank = old->rank + 1;
            if (rank >= MESH_PAINTER_RANKS - 1)
                return MESH_PAINTER_RANKS - 1;
        }
    }
    return rank;
}

static void painter_prepare(Walk *w)
{
    w->ranks = malloc((size_t)w->cap);
}

static void painter_free(Walk *w)
{
    mesh_painter_clear(&w->painter);
    free(w->ranks);
    w->ranks = NULL;
}

void mesh_painter_clear(MeshPainter *painter)
{
    free(painter->blocks);
    free(painter->polys);
    *painter = (MeshPainter){0};
}

int mesh_painter_rank(MeshPainter *painter, const int *xyz, int n)
{
    PainterPoly neu;
    if (n < 3 || n > PAINTER_VERTS)
        return 0;
    if (!plane_of(xyz, n, &neu.nx, &neu.ny, &neu.nz, &neu.d))
        return 0;
    neu.slack = PAINTER_SLACK * sqrt((double)neu.nx * neu.nx + (double)neu.ny * neu.ny +
                                     (double)neu.nz * neu.nz);
    neu.n = n;
    for (int i = 0; i < n; i++) {
        PainterPoint q = {(int16_t)xyz[i * 3], (int16_t)xyz[i * 3 + 1],
                          (int16_t)xyz[i * 3 + 2]};
        neu.p[i] = q;
        if (!i) {
            neu.lo = q;
            neu.hi = q;
            continue;
        }
        if (q.x < neu.lo.x) neu.lo.x = q.x;
        if (q.y < neu.lo.y) neu.lo.y = q.y;
        if (q.z < neu.lo.z) neu.lo.z = q.z;
        if (q.x > neu.hi.x) neu.hi.x = q.x;
        if (q.y > neu.hi.y) neu.hi.y = q.y;
        if (q.z > neu.hi.z) neu.hi.z = q.z;
    }
    int rank = overlap_rank(painter, &neu, neu.lo, neu.hi, NULL);
    if (painter->count == painter->cap) {
        int next = painter->cap ? painter->cap * 2 : 128;
        PainterBlock *blocks = realloc(painter->blocks, (size_t)next * sizeof *blocks);
        if (!blocks)
            return rank;
        painter->blocks = blocks;
        PainterPoly *grown = realloc(painter->polys, (size_t)next * sizeof *grown);
        if (!grown)
            return rank;
        painter->polys = grown;
        painter->cap = next;
    }
    neu.rank = rank;
    painter_append(painter, &neu);
    return rank;
}

/* Group vertices by rank and keep the interpreter order inside a rank. */
static void painter_bucket(Walk *w)
{
    int counts[MESH_PAINTER_RANKS] = {0};
    int raised = 0;
    for (int i = 0; i < w->verts; i++) {
        unsigned rank = w->ranks ? w->ranks[i] : 0;
        if (rank >= MESH_PAINTER_RANKS)
            rank = MESH_PAINTER_RANKS - 1;
        counts[rank]++;
        if (rank)
            raised++;
    }
    if (!raised) {
        w->rank_verts[0] = w->verts;
        for (int rank = 1; rank < MESH_PAINTER_RANKS; rank++)
            w->rank_verts[rank] = 0;
        return;
    }
    float *buf = malloc((size_t)w->verts * 6 * sizeof(float));
    if (!buf) {
        w->rank_verts[0] = w->verts;
        for (int rank = 1; rank < MESH_PAINTER_RANKS; rank++)
            w->rank_verts[rank] = 0;
        return;
    }
    int cursor[MESH_PAINTER_RANKS];
    int start = 0;
    for (int rank = 0; rank < MESH_PAINTER_RANKS; rank++) {
        cursor[rank] = start;
        w->rank_verts[rank] = counts[rank];
        start += counts[rank];
    }
    for (int i = 0; i < w->verts; i++) {
        unsigned rank = w->ranks[i];
        if (rank >= MESH_PAINTER_RANKS)
            rank = MESH_PAINTER_RANKS - 1;
        memcpy(buf + (size_t)cursor[rank] * 6, w->out + (size_t)i * 6, 6 * sizeof(float));
        cursor[rank]++;
    }
    free(w->out);
    w->out = buf;
    if (!w->light)
        return;
    MeshLight *lit = malloc((size_t)w->verts * sizeof(MeshLight));
    if (!lit) {
        free(w->light);
        w->light = NULL;
        return;
    }
    start = 0;
    for (int rank = 0; rank < MESH_PAINTER_RANKS; rank++) {
        cursor[rank] = start;
        start += counts[rank];
    }
    for (int i = 0; i < w->verts; i++) {
        unsigned rank = w->ranks[i];
        if (rank >= MESH_PAINTER_RANKS)
            rank = MESH_PAINTER_RANKS - 1;
        lit[cursor[rank]++] = w->light[i];
    }
    free(w->light);
    w->light = lit;
}

static int model_parameter(Walk *w, int selector, uint16_t *value)
{
    const MeshRuntime zero = {0};
    const MeshRuntime *runtime = w->runtime ? w->runtime : &zero;
    switch (selector) {
    case MODEL_PARAM_SCENE_TIME:
        w->runtime_dependencies |= USE_SCENE_TIME;
        *value = runtime->scene_time;
        return 1;
    case MODEL_PARAM_PROPELLER_SPEED:
        w->runtime_dependencies |= USE_PROPELLER_SPEED;
        *value = runtime->propeller_speed;
        return 1;
    case MODEL_PARAM_PROPELLER_ANGLE:
        w->runtime_dependencies |= USE_PROPELLER_ANGLE;
        *value = runtime->propeller_angle;
        return 1;
    case MODEL_PARAM_OBJECT:
        w->runtime_dependencies |= USE_OBJECT_PARAMETER;
        *value = runtime->object_parameter;
        return 1;
    case MODEL_PARAM_GEAR_ANGLE:
    case MODEL_PARAM_OPPOSITE_GEAR_ANGLE:
        w->runtime_dependencies |= USE_GEAR_ANGLE;
        *value = selector == MODEL_PARAM_GEAR_ANGLE ?
                 runtime->gear_angle : (uint16_t)-runtime->gear_angle;
        return 1;
    default:
        return 0;
    }
}

static void rotate_matrix(Matrix *rotation, int opcode, uint16_t angle)
{
    if (!angle)
        return;
    /* The original looks up sine and cosine at 4096 steps per turn. */
    const int angle_steps = 4096;
    float radians = (angle >> 4) * (6.2831853f / angle_steps);
    float c = cosf(radians);
    float s = sinf(radians);
    int a = opcode == MODEL_ROTATE_X ? 1 : 0;
    int b = opcode == MODEL_ROTATE_Z ? 1 : 2;
    for (int i = 0; i < 3; i++) {
        float u = rotation->m[i][a];
        float v = rotation->m[i][b];
        rotation->m[i][a] = c * u + s * v;
        rotation->m[i][b] = c * v - s * u;
    }
}

static int16_t clamp_normal(float value)
{
    int n = (int)lroundf(value);
    if (n > 32767)
        return 32767;
    if (n < -32768)
        return -32768;
    return (int16_t)n;
}

/* Opcode 38 normals are in the frame of the current model matrix.
 * Vertices are already multiplied by that matrix, so the normal is too.
 * The film pose rotates them again at draw time. bias is the flat
 * shade of opcodes 36, 37, and 77. negate turns opcode 37's shade
 * around, which is the side facing away from the stored normal. */
static void emit(Walk *w, int color, const int *xyz, int n,
                 const int *shade_at, int shift, int bias, int negate,
                 const Matrix *rotation)
{
    int unique = 0;
    int prevx = xyz[0], prevy = xyz[1], prevz = xyz[2];
    for (int i = 0; i < n; i++) {
        if (i == 0 || xyz[i * 3] != prevx || xyz[i * 3 + 1] != prevy ||
            xyz[i * 3 + 2] != prevz)
            unique++;
        prevx = xyz[i * 3];
        prevy = xyz[i * 3 + 1];
        prevz = xyz[i * 3 + 2];
    }
    if (unique < 3 || w->verts + (n - 2) * 3 > w->cap)
        return;
    int rank = w->ranks ? mesh_painter_rank(&w->painter, xyz, n) : 0;
    float rgb[3] = {0.65f, 0.65f, 0.62f};
    mesh_vertex_color(color, rgb);
    float r = rgb[0], g = rgb[1], b = rgb[2];
    for (int i = 1; i < n - 1; i++) {
        const int tri[3] = {0, i, i + 1};
        for (int k = 0; k < 3; k++) {
            int corner = tri[k];
            int x = xyz[corner * 3];
            int y = xyz[corner * 3 + 1];
            int z = xyz[corner * 3 + 2];
            float *v = &w->out[w->verts * 6];
            v[0] = (float)x * w->unit;
            v[1] = (float)-y * w->unit;
            v[2] = (float)z * w->unit;
            v[3] = r;
            v[4] = g;
            v[5] = b;
            if (w->light) {
                MeshLight lit = {0};
                int at = shade_at ? shade_at[corner] : -1;
                if (shift && at >= 0 && at < NORMAL_SLOTS && w->normal_set &&
                    w->normal_set[at]) {
                    float fx = w->normal_x[at];
                    float fy = w->normal_y[at];
                    float fz = w->normal_z[at];
                    if (negate) {
                        fx = -fx;
                        fy = -fy;
                        fz = -fz;
                    }
                    if (rotation) {
                        const float (*m)[3] = rotation->m;
                        float x = fx, y = fy, z = fz;
                        fx = m[0][0] * x + m[0][1] * y + m[0][2] * z;
                        fy = m[1][0] * x + m[1][1] * y + m[1][2] * z;
                        fz = m[2][0] * x + m[2][1] * y + m[2][2] * z;
                    }
                    /* File +Y is down. The mesh stores Y up. -32768 has no positive pair. */
                    int up = -(int)clamp_normal(fy);
                    if (up > 32767)
                        up = 32767;
                    lit.nx = clamp_normal(fx);
                    lit.ny = (int16_t)up;
                    lit.nz = clamp_normal(fz);
                    lit.base = (uint8_t)(color & 255);
                    lit.shift = (uint8_t)shift;
                    lit.bias = (uint8_t)(bias ? 1 : 0);
                }
                lit.sided = (uint8_t)w->sided;
                lit.facing = (uint16_t)w->facing;
                w->light[w->verts] = lit;
            }
            if (w->ranks)
                w->ranks[w->verts] = (uint8_t)rank;
            w->verts++;
        }
    }
}

static int seen_before(Walk *w, Seen key)
{
    int *head = &w->seen->heads[((unsigned)key.ip / 2) % SEEN_BUCKETS];
    int i = *head;
    while (i) {
        const Seen *old = &w->seen->states[i - 1];
        if (old->ip == key.ip && old->bx == key.bx && old->dx == key.dx &&
            old->bp == key.bp && old->tx == key.tx && old->ty == key.ty &&
            old->tz == key.tz && memcmp(&old->rotation, &key.rotation, sizeof(Matrix)) == 0)
            return 1;
        i = old->next;
    }
    if (w->seen_n < SEEN_MAX) {
        key.next = *head;
        w->seen->states[w->seen_n++] = key;
        *head = w->seen_n;
    }
    return 0;
}

static void slot_get(const Walk *w, int slot, int *x, int *y, int *z)
{
    if (slot < 0 || slot >= SLOT_MAX || !w->slots[slot].used) {
        *x = *y = *z = 0;
        return;
    }
    *x = w->slots[slot].x;
    *y = w->slots[slot].y;
    *z = w->slots[slot].z;
}

static void slot_put(Walk *w, int slot, int x, int y, int z)
{
    if (slot < 0 || slot >= SLOT_MAX)
        return;
    if (w->branch_depth) {
        if (w->change_count == w->change_cap) {
            int next = w->change_cap ? w->change_cap * 2 : 128;
            SlotChange *grown = realloc(w->changes, (size_t)next * sizeof *grown);
            if (!grown)
                return;
            w->changes = grown;
            w->change_cap = next;
        }
        w->changes[w->change_count++] = (SlotChange){slot, w->slots[slot]};
    }
    w->slots[slot].used = 1;
    w->slots[slot].x = (int16_t)i16(x);
    w->slots[slot].y = (int16_t)i16(y);
    w->slots[slot].z = (int16_t)i16(z);
}

static void model_point(Walk *w, const Matrix *rotation, int slot,
                        int x, int y, int z)
{
    const float (*m)[3] = rotation->m;
    slot_put(w, slot,
             (int)lroundf(m[0][0] * x + m[0][1] * y + m[0][2] * z),
             (int)lroundf(m[1][0] * x + m[1][1] * y + m[1][2] * z),
             (int)lroundf(m[2][0] * x + m[2][1] * y + m[2][2] * z));
}

/* How many earlier polygons a line may look back for the one it lies
 * inside. A cross outline follows its cross and wing directly. */
enum { STROKE_LOOKBACK = 64 };

/* The polygon a line lies inside: the most recent one whose plane
 * holds both ends and whose inside holds the middle. A line along an
 * edge, such as a strut on a fuselage seam, has no host and stays a
 * line. rank is one past every earlier polygon on that plane, facing
 * the same way, that touches the line. */
static int stroke_host(const Walk *w, const int *a, const int *b, MeshStroke *stroke)
{
    if (!w->ranks)
        return 0;
    const MeshPainter *painter = &w->painter;
    PainterPoint ends[2] = {
        {(int16_t)a[0], (int16_t)a[1], (int16_t)a[2]},
        {(int16_t)b[0], (int16_t)b[1], (int16_t)b[2]},
    };
    if (ends[0].x == ends[1].x && ends[0].y == ends[1].y && ends[0].z == ends[1].z)
        return 0;
    int mid[3] = {(a[0] + b[0]) / 2, (a[1] + b[1]) / 2, (a[2] + b[2]) / 2};
    const PainterPoly *host = NULL;
    int stop = painter->count > STROKE_LOOKBACK ? painter->count - STROKE_LOOKBACK : 0;
    for (int i = painter->count - 1; i >= stop && !host; i--) {
        const PainterPoly *poly = &painter->polys[i];
        if (!points_near_plane(poly, ends, 2))
            continue;
        int axis = drop_axis(poly->nx, poly->ny, poly->nz);
        int u[PAINTER_VERTS], v[PAINTER_VERTS], pu, pv;
        for (int k = 0; k < poly->n; k++)
            project_point(axis, poly->p[k].x, poly->p[k].y, poly->p[k].z, &u[k], &v[k]);
        project_point(axis, mid[0], mid[1], mid[2], &pu, &pv);
        if (halfplane_class(u, v, poly->n, pu, pv) == 1)
            host = poly;
    }
    if (!host)
        return 0;
    PainterPoint lo = ends[0], hi = ends[0];
    if (ends[1].x < lo.x) lo.x = ends[1].x;
    if (ends[1].y < lo.y) lo.y = ends[1].y;
    if (ends[1].z < lo.z) lo.z = ends[1].z;
    if (ends[1].x > hi.x) hi.x = ends[1].x;
    if (ends[1].y > hi.y) hi.y = ends[1].y;
    if (ends[1].z > hi.z) hi.z = ends[1].z;
    int rank = overlap_rank(painter, host, lo, hi, ends);
    /* Newell's normal in mesh space, where Y points up. */
    double nx = 0, ny = 0, nz = 0;
    for (int k = 0; k < host->n; k++) {
        const PainterPoint *p = &host->p[k];
        const PainterPoint *q = &host->p[k + 1 == host->n ? 0 : k + 1];
        double py = -p->y, qy = -q->y;
        ny += (double)(p->z - q->z) * (p->x + q->x);
        nz += (double)(p->x - q->x) * (py + qy);
        nx += (py - qy) * (p->z + q->z);
    }
    double len = sqrt(nx * nx + ny * ny + nz * nz);
    if (len <= 0)
        return 0;
    stroke->n[0] = (float)(nx / len);
    stroke->n[1] = (float)(ny / len);
    stroke->n[2] = (float)(nz / len);
    stroke->rank = (uint8_t)rank;
    stroke->facing = (uint16_t)w->facing;
    return 1;
}

static void emit_line(Walk *w, const Xform *xf, int start, int end)
{
    Mesh *mesh = &w->effects;
    int ends[2][3];
    const int slots[] = {start, end};
    for (int i = 0; i < 2; i++) {
        int x, y, z;
        slot_get(w, slots[i], &x, &y, &z);
        ends[i][0] = i16(x + xf->tx);
        ends[i][1] = i16(y + xf->ty);
        ends[i][2] = i16(z + xf->tz);
    }
    float rgb[3] = {1.f, 1.f, 1.f};
    if (w->ink < 240)
        mesh_vertex_color(w->ink, rgb);
    MeshStroke stroke;
    if (stroke_host(w, ends[0], ends[1], &stroke)) {
        if (mesh->stroke_count == w->stroke_cap) {
            int next = w->stroke_cap ? w->stroke_cap * 2 : 32;
            MeshStroke *grown = realloc(mesh->strokes, (size_t)next * sizeof *grown);
            if (!grown)
                return;
            mesh->strokes = grown;
            w->stroke_cap = next;
        }
        for (int c = 0; c < 3; c++) {
            stroke.a[c] = (c == 1 ? -ends[0][c] : ends[0][c]) * w->unit;
            stroke.b[c] = (c == 1 ? -ends[1][c] : ends[1][c]) * w->unit;
            stroke.rgb[c] = rgb[c];
        }
        mesh->strokes[mesh->stroke_count++] = stroke;
        return;
    }
    if (mesh->line_verts == w->line_cap) {
        int next = w->line_cap ? w->line_cap * 2 : 32;
        float *grown = realloc(mesh->line_xyzrgb, (size_t)next * 6 * sizeof(float));
        if (!grown)
            return;
        mesh->line_xyzrgb = grown;
        w->line_cap = next;
    }
    for (int i = 0; i < 2; i++) {
        float *v = mesh->line_xyzrgb + (size_t)mesh->line_verts++ * 6;
        v[0] = ends[i][0] * w->unit;
        v[1] = -ends[i][1] * w->unit;
        v[2] = ends[i][2] * w->unit;
        memcpy(v + 3, rgb, sizeof rgb);
    }
}

static void emit_billboard(Walk *w, const Xform *xf, int slot, int scale, int sprite)
{
    MeshBitmap bitmap;
    if (!scale || !mesh_bitmap((uint16_t)sprite, &bitmap))
        return;
    Mesh *mesh = &w->effects;
    if (mesh->billboard_count == w->billboard_cap) {
        int next = w->billboard_cap ? w->billboard_cap * 2 : 8;
        MeshBillboard *grown = realloc(mesh->billboards, (size_t)next * sizeof *grown);
        if (!grown)
            return;
        mesh->billboards = grown;
        w->billboard_cap = next;
    }
    int x, y, z;
    slot_get(w, slot, &x, &y, &z);
    mesh->billboards[mesh->billboard_count++] = (MeshBillboard){
        .x = i16(x + xf->tx) * w->unit,
        .y = -i16(y + xf->ty) * w->unit,
        .z = i16(z + xf->tz) * w->unit,
        .side = scale * (0x7fff / 65536.f) * w->unit,
        .sprite = (uint16_t)sprite,
    };
}

static void emit_circle(Walk *w, int cx, int cy, int cz, int radius, int color)
{
    Mesh *mesh = &w->effects;
    if (mesh->circle_count == w->circle_cap) {
        int next = w->circle_cap ? w->circle_cap * 2 : 8;
        MeshCircle *grown = realloc(mesh->circles, (size_t)next * sizeof *grown);
        if (!grown)
            return;
        mesh->circles = grown;
        w->circle_cap = next;
    }
    float rgb[3] = {0.65f, 0.65f, 0.62f};
    mesh_vertex_color(color, rgb);
    float r = rgb[0], g = rgb[1], b = rgb[2];
    mesh->circles[mesh->circle_count++] = (MeshCircle){
        .x = (float)cx * w->unit,
        .y = (float)-cy * w->unit,
        .z = (float)cz * w->unit,
        .radius = (float)radius * w->unit,
        .r = r,
        .g = g,
        .b = b,
    };
}

static int radius_of(int raw)
{
    raw = i16(raw);
    if (raw < 0)
        raw = -raw;
    return raw * 0x7fff / 65536;
}

/* A wing roundel sits on the lower skin, but its axis can follow the
 * upper skin a few degrees away, so half of the disc ends up inside
 * the wing. The game paints the disc after the wing and never shows
 * that. Move a disc onto the most recent polygon under its center
 * when the two planes nearly agree, so the painter rank lifts it. */
enum { DISC_SNAP_LOOKBACK = 64, DISC_SNAP_DISTANCE = 8 };
#define DISC_SNAP_COS 0.95

static void disc_snap(const Walk *w, float *cx, float *cy, float *cz,
                      float *fx, float *fy, float *fz)
{
    if (!w->ranks)
        return;
    const MeshPainter *painter = &w->painter;
    int stop = painter->count > DISC_SNAP_LOOKBACK ? painter->count - DISC_SNAP_LOOKBACK : 0;
    for (int i = painter->count - 1; i >= stop; i--) {
        const PainterPoly *poly = &painter->polys[i];
        double len = sqrt((double)poly->nx * poly->nx + (double)poly->ny * poly->ny +
                          (double)poly->nz * poly->nz);
        if (len < 1.0)
            continue;
        double ux = (double)poly->nx / len;
        double uy = (double)poly->ny / len;
        double uz = (double)poly->nz / len;
        double dist = ux * *cx + uy * *cy + uz * *cz - (double)poly->d / len;
        double cosine = ux * *fx + uy * *fy + uz * *fz;
        if (fabs(dist) > DISC_SNAP_DISTANCE || fabs(cosine) < DISC_SNAP_COS)
            continue;
        int axis = drop_axis(poly->nx, poly->ny, poly->nz);
        int u[PAINTER_VERTS], v[PAINTER_VERTS], pu, pv;
        for (int k = 0; k < poly->n; k++)
            project_point(axis, poly->p[k].x, poly->p[k].y, poly->p[k].z, &u[k], &v[k]);
        project_point(axis, (int)lroundf(*cx), (int)lroundf(*cy), (int)lroundf(*cz),
                      &pu, &pv);
        if (!halfplane_class(u, v, poly->n, pu, pv))
            continue;
        double sign = cosine < 0 ? -1.0 : 1.0;
        *cx -= (float)(dist * ux);
        *cy -= (float)(dist * uy);
        *cz -= (float)(dist * uz);
        *fx = (float)(sign * ux);
        *fy = (float)(sign * uy);
        *fz = (float)(sign * uz);
        return;
    }
}

static void disc(Walk *w, int cx, int cy, int cz, int ax, int ay, int az,
                 int radius, int color)
{
    if (radius < 1) {
        emit_circle(w, cx, cy, cz, 0, color);
        return;
    }
    float fx = (float)ax, fy = (float)ay, fz = (float)az;
    float len = sqrtf(fx * fx + fy * fy + fz * fz);
    if (len < 1.f) {
        fx = 0;
        fy = 0;
        fz = 1;
        len = 1;
    }
    fx /= len;
    fy /= len;
    fz /= len;
    float px = (float)cx, py = (float)cy, pz = (float)cz;
    disc_snap(w, &px, &py, &pz, &fx, &fy, &fz);
    float hx = fabsf(fx) < 0.9f ? 1.f : 0.f;
    float hy = fabsf(fx) < 0.9f ? 0.f : 1.f;
    float hz = 0;
    float ux = fy * hz - fz * hy;
    float uy = fz * hx - fx * hz;
    float uz = fx * hy - fy * hx;
    float ul = sqrtf(ux * ux + uy * uy + uz * uz);
    ux /= ul;
    uy /= ul;
    uz /= ul;
    float vx = fy * uz - fz * uy;
    float vy = fz * ux - fx * uz;
    float vz = fx * uy - fy * ux;
    int pts[32 * 3];
    for (int i = 0; i < 32; i++) {
        float a = 6.2831853f * (float)i / 32.f;
        float c = cosf(a), s = sinf(a);
        pts[i * 3] = (int)lroundf(px + (float)radius * (c * ux + s * vx));
        pts[i * 3 + 1] = (int)lroundf(py + (float)radius * (c * uy + s * vy));
        pts[i * 3 + 2] = (int)lroundf(pz + (float)radius * (c * uz + s * vz));
    }
    emit(w, color, pts, 32, NULL, 0, 0, 0, NULL);
}

/* Adds the facing test of opcode 49 flag `flag` under the current one
 * and returns its 1-based index, or 0 when the flag is unknown. */
static int facing_push(Walk *w, int flag, int front)
{
    if (flag < 0 || flag >= FACING_FLAGS || !w->flag_set[flag])
        return 0;
    Mesh *mesh = &w->effects;
    if (mesh->facing_count >= 65535)
        return 0;
    if (mesh->facing_count == w->facing_cap) {
        int next = w->facing_cap ? w->facing_cap * 2 : 16;
        MeshFacing *grown = realloc(mesh->facing, (size_t)next * sizeof *grown);
        if (!grown)
            return 0;
        mesh->facing = grown;
        w->facing_cap = next;
    }
    MeshFacing *entry = &mesh->facing[mesh->facing_count++];
    for (int i = 0; i < 3; i++) {
        entry->p[i * 3] = (float)w->flag_pts[flag][i * 3] * w->unit;
        entry->p[i * 3 + 1] = (float)-w->flag_pts[flag][i * 3 + 1] * w->unit;
        entry->p[i * 3 + 2] = (float)w->flag_pts[flag][i * 3 + 2] * w->unit;
    }
    entry->parent = (uint16_t)w->facing;
    entry->front = (uint8_t)(front ? 1 : 0);
    entry->opposite = 0;
    return mesh->facing_count;
}

static Xform walk_until(Walk *w, int ip, int bx, int dx, int bp, Xform xf,
                        int stop, int *reached);
static Xform walk_body(Walk *w, int ip, int bx, int dx, int bp, Xform xf,
                       int stop, int *reached);

static Xform walk(Walk *w, int ip, int bx, int dx, int bp, Xform xf)
{
    return walk_until(w, ip, bx, dx, bp, xf, -1, NULL);
}

/* Walks from ip until a return, or until ip reaches stop in this
 * frame, which sets *reached. The facing guard set inside a frame
 * ends with it. */
static Xform walk_until(Walk *w, int ip, int bx, int dx, int bp, Xform xf,
                        int stop, int *reached)
{
    int outer_facing = w->facing;
    xf = walk_body(w, ip, bx, dx, bp, xf, stop, reached);
    w->facing = outer_facing;
    return xf;
}

/* A speculative branch contributes geometry but must leave the
 * caller's vertex slots intact. Most branches write few or no slots.
 * Undo just those writes, in reverse order for nested and repeated
 * assignments, instead of copying the entire table for each branch. */
static Xform walk_branch(Walk *w, int ip, int bx, int dx, int bp, Xform xf,
                         int stop, int *reached)
{
    int mark = w->change_count;
    w->branch_depth++;
    xf = walk_until(w, ip, bx, dx, bp, xf, stop, reached);
    w->branch_depth--;
    while (w->change_count > mark) {
        SlotChange *change = &w->changes[--w->change_count];
        w->slots[change->index] = change->previous;
    }
    return xf;
}

static Xform walk_body(Walk *w, int ip, int bx, int dx, int bp, Xform xf,
                       int stop, int *reached)
{
    /* An else block's guard ends at its join, ip join[i]. */
    int join[8], join_facing[8], joins = 0;
    while (w->steps < 120000) {
        if (ip == stop) {
            if (reached)
                *reached = 1;
            return xf;
        }
        while (joins && ip == join[joins - 1])
            w->facing = join_facing[--joins];
        int raw = word_at(w->data, w->size, ip);
        if (raw < 0 || raw >= MODEL_STUB_SIZE * MODEL_OPCODE_COUNT || OP[raw] == 0)
            return xf;
        Seen key = {ip, bx, dx, bp, xf.tx, xf.ty, xf.tz, xf.rotation, 0};
        if (seen_before(w, key))
            return xf;
        int opcode = OP[raw] - 1;
        w->steps++;
        ip += 2;
        if (opcode == 0) {
            bx = dx = bp = 0;
            continue;
        }
        if (opcode >= 1 && opcode <= 5) {
            int slot = word_at(w->data, w->size, ip);
            ip += 2;
            int x, y, z;
            slot_get(w, slot, &x, &y, &z);
            if (opcode == 1) {
                bx = x;
                dx = y;
                bp = z;
            } else if (opcode == 2) {
                slot_put(w, slot, bx, dx, bp);
            } else if (opcode == 3) {
                bx = i16(bx + x) >> 1;
                dx = i16(dx + y) >> 1;
                bp = i16(bp + z) >> 1;
            } else if (opcode == 4) {
                bx = i16(bx + x);
                dx = i16(dx + y);
                bp = i16(bp + z);
            } else {
                bx = i16(bx - x);
                dx = i16(dx - y);
                bp = i16(bp - z);
            }
            continue;
        }
        if (opcode == 6) {
            bx = i16(-bx);
            dx = i16(-dx);
            bp = i16(-bp);
            continue;
        }
        if (opcode == 7 || opcode == 8) {
            int shift = word_at(w->data, w->size, ip);
            if (shift < 0)
                return xf;
            shift &= 31;
            ip += 2;
            if (opcode == 7) {
                bx = i16(bx << shift);
                dx = i16(dx << shift);
                bp = i16(bp << shift);
            } else {
                bx >>= shift;
                dx >>= shift;
                bp >>= shift;
            }
            continue;
        }
        if (opcode == 9 || opcode == 10) {
            int count = word_at(w->data, w->size, ip);
            int dest = word_at(w->data, w->size, ip + 2);
            int src = word_at(w->data, w->size, ip + 4);
            ip += 6;
            if (count < 0 || dest < 0 || src < 0 || count > 400)
                return xf;
            for (int i = 0; i < count; i++) {
                int x, y, z;
                slot_get(w, src + 12 * i, &x, &y, &z);
                if (opcode == 10)
                    slot_put(w, dest + 12 * i, -x, -y, -z);
                else
                    slot_put(w, dest + 12 * i, x + bx, y + dx, z + bp);
            }
            continue;
        }
        if (opcode == 11) {
            int kind = word_at(w->data, w->size, ip);
            ip += 2;
            if (kind == 0) {
                int parts[4];
                for (int i = 0; i < 4; i++)
                    parts[i] = word_at(w->data, w->size, ip + 2 * i);
                ip += 8;
                if (parts[0] < 0 || parts[3] < 0)
                    return xf;
                int x = obj_scale(parts[0]);
                int y = obj_scale(parts[1]);
                int z = obj_scale(parts[2]);
                const int box[8][3] = {
                    {x, y, -z}, {x, y, z}, {-x, y, z}, {-x, y, -z},
                    {x, -y, -z}, {x, -y, z}, {-x, -y, z}, {-x, -y, -z},
                };
                for (int i = 0; i < 8; i++)
                    model_point(w, &xf.rotation, parts[3] + 12 * i,
                                box[i][0], box[i][1], box[i][2]);
            } else if (kind == 2 || kind == 8) {
                int a = word_at(w->data, w->size, ip);
                int c = word_at(w->data, w->size, ip + 2);
                int dest = word_at(w->data, w->size, ip + 4);
                ip += 6;
                if (a < 0 || dest < 0)
                    return xf;
                a = obj_scale(a);
                c = obj_scale(c);
                if (kind == 2) {
                    const int q[4][3] = {{a, 0, -c}, {a, 0, c}, {-a, 0, c}, {-a, 0, -c}};
                    for (int i = 0; i < 4; i++)
                        model_point(w, &xf.rotation, dest + 12 * i,
                                    q[i][0], q[i][1], q[i][2]);
                } else {
                    const int q[4][3] = {{a, c, 0}, {-a, c, 0}, {-a, -c, 0}, {a, -c, 0}};
                    for (int i = 0; i < 4; i++)
                        model_point(w, &xf.rotation, dest + 12 * i,
                                    q[i][0], q[i][1], q[i][2]);
                }
            } else if (kind == 4) {
                ip += 2;
            } else if (kind == 6) {
                /* Sine curve. No further words. */
            } else {
                return xf;
            }
            continue;
        }
        if (opcode == 13) {
            int count = word_at(w->data, w->size, ip);
            int dest = word_at(w->data, w->size, ip + 2);
            ip += 4;
            if (count <= 0 || dest < 0 || count > 400 ||
                (size_t)ip + (size_t)count * 6 > w->size)
                return xf;
            for (int i = 0; i < count; i++) {
                int x = obj_scale(word_at(w->data, w->size, ip));
                int y = obj_scale(word_at(w->data, w->size, ip + 2));
                int z = obj_scale(word_at(w->data, w->size, ip + 4));
                model_point(w, &xf.rotation, dest + 12 * i, x, y, z);
                ip += 6;
            }
            continue;
        }
        if (opcode == 14) {
            if (xf.depth < 16) {
                xf.stack[xf.depth][0] = xf.tx;
                xf.stack[xf.depth][1] = xf.ty;
                xf.stack[xf.depth][2] = xf.tz;
                xf.depth++;
            }
            continue;
        }
        if (opcode == 15) {
            if (xf.depth > 0) {
                xf.depth--;
                xf.tx = xf.stack[xf.depth][0];
                xf.ty = xf.stack[xf.depth][1];
                xf.tz = xf.stack[xf.depth][2];
            }
            continue;
        }
        if (opcode == 16) {
            int slot = word_at(w->data, w->size, ip);
            ip += 2;
            int x, y, z;
            slot_get(w, slot, &x, &y, &z);
            xf.tx = i16(xf.tx + x);
            xf.ty = i16(xf.ty + y);
            xf.tz = i16(xf.tz + z);
            continue;
        }
        if (opcode == 17) {
            ip += 4;
            continue;
        }
        /* 36 and 77 add the lit shade. 37 adds the shade of the
         * opposite normal. The next flat polygon draws that color.
         * The low byte of the second word is the unlit ramp index.
         * Shift 2 is opcode 77; 36 and 37 shift once. */
        if (opcode == 36 || opcode == 37 || opcode == 77) {
            int at = word_at(w->data, w->size, ip);
            int col = word_at(w->data, w->size, ip + 2);
            if (at < 0 || col < 0)
                return xf;
            w->flat_on = 1;
            w->flat_at = at;
            w->flat_shift = opcode == 77 ? 2 : 1;
            w->flat_neg = opcode == 37;
            w->color = col & 255;
            ip += 4;
            continue;
        }
        if (opcode == 26 || opcode == 27 || opcode == 40 || opcode == 78) {
            int count = word_at(w->data, w->size, ip);
            ip += 2;
            if (count <= 0 || count > 24 || (size_t)ip + (size_t)count * 2 > w->size)
                return xf;
            int pts[24 * 3];
            for (int i = 0; i < count; i++) {
                int slot = word_at(w->data, w->size, ip);
                ip += 2;
                int x, y, z;
                slot_get(w, slot, &x, &y, &z);
                pts[i * 3] = i16(x + xf.tx);
                pts[i * 3 + 1] = i16(y + xf.ty);
                pts[i * 3 + 2] = i16(z + xf.tz);
            }
            int face = w->color;
            int shade_at[24];
            int shift = 0;
            int bias = 0;
            int negate = 0;
            if (opcode == 40 || opcode == 78) {
                int header = word_at(w->data, w->size, ip);
                if (header < 0)
                    return xf;
                face = header >> 8;
                int extra = header & 15;
                ip += 2;
                if ((size_t)ip + (size_t)extra * 2 > w->size)
                    return xf;
                for (int s = 0; s < extra && s < 24; s++) {
                    shade_at[s] = word_at(w->data, w->size, ip);
                    ip += 2;
                }
                /* On every shipped polygon the low nibble equals the
                 * vertex count, and each word indexes opcode 38. */
                if (extra == count)
                    shift = opcode == 78 ? 2 : 1;
            } else if (w->flat_on) {
                face = w->color;
                for (int s = 0; s < count && s < 24; s++)
                    shade_at[s] = w->flat_at;
                shift = w->flat_shift;
                bias = 1;
                negate = w->flat_neg;
            }
            w->sided = 1;
            emit(w, face & 255, pts, count, shift ? shade_at : NULL, shift,
                 bias, negate, &xf.rotation);
            w->sided = 0;
            continue;
        }
        if (opcode == 28 || opcode == 81) {
            int slot = word_at(w->data, w->size, ip);
            int rad = word_at(w->data, w->size, ip + 2);
            ip += 4;
            if (slot < 0 || rad < 0)
                return xf;
            int x, y, z;
            slot_get(w, slot, &x, &y, &z);
            x = i16(x + xf.tx);
            y = i16(y + xf.ty);
            z = i16(z + xf.tz);
            int rr = radius_of(rad);
            /* Opcode 28 is a screen circle. Baking it on +Z makes a
             * tree crown a coin that vanishes edge-on. */
            if (opcode == 28) {
                emit_circle(w, x, y, z, rr, w->color);
            } else if (rr < 1) {
                emit_circle(w, x, y, z, 0, w->color);
            } else {
                int q[12] = {
                    x - rr, y - rr, z, x + rr, y - rr, z,
                    x + rr, y + rr, z, x - rr, y + rr, z,
                };
                emit(w, w->color, q, 4, NULL, 0, 0, 0, NULL);
            }
            continue;
        }
        if (opcode == 30) {
            int cs = word_at(w->data, w->size, ip);
            int rad = word_at(w->data, w->size, ip + 2);
            int as = word_at(w->data, w->size, ip + 4);
            ip += 6;
            if (cs < 0 || rad < 0 || as < 0)
                return xf;
            int x, y, z, ax, ay, az;
            slot_get(w, cs, &x, &y, &z);
            slot_get(w, as, &ax, &ay, &az);
            int dx = i16(ax - x), dy = i16(ay - y), dz = i16(az - z);
            int cx = i16(x + xf.tx), cy = i16(y + xf.ty), cz = i16(z + xf.tz);
            /* 1e4e builds the ellipse from the axis. A zero axis leaves
             * no ellipse, and 207c returns without drawing. Model 064a
             * near the stadium has two of these, 312 and 936 feet wide. */
            if (dx != 0 || dy != 0 || dz != 0)
                disc(w, cx, cy, cz, dx, dy, dz, radius_of(rad), w->color);
            continue;
        }
        if (opcode == 33 || opcode == MODEL_LINE_COLOR) {
            int shade = word_at(w->data, w->size, ip);
            if (shade < 0)
                return xf;
            if (opcode == 33) {
                w->color = shade & 255;
                w->flat_on = 0;
            } else {
                w->ink = shade & 255;
            }
            ip += 2;
            continue;
        }
        if (opcode == 38) {
            int dest = word_at(w->data, w->size, ip);
            int count = word_at(w->data, w->size, ip + 2);
            ip += 4;
            if (dest < 0 || count < 0 || count > 800)
                return xf;
            for (int s = 0; s < count; s++) {
                int x = word_at(w->data, w->size, ip);
                int y = word_at(w->data, w->size, ip + 2);
                int z = word_at(w->data, w->size, ip + 4);
                ip += 6;
                if (x < 0 || y < 0 || z < 0)
                    return xf;
                int at = dest + 2 * s;
                if (at < 0 || at >= NORMAL_SLOTS || !w->normal_set)
                    continue;
                w->normal_x[at] = (int16_t)i16(x);
                w->normal_y[at] = (int16_t)i16(y);
                w->normal_z[at] = (int16_t)i16(z);
                w->normal_set[at] = 1;
            }
            continue;
        }
        if (opcode == 48 || opcode == 49 || opcode == 50 ||
            opcode == 34 || opcode == 39) {
            int count = word_at(w->data, w->size, ip + 2);
            if (count < 0 || count > 800)
                return xf;
            /* Opcode 49 sets count facing flags from `first`, each
             * from the screen winding of three slots. */
            int first = word_at(w->data, w->size, ip);
            for (int i = 0; opcode == 49 && first >= 0 && i < count; i++) {
                int flag = first + i;
                if (flag >= FACING_FLAGS)
                    break;
                for (int k = 0; k < 3; k++) {
                    int x, y, z;
                    slot_get(w, word_at(w->data, w->size, ip + 4 + 6 * i + 2 * k), &x, &y, &z);
                    w->flag_pts[flag][k * 3] = i16(x + xf.tx);
                    w->flag_pts[flag][k * 3 + 1] = i16(y + xf.ty);
                    w->flag_pts[flag][k * 3 + 2] = i16(z + xf.tz);
                }
                w->flag_set[flag] = 1;
            }
            ip += 4 + 6 * count;
            continue;
        }
        if (opcode == MODEL_BILLBOARD_FRAMES || opcode == MODEL_BILLBOARD) {
            int slot = word_at(w->data, w->size, ip);
            int scale = word_at(w->data, w->size, ip + 2);
            if (slot < 0 || scale < 0)
                return xf;
            if (opcode == MODEL_BILLBOARD) {
                int sprite = word_at(w->data, w->size, ip + 4);
                if (sprite < 0)
                    return xf;
                emit_billboard(w, &xf, slot, scale, sprite);
                ip += 6;
            } else {
                int selector = word_at(w->data, w->size, ip + 4);
                int count = word_at(w->data, w->size, ip + 6);
                if (count < 0 || (size_t)ip + 8 + (size_t)count * 2 > w->size)
                    return xf;
                uint16_t phase = 0;
                model_parameter(w, selector, &phase);
                if (selector == MODEL_PARAM_PROPELLER_SPEED)
                    w->speed = (SpeedRange){phase, phase};
                if (count > 0) {
                    unsigned frame = ((uint32_t)phase * (unsigned)count) >> 16;
                    int sprite = word_at(w->data, w->size, ip + 8 + (int)frame * 2);
                    emit_billboard(w, &xf, slot, scale, sprite);
                }
                ip += 8 + 2 * count;
            }
            continue;
        }
        if (opcode == 45)
            return xf;
        if (opcode == 46) {
            int disp = word_at(w->data, w->size, ip);
            if (disp < 0)
                return xf;
            ip = ip + i16(disp);
            continue;
        }
        if (opcode == 47) {
            int disp = word_at(w->data, w->size, ip);
            if (disp < 0)
                return xf;
            xf = walk(w, ip + i16(disp), bx, dx, bp, xf);
            ip += 2;
            continue;
        }
        if (opcode == 42 || opcode == 43 || opcode == MODEL_BRANCH_PARAM_LE ||
            opcode == MODEL_BRANCH_PARAM_GE || opcode == 88) {
            int skip = (opcode == 42 || opcode == 43) ? 2 : 4;
            int disp = word_at(w->data, w->size, ip + skip);
            if (disp < 0)
                return xf;
            int taken = ip + skip + i16(disp);
            int other = ip + skip + 2;
            if (opcode == 88) {
                ip = taken;
                continue;
            }
            /* Opcode 42 runs the code up to `taken` when the flag faces
             * the eye. When that code ends by jumping over more, the
             * code it jumps over runs when the flag faces away. Each
             * side is walked under its own facing guard and the rest
             * runs once, unguarded. The tail keeps the state from
             * before the facing side, as the other branches do. */
            int front = opcode == 42 && i16(disp) > 0 && joins < 8 ?
                        facing_push(w, word_at(w->data, w->size, ip), 1) : 0;
            if (front) {
                int flag = word_at(w->data, w->size, ip);
                int end = taken, after = -1;
                if (word_at(w->data, w->size, taken - 4) == MODEL_STUB_SIZE * 46) {
                    int jump = word_at(w->data, w->size, taken - 2);
                    int target = jump < 0 ? -1 : taken - 2 + i16(jump);
                    if (target > taken) {
                        end = taken - 4;
                        after = target;
                    }
                }
                int color = w->color, ink = w->ink, flat_on = w->flat_on;
                int flat_at = w->flat_at, flat_shift = w->flat_shift, flat_neg = w->flat_neg;
                int outer = w->facing;
                int done = 0;
                w->facing = front;
                walk_branch(w, other, bx, dx, bp, xf, end, &done);
                w->facing = outer;
                w->color = color;
                w->ink = ink;
                w->flat_on = flat_on;
                w->flat_at = flat_at;
                w->flat_shift = flat_shift;
                w->flat_neg = flat_neg;
                int back = facing_push(w, flag, 0);
                /* The first branch can redefine the flag. Only reuse
                 * its result when the three points still match. */
                if (back && back - front <= UINT8_MAX) {
                    MeshFacing *a = &w->effects.facing[front - 1];
                    MeshFacing *b = &w->effects.facing[back - 1];
                    if (a->parent == b->parent && !memcmp(a->p, b->p, sizeof a->p))
                        b->opposite = (uint8_t)(back - front);
                }
                if (after >= 0 && done) {
                    join[joins] = after;
                    join_facing[joins++] = outer;
                    w->facing = back;
                } else if (!done) {
                    /* The facing side returned, so the rest of this
                     * routine is the side facing away. */
                    w->facing = back;
                }
                ip = taken;
                continue;
            }
            if (opcode == MODEL_BRANCH_PARAM_LE || opcode == MODEL_BRANCH_PARAM_GE) {
                uint16_t value;
                int selector = word_at(w->data, w->size, ip);
                int threshold = word_at(w->data, w->size, ip + 2);
                if (threshold < 0)
                    return xf;
                if (model_parameter(w, selector, &value) && w->runtime) {
                    int branch = opcode == MODEL_BRANCH_PARAM_LE ?
                                 value <= threshold : value >= threshold;
                    /* Speeds taking the same branches share geometry.
                     * Intersect the bounds from every executed test. */
                    if (selector == MODEL_PARAM_PROPELLER_SPEED) {
                        int cut = threshold + (opcode == MODEL_BRANCH_PARAM_LE);
                        if (value < cut && w->speed.hi >= cut)
                            w->speed.hi = (uint16_t)(cut - 1);
                        if (value >= cut && w->speed.lo < cut)
                            w->speed.lo = (uint16_t)cut;
                    }
                    ip = branch ? taken : other;
                    continue;
                }
            }
            int color = w->color;
            int ink = w->ink;
            int flat_on = w->flat_on;
            int flat_at = w->flat_at;
            int flat_shift = w->flat_shift;
            int flat_neg = w->flat_neg;
            Xform first = walk_branch(w, taken, bx, dx, bp, xf, stop, reached);
            w->color = color;
            w->ink = ink;
            w->flat_on = flat_on;
            w->flat_at = flat_at;
            w->flat_shift = flat_shift;
            w->flat_neg = flat_neg;
            Xform second = walk_branch(w, other, bx, dx, bp, xf, stop, reached);
            w->color = color;
            w->ink = ink;
            w->flat_on = flat_on;
            w->flat_at = flat_at;
            w->flat_shift = flat_shift;
            w->flat_neg = flat_neg;
            if (second.depth < first.depth ||
                (second.depth == first.depth && second.matrix_depth < first.matrix_depth))
                return second;
            return first;
        }
        if (opcode == 44) {
            int first = word_at(w->data, w->size, ip);
            int second = word_at(w->data, w->size, ip + 2);
            if (first < 0 || second < 0)
                return xf;
            xf = walk(w, ip + i16(first), bx, dx, bp, xf);
            xf = walk(w, ip + 2 + i16(second), bx, dx, bp, xf);
            ip += 6;
            continue;
        }
        if (opcode == 62) {
            int count = word_at(w->data, w->size, ip + 2);
            if (count < 0 || count > 64 ||
                (size_t)ip + 4 + (size_t)count * 2 > w->size)
                return xf;
            ip += 4 + 2 * count;
            continue;
        }
        if (opcode == MODEL_ROTATE_Y || opcode == MODEL_ROTATE_X ||
            opcode == MODEL_ROTATE_Z) {
            int selector = word_at(w->data, w->size, ip);
            if (selector < 0)
                return xf;
            uint16_t angle;
            if (model_parameter(w, selector, &angle) && w->runtime) {
                if (selector == MODEL_PARAM_PROPELLER_SPEED)
                    w->speed = (SpeedRange){angle, angle};
                rotate_matrix(&xf.rotation, opcode, angle);
            }
            ip += 2;
            continue;
        }
        if (opcode == MODEL_PUSH_MATRIX) {
            if (w->runtime) {
                if (xf.matrix_depth >= (int)(sizeof xf.matrices / sizeof xf.matrices[0]))
                    return xf;
                xf.matrices[xf.matrix_depth++] = xf.rotation;
            }
            continue;
        }
        if (opcode == MODEL_POP_MATRIX) {
            if (xf.matrix_depth > 0)
                xf.rotation = xf.matrices[--xf.matrix_depth];
            continue;
        }
        if (opcode == 12 || opcode == 24 || opcode == 25)
            continue;
        if (opcode == MODEL_LINE_START || opcode == MODEL_LINE_UNCLIPPED ||
            opcode == MODEL_LINE) {
            int slot = word_at(w->data, w->size, ip);
            if (slot < 0)
                return xf;
            if (opcode != MODEL_LINE_START)
                emit_line(w, &xf, xf.line_start, slot);
            xf.line_start = slot;
            ip += 2;
            continue;
        }
        if (opcode == 23) {
            ip += 2;
            continue;
        }
        if (opcode == 80) {
            int slot = word_at(w->data, w->size, ip);
            ip += 2;
            if (slot < 0)
                return xf;
            int x, y, z;
            slot_get(w, slot, &x, &y, &z);
            emit_circle(w, i16(x + xf.tx), i16(y + xf.ty), i16(z + xf.tz), 0, w->ink);
            continue;
        }
        return xf;
    }
    return xf;
}

static void grow_box(float lo[3], float hi[3], const float p[3])
{
    for (int k = 0; k < 3; k++) {
        lo[k] = fminf(lo[k], p[k]);
        hi[k] = fmaxf(hi[k], p[k]);
    }
}

static float mesh_radius(Mesh *mesh, const float *xyzrgb, int verts)
{
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    for (int i = 0; i < verts; i++)
        grow_box(lo, hi, xyzrgb + i * 6);
    for (int i = 0; i < mesh->line_verts; i++)
        grow_box(lo, hi, mesh->line_xyzrgb + i * 6);
    for (int i = 0; i < mesh->stroke_count; i++) {
        grow_box(lo, hi, mesh->strokes[i].a);
        grow_box(lo, hi, mesh->strokes[i].b);
    }
    if (lo[0] > hi[0])
        return 1.f;
    for (int k = 0; k < 3; k++)
        mesh->center[k] = (lo[k] + hi[k]) * 0.5f;
    float dx = hi[0] - lo[0], dy = hi[1] - lo[1], dz = hi[2] - lo[2];
    return fmaxf(1.f, 0.5f * sqrtf(dx * dx + dy * dy + dz * dz));
}

static int decode(const uint8_t *data, size_t size, const MeshRuntime *runtime,
                  unsigned *dependencies, SpeedRange *speed, Mesh *mesh)
{
    if (size < 16 || word_at(data, size, 0) != 0x000c)
        return 1;
    Walk w = {0};
    w.data = data;
    w.size = size;
    w.unit = mesh_unit((unsigned)data[6]);
    w.runtime = runtime;
    w.speed = (SpeedRange){0, UINT16_MAX};
    w.slots = calloc(SLOT_MAX, sizeof(Slot));
    /* Animated models can run this decoder every tick. Only clear validity
     * flags and slots. The walk writes each entry before advancing
     * seen_n or verts, even when it uses very little of the capacity. */
    w.seen = malloc(sizeof *w.seen);
    w.cap = 120000;
    w.out = malloc((size_t)w.cap * 6 * sizeof(float));
    w.light = malloc((size_t)w.cap * sizeof *w.light);
    w.normal_x = malloc(NORMAL_SLOTS * sizeof(int16_t));
    w.normal_y = malloc(NORMAL_SLOTS * sizeof(int16_t));
    w.normal_z = malloc(NORMAL_SLOTS * sizeof(int16_t));
    w.normal_set = calloc(NORMAL_SLOTS, 1);
    w.flag_pts = malloc(FACING_FLAGS * sizeof *w.flag_pts);
    w.flag_set = calloc(FACING_FLAGS, 1);
    if (!w.slots || !w.seen || !w.out || !w.light || !w.normal_x || !w.normal_y ||
        !w.normal_z || !w.normal_set || !w.flag_pts || !w.flag_set) {
        free(w.slots);
        free(w.seen);
        free(w.out);
        free(w.light);
        free(w.normal_x);
        free(w.normal_y);
        free(w.normal_z);
        free(w.normal_set);
        free(w.flag_pts);
        free(w.flag_set);
        return 0;
    }
    memset(w.seen->heads, 0, sizeof w.seen->heads);
    painter_prepare(&w);
    Xform xf = {.rotation = identity};
    walk(&w, 0x0a, 0, 0, 0, xf);
    free(w.changes);
    free(w.flag_pts);
    free(w.flag_set);
    free(w.slots);
    free(w.seen);
    free(w.normal_x);
    free(w.normal_y);
    free(w.normal_z);
    free(w.normal_set);
    *dependencies = w.runtime_dependencies;
    if (speed)
        *speed = w.speed;
    *mesh = w.effects;
    mesh->radius = mesh_radius(mesh, w.out, w.verts);
    if (!w.verts) {
        free(w.out);
        free(w.light);
        painter_free(&w);
        return 1;
    }
    painter_bucket(&w);
    float *trimmed = realloc(w.out, (size_t)w.verts * 6 * sizeof(float));
    mesh->xyzrgb = trimmed ? trimmed : w.out;
    mesh->verts = w.verts;
    memcpy(mesh->rank_verts, w.rank_verts, sizeof mesh->rank_verts);
    int lit = 0;
    if (w.light) {
        for (int i = 0; i < w.verts; i++) {
            if (w.light[i].shift || w.light[i].sided || w.light[i].facing) {
                lit = 1;
                break;
            }
        }
    }
    if (lit) {
        MeshLight *trimmed_light = realloc(w.light, (size_t)w.verts * sizeof(MeshLight));
        mesh->light = trimmed_light ? trimmed_light : w.light;
    } else {
        free(w.light);
    }
    painter_free(&w);
    return 1;
}

static int parse_rs(Archive *arc, uint8_t *data, size_t size)
{
    if (size < 8 || data[0] != 'R' || data[1] != 'S')
        return 0;
    uint32_t name_at = (uint32_t)data[4] | ((uint32_t)data[5] << 8) |
                       ((uint32_t)data[6] << 16) | ((uint32_t)data[7] << 24);
    if (name_at < 8 || name_at > size || (name_at - 8) % 4)
        return 0;
    int n = (int)((name_at - 8) / 4);
    if (n < 2)
        return 0;
    arc->offs = malloc((size_t)n * sizeof(uint32_t));
    if (!arc->offs)
        return 0;
    for (int i = 0; i < n; i++) {
        size_t at = 8 + (size_t)i * 4;
        arc->offs[i] = (uint32_t)data[at] | ((uint32_t)data[at + 1] << 8) |
                       ((uint32_t)data[at + 2] << 16) | ((uint32_t)data[at + 3] << 24);
    }
    arc->first_index_offset = name_at;
    arc->data = data;
    arc->size = size;
    arc->count = n - 1;
    return 1;
}

static void set_palette(const uint8_t *rgb)
{
    for (int c = 0; c < 240; c++)
        for (int i = 0; i < 3; i++)
            palette[c][i] = rgb[c * 3 + i] / 255.f;
    have_palette = 1;
}

static void free_mesh(Mesh *mesh)
{
    free(mesh->xyzrgb);
    free(mesh->line_xyzrgb);
    free(mesh->strokes);
    free(mesh->billboards);
    free(mesh->circles);
    free(mesh->light);
    free(mesh->facing);
}

/* Propeller programs draw moving parts amid stationary ones. The
 * rounded blade coordinates can even change the painter ranks of
 * later faces. Split the final, ranked mesh on demand, so none of
 * these dependencies need to be inferred from matrix pushes/pops.
 * Each layout holds one shared airframe. Only runs of records that
 * differ from its reference phase are stored for the other phases. */
enum { PROPELLER_PHASES = 256, ANIMATION_BUDGET = 8 * 1024 * 1024 };
static size_t animation_bytes;

typedef struct MovingPart {
    struct MovingPart *next;
    unsigned char *target;
    size_t bytes;
    unsigned char data[];
} MovingPart;

typedef struct Airframe {
    struct Airframe *next;
    SpeedRange speed;
    Mesh mesh;
    int reference, active;
    MovingPart *phases[PROPELLER_PHASES];
    uint8_t known[PROPELLER_PHASES];
} Airframe;

static void free_parts(MovingPart *part)
{
    while (part) {
        MovingPart *next = part->next;
        free(part);
        part = next;
    }
}

static void free_airframes(Airframe *body)
{
    while (body) {
        Airframe *next = body->next;
        for (int i = 0; i < PROPELLER_PHASES; i++)
            free_parts(body->phases[i]);
        free_mesh(&body->mesh);
        free(body);
        body = next;
    }
}

/* Swapping the active phase out restores the reference geometry.
 * This keeps the static records in place and needs no second copy
 * of the airframe. The returned mesh is borrowed until the next
 * lookup of this shape. */
static void swap_parts(MovingPart *part)
{
    for (; part; part = part->next) {
        unsigned char *target = part->target;
        unsigned char *data = part->data;
        size_t left = part->bytes;
        while (left) {
            unsigned char tmp[256];
            size_t n = left < sizeof tmp ? left : sizeof tmp;
            memcpy(tmp, target, n);
            memcpy(target, data, n);
            memcpy(data, tmp, n);
            target += n;
            data += n;
            left -= n;
        }
    }
}

static const Mesh *select_phase(Airframe *body, int phase)
{
    if (phase != body->active) {
        swap_parts(body->phases[body->active]);
        swap_parts(body->phases[phase]);
        body->active = phase;
    }
    return &body->mesh;
}

static const Mesh *cached_propeller(Cache *slot, MeshRuntime runtime)
{
    int phase = runtime.propeller_angle >> 8;
    for (Airframe *body = slot->airframes; body; body = body->next) {
        if (body->known[phase] && runtime.propeller_speed >= body->speed.lo &&
            runtime.propeller_speed <= body->speed.hi)
            return select_phase(body, phase);
    }
    return NULL;
}

typedef struct {
    unsigned char *base, *pose;
    int count;
    size_t stride, fields;
} MeshRecords;

/* Compare only the fields of each record, excluding trailing padding. */
static int save_parts(MeshRecords a, MovingPart **parts, size_t *available)
{
    size_t end = a.count * a.stride;
    for (size_t pos = 0; pos < end; ) {
        /* Most vertices and lights are stationary. Skip long equal
         * stretches a word at a time, stopping at a record boundary. */
        if (a.fields == a.stride) {
            size_t i = pos;
            while (end - i >= sizeof(uint64_t)) {
                uint64_t x, y;
                memcpy(&x, a.base + i, sizeof x);
                memcpy(&y, a.pose + i, sizeof y);
                if (x != y)
                    break;
                i += sizeof x;
            }
            pos = i - i % a.stride;
            if (pos == end)
                break;
        }
        if (!memcmp(a.base + pos, a.pose + pos, a.fields)) {
            pos += a.stride;
            continue;
        }
        size_t start = pos;
        do {
            pos += a.stride;
        } while (pos < end && memcmp(a.base + pos, a.pose + pos, a.fields));
        size_t bytes = pos - start;
        if (sizeof(MovingPart) + bytes > *available)
            return 0;
        MovingPart *part = malloc(sizeof *part + bytes);
        if (!part)
            return 0;
        *available -= sizeof *part + bytes;
        part->next = *parts;
        part->target = a.base + start;
        part->bytes = bytes;
        memcpy(part->data, a.pose + start, bytes);
        *parts = part;
    }
    return 1;
}

/* Take ownership on success. A full cache leaves the decoded mesh
 * intact for the caller's single-pose cache. */
static const Mesh *cache_propeller(Cache *slot, SpeedRange speed, int phase, Mesh *mesh)
{
    size_t available = ANIMATION_BUDGET - animation_bytes;
    if (available < sizeof(MovingPart))
        return NULL;
    Airframe *body = slot->airframes;
    for (; body; body = body->next) {
        const Mesh *m = &body->mesh;
        if (body->speed.lo == speed.lo && body->speed.hi == speed.hi &&
            !memcmp(m->rank_verts, mesh->rank_verts, sizeof m->rank_verts) &&
            m->verts == mesh->verts && !!m->light == !!mesh->light &&
            m->line_verts == mesh->line_verts && m->stroke_count == mesh->stroke_count &&
            m->circle_count == mesh->circle_count && m->billboard_count == mesh->billboard_count &&
            m->facing_count == mesh->facing_count)
            break;
    }
    Mesh *base = body ? &body->mesh : mesh;
#define RECORDS(field, count, size) \
    {(unsigned char *)base->field, (unsigned char *)mesh->field, count, size, size}
#define PADDED(field, count, type, last) \
    {(unsigned char *)base->field, (unsigned char *)mesh->field, count, sizeof(type), \
     offsetof(type, last) + sizeof(mesh->field->last)}
    MeshRecords arrays[] = {
        RECORDS(xyzrgb, mesh->verts, 6 * sizeof(float)),
        RECORDS(light, mesh->light ? mesh->verts : 0, sizeof(MeshLight)),
        RECORDS(line_xyzrgb, mesh->line_verts, 6 * sizeof(float)),
        PADDED(strokes, mesh->stroke_count, MeshStroke, rank),
        RECORDS(facing, mesh->facing_count, sizeof(MeshFacing)),
        RECORDS(circles, mesh->circle_count, sizeof(MeshCircle)),
        PADDED(billboards, mesh->billboard_count, MeshBillboard, sprite),
        RECORDS(center, 1, sizeof mesh->center),
        {(unsigned char *)&base->radius, (unsigned char *)&mesh->radius,
         1, sizeof(float), sizeof(float)},
    };
#undef PADDED
#undef RECORDS
    if (!body) {
        size_t bytes = sizeof *body;
        for (size_t i = 0; i < sizeof arrays / sizeof *arrays; i++)
            bytes += arrays[i].count * arrays[i].stride;
        if (bytes > available)
            return NULL;
        body = calloc(1, sizeof *body);
        if (!body)
            return NULL;
        animation_bytes += bytes;
        body->speed = speed;
        body->reference = body->active = phase;
        body->known[phase] = 1;
        body->mesh = *mesh;
        body->next = slot->airframes;
        slot->airframes = body;
        return &body->mesh;
    }

    select_phase(body, body->reference);
    MovingPart *parts = NULL;
    for (size_t i = 0; i < sizeof arrays / sizeof *arrays; i++) {
        if (!save_parts(arrays[i], &parts, &available)) {
            free_parts(parts);
            return NULL;
        }
    }
    animation_bytes = ANIMATION_BUDGET - available;
    body->phases[phase] = parts;
    body->known[phase] = 1;
    free_mesh(mesh);
    return select_phase(body, phase);
}

void mesh_set_pack(const FilmPack *pack)
{
    for (int i = 0; i < cache_count; i++) {
        free_mesh(&cache[i].mesh);
        free_mesh(&cache[i].animated);
        free_airframes(cache[i].airframes);
        cache[i] = (Cache){0};
    }
    animation_bytes = 0;
    cache_count = 0;
    film_pack = pack;
    have_palette = 0;
    if (pack) {
        size_t size;
        const uint8_t *data = film_pack_get(pack, 0x8042, &size);
        if (size == 722 && word_at(data, size, 0) == 720)
            set_palette(data + 2);
    }
}

void mesh_set_extra(const FilmPack *pack)
{
    extra_pack = pack;
}

void mesh_unload(void)
{
    mesh_set_pack(NULL);
    for (int i = 0; i < archive_count; i++) {
        free(archives[i].data);
        free(archives[i].offs);
        archives[i] = (Archive){0};
    }
    archive_count = 0;
}

static void load_palette(const uint8_t *data, size_t size)
{
    if (size < 8 || data[0] != 'R' || data[1] != 'S')
        return;
    uint32_t name_at = (uint32_t)data[4] | ((uint32_t)data[5] << 8) |
                       ((uint32_t)data[6] << 16) | ((uint32_t)data[7] << 24);
    if (name_at < 8 || name_at > size)
        return;
    int n = (int)((name_at - 8) / 4);
    for (int i = 0; i + 1 < n; i++) {
        size_t at = 8 + (size_t)i * 4;
        uint32_t a = (uint32_t)data[at] | ((uint32_t)data[at + 1] << 8) |
                     ((uint32_t)data[at + 2] << 16) | ((uint32_t)data[at + 3] << 24);
        uint32_t b = (uint32_t)data[at + 4] | ((uint32_t)data[at + 5] << 8) |
                     ((uint32_t)data[at + 6] << 16) | ((uint32_t)data[at + 7] << 24);
        if (b < a || b > size || b - a != 722)
            continue;
        if (data[a] != 0xd0 || data[a + 1] != 0x02)
            continue;
        set_palette(data + a + 2);
        return;
    }
}

static const char *archive_name(unsigned id)
{
    static const struct {
        unsigned id;
        const char *name;
    } names[] = {
        {GAME_ARCHIVE, "GAME.RES"}, {FASTSPR_ARCHIVE, "FASTSPR.RES"},
        {0x7f, "PLANES.RES"},   {0x3a, "PRODTOOL.RES"}, {0x41, "VEHICLES.RES"},
        {0x40, "STRUCTUR.RES"}, {0x3b, "ACTORS.RES"},   {0x3c, "LETTERS.RES"},
        {0x3d, "MARKERS.RES"},  {0x3e, "MILITARY.RES"}, {0x3f, "MISCELLA.RES"},
        {0x02, "SCENERY1.RES"}, {0x03, "SCENERY2.RES"}, {0x04, "SCENERY3.RES"},
        {0x05, "SCENERY4.RES"}, {0x06, "SCENERY5.RES"}, {0x07, "SCENERY6.RES"},
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (names[i].id == id)
            return names[i].name;
    return NULL;
}

int mesh_load(const char *res_dir)
{
    if (!res_dir || archive_count)
        return archive_count ? 0 : -1;
    char path[1024];
    snprintf(path, sizeof path, "%s/SPRITES.RES", res_dir);
    FILE *pal = fopen(path, "rb");
    if (pal) {
        fseek(pal, 0, SEEK_END);
        long n = ftell(pal);
        rewind(pal);
        if (n > 0 && n < 8000000) {
            uint8_t *data = malloc((size_t)n);
            if (data && fread(data, 1, (size_t)n, pal) == (size_t)n)
                load_palette(data, (size_t)n);
            free(data);
        }
        fclose(pal);
    }
    for (unsigned id = 0; id < 256 && archive_count < 24; id++) {
        const char *name = archive_name(id);
        if (!name)
            continue;
        snprintf(path, sizeof path, "%s/%s", res_dir, name);
        FILE *file = fopen(path, "rb");
        if (!file)
            continue;
        fseek(file, 0, SEEK_END);
        long n = ftell(file);
        rewind(file);
        if (n <= 0 || n > 20000000) {
            fclose(file);
            continue;
        }
        uint8_t *data = malloc((size_t)n);
        if (!data || fread(data, 1, (size_t)n, file) != (size_t)n) {
            free(data);
            fclose(file);
            continue;
        }
        fclose(file);
        Archive *arc = &archives[archive_count];
        arc->id = id;
        if (!parse_rs(arc, data, (size_t)n)) {
            free(data);
            continue;
        }
        archive_count++;
    }
    return archive_count ? 0 : -1;
}

/* 1000:d53 treats the RS offset table as the model directory.
 * Model 0 is the directory. Model 1 is usually the name table,
 * but GAME and FASTSPR store a drawable resource there. Model
 * N (N >= 2) is RS member N-2. */
static const uint8_t *archive_bytes(unsigned shape, size_t *size)
{
    *size = 0;
    unsigned id = shape >> 8;
    unsigned index = shape & 0xff;
    if (index < 1)
        return NULL;
    for (int i = 0; i < archive_count; i++) {
        if (archives[i].id != id || index > (unsigned)archives[i].count + 1)
            continue;
        uint32_t a = index == 1 ? archives[i].first_index_offset : archives[i].offs[index - 2];
        uint32_t b = archives[i].offs[index - 1];
        if (b < a || b > archives[i].size)
            return NULL;
        *size = b - a;
        return archives[i].data + a;
    }
    return NULL;
}

static const uint8_t *shape_bytes(unsigned shape, size_t *size)
{
    *size = 0;
    if (shape > UINT16_MAX)
        return NULL;
    if (film_pack)
        return film_pack_get(film_pack, shape, size);
    const uint8_t *data = archive_bytes(shape, size);
    return data || !extra_pack ? data : film_pack_get(extra_pack, shape, size);
}

int mesh_bitmap(uint16_t sprite, MeshBitmap *bitmap)
{
    if ((sprite >> 8) != FASTSPR_ARCHIVE)
        return 0;
    size_t size;
    const uint8_t *data = shape_bytes(sprite, &size);
    const size_t header_size = 6;
    if (!data || size < header_size)
        return 0;
    int width = word_at(data, size, 0);
    int height = word_at(data, size, 2);
    if (width < 1 || width > 320 || height < 1 || height > 200 ||
        size != header_size + (size_t)width * height)
        return 0;
    *bitmap = (MeshBitmap){width, height, data + header_size};
    return 1;
}

static int mesh_has_geometry(const Mesh *mesh)
{
    return mesh->verts || mesh->line_verts || mesh->stroke_count || mesh->billboard_count ||
           mesh->circle_count;
}

static Cache *mesh_cache(unsigned shape)
{
    for (int i = 0; i < cache_count; i++)
        if (cache[i].shape == shape)
            return &cache[i];
    if (cache_count >= MESH_CACHE)
        return NULL;
    size_t size = 0;
    const uint8_t *bytes = shape_bytes(shape, &size);
    Cache *slot = &cache[cache_count];
    if (bytes && !decode(bytes, size, NULL, &slot->runtime_dependencies, NULL, &slot->mesh))
        return NULL;
    cache_count++;
    slot->shape = shape;
    return slot;
}

const Mesh *mesh_shape(unsigned shape)
{
    const Cache *slot = mesh_cache(shape);
    return slot && mesh_has_geometry(&slot->mesh) ? &slot->mesh : NULL;
}

const Mesh *mesh_shape_at(unsigned shape, MeshRuntime runtime)
{
    Cache *slot = mesh_cache(shape);
    if (!slot || !slot->runtime_dependencies)
        return slot && mesh_has_geometry(&slot->mesh) ? &slot->mesh : NULL;
    /* Film and live playback both supply an eight-bit phase in the
     * high byte. Never alias a finer angle with a recorded phase. */
    int recorded_phase = !(runtime.propeller_angle & 255);
    if (recorded_phase) {
        const Mesh *pose = cached_propeller(slot, runtime);
        if (pose)
            return pose;
    }
    unsigned used = slot->animated_dependencies;
    MeshRuntime previous = slot->runtime;
    if (!slot->animated_valid ||
        ((used & USE_PROPELLER_SPEED) && previous.propeller_speed != runtime.propeller_speed) ||
        ((used & USE_PROPELLER_ANGLE) && previous.propeller_angle != runtime.propeller_angle) ||
        ((used & USE_GEAR_ANGLE) && previous.gear_angle != runtime.gear_angle) ||
        ((used & USE_OBJECT_PARAMETER) && previous.object_parameter != runtime.object_parameter) ||
        ((used & USE_SCENE_TIME) && previous.scene_time != runtime.scene_time)) {
        size_t size;
        const uint8_t *bytes = shape_bytes(shape, &size);
        Mesh mesh = {0};
        unsigned dependencies = 0;
        SpeedRange speed = {0};
        if (!bytes || !decode(bytes, size, &runtime, &dependencies, &speed, &mesh))
            return mesh_has_geometry(&slot->mesh) ? &slot->mesh : NULL;
        /* Only the phase and the selected speed interval may affect
         * these meshes. Keep the single-pose path for other programs. */
        if (recorded_phase && speed.lo < speed.hi && (dependencies & USE_PROPELLER_ANGLE) &&
            !(dependencies & ~(USE_PROPELLER_ANGLE | USE_PROPELLER_SPEED)) &&
            mesh_has_geometry(&mesh)) {
            const Mesh *pose = cache_propeller(slot, speed, runtime.propeller_angle >> 8, &mesh);
            if (pose)
                return pose;
        }
        free_mesh(&slot->animated);
        slot->animated = mesh;
        slot->animated_dependencies = dependencies;
        slot->runtime = runtime;
        slot->animated_valid = 1;
    }
    return mesh_has_geometry(&slot->animated) ? &slot->animated : NULL;
}

int mesh_shape_ids(unsigned *ids, int cap)
{
    int n = 0;
    if (film_pack) {
        for (int i = 0; i < film_pack_count(film_pack); i++) {
            unsigned key = film_pack_key(film_pack, i);
            if (key >= 0x8000 || key >> 8 == FASTSPR_ARCHIVE)
                continue;
            if (n < cap)
                ids[n] = key;
            n++;
        }
        return n;
    }
    for (int a = 0; a < archive_count; a++)
        for (int index = 2; index <= archives[a].count + 1; index++) {
            if (n < cap)
                ids[n] = (archives[a].id << 8) | (unsigned)index;
            n++;
        }
    return n;
}

const char *mesh_archive_file(unsigned shape)
{
    for (int a = 0; a < archive_count; a++)
        if (archives[a].id == shape >> 8)
            return archive_name(shape >> 8);
    return NULL;
}

/* The library archives store a title, such as "Planes", then one
 * name per model index from 2 on. PLANES.RES names only its first 55
 * models. The scenery archives store other data there. Finds entry
 * `want` of a table of printable strings. Entry 0 is the title. */
static int name_entry(unsigned shape, int want, char *out, size_t size)
{
    if (!out || !size)
        return 0;
    out[0] = 0;
    for (int a = 0; a < archive_count; a++) {
        const Archive *arc = &archives[a];
        if (arc->id != shape >> 8)
            continue;
        if (arc->offs[0] < arc->first_index_offset || arc->offs[0] > arc->size)
            return 0;
        const uint8_t *end = arc->data + arc->offs[0];
        int names = 0;
        const uint8_t *found = NULL;
        size_t found_len = 0;
        for (const uint8_t *q = arc->data + arc->first_index_offset; q < end;) {
            const uint8_t *z = memchr(q, 0, (size_t)(end - q));
            size_t len = z ? (size_t)(z - q) : (size_t)(end - q);
            if (!len && z && z + 1 == end)
                break;
            if (!len)
                return 0;
            for (size_t i = 0; i < len; i++)
                if (q[i] < 32 || q[i] > 126)
                    return 0;
            if (names == want) {
                found = q;
                found_len = len;
            }
            names++;
            q += len + 1;
        }
        if (names < 2 || names > arc->count + 1 || !found)
            return 0;
        if (found_len >= size)
            found_len = size - 1;
        memcpy(out, found, found_len);
        out[found_len] = 0;
        return 1;
    }
    return 0;
}

int mesh_shape_group(unsigned shape, char *out, size_t size)
{
    return name_entry(shape, 0, out, size);
}

int mesh_shape_name(unsigned shape, char *out, size_t size)
{
    unsigned index = shape & 0xff;
    if (index < 2) {
        if (out && size)
            out[0] = 0;
        return 0;
    }
    return name_entry(shape, (int)index - 1, out, size);
}

int mesh_color(int index, float rgb[3])
{
    if (!have_palette || !rgb || index < 0 || index > 239)
        return 0;
    rgb[0] = palette[index][0];
    rgb[1] = palette[index][1];
    rgb[2] = palette[index][2];
    return 1;
}

int mesh_vertex_color(int index, float rgb[3])
{
    if (index >= MESH_TIME_FIRST && index <= MESH_TIME_LAST) {
        rgb[0] = MESH_TIME_TAG;
        rgb[1] = (float)(index - MESH_TIME_FIRST);
        rgb[2] = 0.f;
        return 1;
    }
    if (!have_palette || index < 0 || index > 255)
        return 0;
    rgb[0] = palette[index][0];
    rgb[1] = palette[index][1];
    rgb[2] = palette[index][2];
    return 1;
}

/* 77e0: neg the header word, sar by CL, then shl the same word by
 * (16 - CL). CL is masked to 5 bits, as on an 80286. A shift of 0 and
 * a word of 8 produces -524288, which is -80 feet of world-down.
 * The word is file offset 4 (ES:6) and the shift is file byte 6
 * (ES:8), because d53 reads the resource at ES:2. */
static int32_t model_y_bias(int16_t word, unsigned shift)
{
    uint16_t bx = (uint16_t)(-(int)word);
    unsigned cl = shift & 0xff;
    unsigned sar_n = cl & 31;
    int16_t dx = (int16_t)bx;
    if (sar_n >= 16)
        dx = dx < 0 ? -1 : 0;
    else if (sar_n)
        dx = (int16_t)(dx >> sar_n);
    cl = (cl - 0x10) & 0xff;
    cl = (-cl) & 0xff;
    unsigned shl_n = cl & 31;
    uint16_t low = shl_n >= 16 ? 0 : (uint16_t)(bx << shl_n);
    return ((int32_t)dx << 16) | low;
}

int32_t mesh_y_bias(unsigned shape)
{
    size_t size = 0;
    const uint8_t *data = shape_bytes(shape, &size);
    if (!data || size < 10 || word_at(data, size, 0) != 0x000c)
        return 0;
    return model_y_bias((int16_t)word_at(data, size, 4), data[6]);
}
