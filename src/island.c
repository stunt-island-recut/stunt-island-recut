/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

/* The static island is a node tree in STUNT.EXE's stack segment.
 * Loaded at segment 1000h, SS is 3E3Ah and the bytes sit at image
 * offset 2E3A0h. [bp+0] is twice the node type (jmp [bx+2e2e]).
 * A terrain patch's near pointers are offsets in the renderer data
 * segment (318bh, image 218B0h). The int16 at record +4, +6, +8 and
 * the tree's translation words are 10-foot units, the high half of a
 * world coordinate. Scenery is a RES model at the accumulated
 * translation, with no per-instance rotation. The same subtree is
 * reached from many translations, so a node is marked only while it
 * is on the walk stack. */

#include "island.h"

#include "mesh.h"
#include "mz.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define IMAGE_CAP (512 * 1024)
#define VERT_MAX 2000000
#ifdef __EMSCRIPTEN__
enum { DETAIL_PIXELS = 6 };
#else
enum { DETAIL_PIXELS = 0 };
#endif
/* Past this distance a model is a speck even at the flight zoom.
 * Nearer models fill the vertex budget first. */
#define VIEW_RADIUS 40000.f
/* The selection holds while the eye stays this close to where it was
 * made. A model at the edge of VIEW_RADIUS comes and goes a few
 * frames late, which a speck that far away does not show. */
#define RESELECT_DISTANCE 200.f
static int select_valid;

/* Thousands of placements can share the same tree or building. Cache
 * the vertex cost and the distant crown once per archive member. */
typedef struct {
    const Mesh *mesh;
    int cost;
    MeshCircle cluster;
    SceneryModelCache cache;
} SceneryModel;

static SceneryModel *models[256];

typedef struct {
    float x, y, z;
    SceneryModel *model;
    ScenerySlot slot;
    uint16_t shape;
    /* 1 for a flat model on the terrain, such as a field, 0 for any
     * other, -1 until island_select first needs it. */
    int8_t decal;
} Instance;

static Instance *instances;
static int instance_count, instance_cap;

typedef struct {
    float distance; /* Squared, from the eye. */
    int cost;
    Instance *item;
} Candidate;

static Candidate *selected;
static int *selection_order;
static int selected_count;

/* A sphere can stand in for a whole run of placements, including
 * nested spheres. Keep the detailed list intact for the map and model
 * viewer. The alternatives are in preorder, outermost first. */
typedef struct {
    Instance model;
    int first, end;
    float radius, detail;
} Lod;

static Lod *lods;
static int lod_count, lod_cap;

static float *terrain;
static int terrain_count;
static int terrain_cap;
static float *visible;
static int visible_cap;

typedef struct {
    int16_t nx, ny, nz;
    uint32_t d;
    int begin;
    int count;
    int rank;
} Patch;

static Patch *patches;
static int patch_count;
static int patch_cap;
/* The game paints the patches in tree order, so an airfield or a
 * field drawn on the plane of an earlier patch covers it. */
static MeshPainter terrain_painter;

static int ensure_buf(float **buf, int *count, int *cap, int extra)
{
    if (extra < 0 || *count > VERT_MAX - extra)
        return 0;
    if (*count + extra <= *cap)
        return 1;
    int next = *cap ? *cap * 2 : 4096;
    while (next < *count + extra && next < VERT_MAX)
        next *= 2;
    if (next > VERT_MAX)
        next = VERT_MAX;
    if (next < *count + extra)
        return 0;
    float *grown = realloc(*buf, (size_t)next * 6 * sizeof(float));
    if (!grown)
        return 0;
    *buf = grown;
    *cap = next;
    return 1;
}

static void put(float *buf, int *count, float x, float y, float z, float r, float g, float b)
{
    float *v = &buf[*count * 6];
    v[0] = x;
    v[1] = y;
    v[2] = z;
    v[3] = r;
    v[4] = g;
    v[5] = b;
    (*count)++;
}

static uint16_t u16_at(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static int16_t s16_at(const uint8_t *p)
{
    return (int16_t)u16_at(p);
}

typedef struct {
    const uint8_t *base;
    size_t size;
    const uint8_t *image;
    size_t image_size;
    size_t vertex_base;
    uint8_t *seen;
    int32_t tx, ty, tz;
    int depth;
} Walk;

static void walk(Walk *w, unsigned off);

static void walk_child(Walk *w, unsigned child)
{
    /* Offset 0 is the root. A child of 0 means there is no child. */
    if (child)
        walk(w, child);
}

static void emit_terrain(Walk *w, unsigned off)
{
    if (off + 0x14 > w->size)
        return;
    int color = u16_at(w->base + off + 0x0e);
    int count = u16_at(w->base + off + 0x10);
    if (color == 0 || count < 3 || count > 12)
        return;
    if (off + 0x12 + (unsigned)count * 2 > w->size)
        return;
    float xyz[12][3];
    int raw[12 * 3];
    for (int i = 0; i < count; i++) {
        /* 3ce3 loads the pointer from SS, then reads the record with
         * DS = the renderer segment. Offset 0 is the first vertex. */
        unsigned ptr = u16_at(w->base + off + 0x12 + (unsigned)i * 2);
        size_t at = w->vertex_base + ptr;
        if (at + 10 > w->image_size)
            return;
        int vx = s16_at(w->image + at + 4);
        int vy = s16_at(w->image + at + 6);
        int vz = s16_at(w->image + at + 8);
        raw[i * 3] = vx;
        raw[i * 3 + 1] = vy;
        raw[i * 3 + 2] = vz;
        xyz[i][0] = (float)vx * 10.f + 100000.f;
        xyz[i][1] = (float)-vy * 10.f;
        xyz[i][2] = (float)vz * 10.f + 100000.f;
    }
    float rgb[3] = {0.55f, 0.62f, 0.48f};
    mesh_vertex_color(color & 0xff, rgb);
    int begin = terrain_count;
    int tris = count - 2;
    if (!ensure_buf(&terrain, &terrain_count, &terrain_cap, tris * 3))
        return;
    for (int i = 1; i < count - 1; i++) {
        const int tri[3] = {0, i, i + 1};
        for (int k = 0; k < 3; k++)
            put(terrain, &terrain_count, xyz[tri[k]][0], xyz[tri[k]][1], xyz[tri[k]][2],
                rgb[0], rgb[1], rgb[2]);
    }
    if (patch_count >= patch_cap) {
        int next = patch_cap ? patch_cap * 2 : 64;
        Patch *grown = realloc(patches, (size_t)next * sizeof(Patch));
        if (!grown)
            return;
        patches = grown;
        patch_cap = next;
    }
    /* 7986 draws the patch only when normal·eye_high − d < 0. */
    Patch *patch = &patches[patch_count++];
    patch->nx = s16_at(w->base + off + 4);
    patch->ny = s16_at(w->base + off + 6);
    patch->nz = s16_at(w->base + off + 8);
    patch->d = (uint32_t)u16_at(w->base + off + 0x0a) |
               ((uint32_t)u16_at(w->base + off + 0x0c) << 16);
    patch->begin = begin;
    patch->count = terrain_count - begin;
    patch->rank = mesh_painter_rank(&terrain_painter, raw, count);
}

static MeshBillboard *scenery_billboards;
static int scenery_billboard_count;
static int scenery_billboard_cap;
static MeshCircle *scenery_circles;
static int scenery_circle_count;
static int scenery_circle_cap;

static SceneryModel *scenery_model(uint16_t shape);

static void place(Instance *item, const Walk *w, unsigned shape, SceneryModel *model)
{
    int64_t world_y = ((int64_t)w->ty * 65536) + mesh_y_bias(shape);
    item->x = (float)w->tx * 10.f + 100000.f;
    item->y = -(float)world_y / 6553.6f;
    item->z = (float)w->tz * 10.f + 100000.f;
    item->model = model;
    item->slot = (ScenerySlot){0};
    item->shape = (uint16_t)shape;
    item->decal = -1;
}

static void emit_model(Walk *w, unsigned shape)
{
    SceneryModel *model = scenery_model(shape);
    if (!model)
        return;
    if (instance_count >= instance_cap) {
        int next = instance_cap ? instance_cap * 2 : 4096;
        Instance *grown = realloc(instances, (size_t)next * sizeof *grown);
        if (!grown)
            return;
        instances = grown;
        instance_cap = next;
    }
    place(&instances[instance_count++], w, shape, model);
}

/* Browser playback uses the island's own lower detail meshes. Keep
 * polygonal models at the last level instead of reducing a whole
 * group to a line or dropping it altogether. */
static void walk_sphere(Walk *w, unsigned off)
{
    int child = u16_at(w->base + off + 8);
    unsigned shape = u16_at(w->base + off + 2);
    SceneryModel *model = DETAIL_PIXELS > 0 && shape ? scenery_model(shape) : NULL;
    if (model && model->mesh->verts) {
        if (lod_count == lod_cap) {
            int next = lod_cap ? lod_cap * 2 : 4096;
            Lod *grown = realloc(lods, (size_t)next * sizeof *grown);
            if (!grown) {
                walk_child(w, child);
                return;
            }
            lods = grown;
            lod_cap = next;
        }
        int index = lod_count++;
        Lod *lod = &lods[index];
        place(&lod->model, w, shape, model);
        lod->first = instance_count;
        lod->radius = 10.f * u16_at(w->base + off + 4);
        lod->detail = 10.f * u16_at(w->base + off + 6);
        walk_child(w, child);
        /* The child may have grown the array. */
        lods[index].end = instance_count;
        return;
    }
    walk_child(w, child);
}

static void walk(Walk *w, unsigned off)
{
    if ((off & 1) || off + 2 > w->size || w->seen[off] || w->depth >= 128)
        return;
    w->seen[off] = 1;
    unsigned type = u16_at(w->base + off);
    w->depth++;
    switch (type) {
    case 0:
        if (off + 10 <= w->size) {
            int32_t sx = w->tx, sy = w->ty, sz = w->tz;
            w->tx += s16_at(w->base + off + 2);
            w->ty += s16_at(w->base + off + 4);
            w->tz += s16_at(w->base + off + 6);
            walk_child(w, u16_at(w->base + off + 8));
            w->tx = sx;
            w->ty = sy;
            w->tz = sz;
        }
        break;
    case 2:
        if (off + 10 <= w->size)
            walk_sphere(w, off);
        break;
    case 4:
        if (off + 6 <= w->size) {
            walk_child(w, u16_at(w->base + off + 2));
            walk_child(w, u16_at(w->base + off + 4));
        }
        break;
    case 6:
    case 8:
    case 16:
    case 18:
        if (off + 6 <= w->size) {
            walk_child(w, u16_at(w->base + off + 2));
            walk_child(w, u16_at(w->base + off + 4));
        }
        break;
    case 10:
        if (off + 4 <= w->size) {
            unsigned shape = u16_at(w->base + off + 2);
            if (shape)
                emit_model(w, shape);
        }
        break;
    case 12:
        if (off + 16 <= w->size) {
            walk_child(w, u16_at(w->base + off + 0x0c));
            walk_child(w, u16_at(w->base + off + 0x0e));
        }
        break;
    case 14:
        emit_terrain(w, off);
        if (off + 4 <= w->size)
            walk_child(w, u16_at(w->base + off + 2));
        break;
    case 20: {
        unsigned p = off + 2;
        while (p + 6 <= w->size) {
            unsigned child = u16_at(w->base + p);
            if (child)
                walk(w, child);
            if (u16_at(w->base + p + 4) == 0) {
                walk_child(w, u16_at(w->base + p + 2));
                break;
            }
            p += 2;
        }
        break;
    }
    case 22:
        if (off + 8 <= w->size) {
            int32_t sx = w->tx, sz = w->tz;
            w->tx += s16_at(w->base + off + 2);
            w->tz += s16_at(w->base + off + 4);
            walk_child(w, u16_at(w->base + off + 6));
            w->tx = sx;
            w->tz = sz;
        }
        break;
    default:
        break;
    }
    w->depth--;
    w->seen[off] = 0;
}

/* 1f59:3ce3 begins mov ax, <renderer DS> / mov ds, ax / lodsw es: / push ax / mov di, 4450h. */
static size_t find_vertex_base(const uint8_t *image, size_t size)
{
    const uint8_t sig[] = {0x8e, 0xd8, 0x26, 0xad, 0x50, 0xbf, 0x50, 0x44};
    for (size_t i = 3; i + sizeof sig <= size; i++) {
        if (image[i - 3] != 0xb8 || memcmp(image + i, sig, sizeof sig) != 0)
            continue;
        unsigned seg = (unsigned)image[i - 2] | ((unsigned)image[i - 1] << 8);
        if (seg < 0x1000)
            return (size_t)-1;
        return (size_t)(seg - 0x1000) * 16;
    }
    return (size_t)-1;
}

static size_t find_world(const uint8_t *image, size_t size, uint16_t ss)
{
    if (ss >= 0x1000) {
        size_t off = (size_t)(ss - 0x1000) * 16;
        if (off + 2 <= size && image[off] == 0x04 && image[off + 1] == 0x00)
            return off;
    }
    const uint8_t sig[] = {0x04, 0x00, 0x06, 0x00, 0x22, 0x06};
    for (size_t i = 0; i + sizeof sig <= size; i++) {
        if (memcmp(image + i, sig, sizeof sig) == 0)
            return i;
    }
    return (size_t)-1;
}

int island_load_exe(const char *exe_path)
{
    FILE *file = fopen(exe_path, "rb");
    if (!file)
        return -1;
    if (fseek(file, 0, SEEK_END)) {
        fclose(file);
        return 1;
    }
    long length = ftell(file);
    if (length <= 0 || length > 20000000) {
        fclose(file);
        return 1;
    }
    rewind(file);
    uint8_t *packed = malloc((size_t)length);
    if (!packed || fread(packed, 1, (size_t)length, file) != (size_t)length) {
        free(packed);
        fclose(file);
        return 1;
    }
    fclose(file);

    uint8_t *image = malloc(IMAGE_CAP);
    if (!image) {
        free(packed);
        return 1;
    }
    MzEntry entry;
    const char *err = mz_load_lz91(packed, (size_t)length, 0x1000, image, IMAGE_CAP, &entry);
    free(packed);
    if (err) {
        fprintf(stderr, "stunt-film: %s\n", err);
        free(image);
        return 1;
    }
    int result = island_load_image(image, entry.image_size, entry.ss);
    free(image);
    return result;
}

void island_reset(void)
{
    for (int i = 0; i < 256; i++) {
        for (int j = 0; models[i] && j < 256; j++)
            free(models[i][j].cache.runs);
        free(models[i]);
        models[i] = NULL;
    }
    free(lods);
    lods = NULL;
    lod_count = lod_cap = 0;
    free(selection_order);
    selection_order = NULL;
    free(selected);
    selected = NULL;
    selected_count = 0;
    free(scenery_billboards);
    scenery_billboards = NULL;
    scenery_billboard_count = scenery_billboard_cap = 0;
    free(scenery_circles);
    scenery_circles = NULL;
    scenery_circle_count = scenery_circle_cap = 0;
    instance_count = 0;
    select_valid = 0;
    free(terrain);
    free(visible);
    free(patches);
    terrain = visible = NULL;
    terrain_count = 0;
    terrain_cap = visible_cap = 0;
    patches = NULL;
    patch_count = patch_cap = 0;
}

int island_load_image(const uint8_t *image, size_t size, uint16_t ss)
{
    size_t world = find_world(image, size, ss);
    size_t vertex_base = find_vertex_base(image, size);
    if (world == (size_t)-1 || vertex_base == (size_t)-1 ||
        world + 2 > size || vertex_base >= size ||
        u16_at(image + world) != 0x0004) {
        return 1;
    }
    size_t span = size - world;
    uint8_t *seen = calloc(span, 1);
    if (!seen) {
        return 1;
    }
    island_reset();
    Walk walk_state = {
        .base = image + world,
        .size = span,
        .image = image,
        .image_size = size,
        .vertex_base = vertex_base,
        .seen = seen,
    };
    walk(&walk_state, 0);
    mesh_painter_clear(&terrain_painter);
    free(seen);
    return (instance_count || terrain_count) ? 0 : 1;
}

static float select_eye[3], select_pixel;

/* Squared distances are nonnegative, so their IEEE 754 bit patterns
 * sort in numeric order. Four stable byte passes on indices preserve
 * tree order at equal distances without moving the candidates. */
static unsigned distance_byte(int index, int shift)
{
    uint32_t bits;
    memcpy(&bits, &selected[index].distance, sizeof bits);
    return (bits >> shift) & 255;
}

static void limit_selection(void)
{
    int *order = selection_order;
    int *scratch = order + selected_count;
    for (int i = 0; i < selected_count; i++)
        order[i] = i;
    for (int shift = 0; shift < 32; shift += 8) {
        int start[256] = {0};
        for (int i = 0; i < selected_count; i++)
            start[distance_byte(order[i], shift)]++;
        int next = 0;
        for (int i = 0; i < 256; i++) {
            int n = start[i];
            start[i] = next;
            next += n;
        }
        for (int i = 0; i < selected_count; i++) {
            int index = order[i];
            scratch[start[distance_byte(index, shift)]++] = index;
        }
        int *swap = order;
        order = scratch;
        scratch = swap;
    }

    /* A smaller, more distant model can still fit after a rejection.
     * Mark the rejects, then compact once in original paint order. */
    int budget = VERT_MAX;
    for (int i = 0; i < selected_count; i++) {
        Candidate *c = &selected[order[i]];
        if (c->cost > budget)
            c->cost = -1;
        else
            budget -= c->cost;
    }
    int keep = 0;
    for (int i = 0; i < selected_count; i++)
        if (selected[i].cost >= 0)
            selected[keep++] = selected[i];
    selected_count = keep;
}

/* The game inserts an object's shadow into the world tree, so a
 * field or a pad painted before it lies under the shadow. A model
 * whose polygons are all within a foot of one height, at most two
 * feet off the terrain under it, counts as such a decal. A flat roof
 * on a building does not. */
static int is_decal(const Instance *item, const Mesh *mesh)
{
    if (!mesh->verts)
        return 0;
    float lo = mesh->xyzrgb[1], hi = lo;
    for (int i = 1; i < mesh->verts; i++) {
        float y = mesh->xyzrgb[i * 6 + 1];
        if (y < lo)
            lo = y;
        if (y > hi)
            hi = y;
    }
    if (hi - lo > 1.f)
        return 0;
    float base = item->y + lo;
    float ground;
    if (!island_ground(item->x, base, item->z, &ground))
        return 0;
    return base - ground <= 2.f;
}

/* A tree crown is often a cluster of overlapping discs. Packs can
 * omit the alternate tree models. At a few pixels across, draw one
 * disc of the mean color. Keep isolated lights and palette tags. */
static void compact_cluster(const MeshCircle *c, int count, MeshCircle *out)
{
    float x0 = c->x, y0 = c->y, z0 = c->z, x1 = x0, y1 = y0, z1 = z0;
    float r = 0, g = 0, b = 0, largest = 0;
    for (int i = 0; i < count; ++i) {
        float a = c[i].radius;
        if (!a || c[i].r == MESH_TIME_TAG)
            return;
        x0 = fminf(x0, c[i].x - a);
        x1 = fmaxf(x1, c[i].x + a);
        y0 = fminf(y0, c[i].y - a);
        y1 = fmaxf(y1, c[i].y + a);
        z0 = fminf(z0, c[i].z - a);
        z1 = fmaxf(z1, c[i].z + a);
        largest = fmaxf(largest, a);
        r += c[i].r;
        g += c[i].g;
        b += c[i].b;
    }
    float size = fmaxf(x1 - x0, fmaxf(y1 - y0, z1 - z0));
    if (size > 6.f * largest)
        return;
    *out = (MeshCircle){(x0 + x1) * 0.5f, (y0 + y1) * 0.5f, (z0 + z1) * 0.5f, size * 0.5f,
                        r / count, g / count, b / count};
}

static SceneryModel *scenery_model(uint16_t shape)
{
    unsigned archive = shape >> 8;
    if (!models[archive]) {
        models[archive] = calloc(256, sizeof(SceneryModel));
        if (!models[archive])
            return NULL;
    }
    SceneryModel *model = &models[archive][shape & 255];
    if (model->mesh)
        return model;
    const Mesh *mesh = mesh_shape(shape);
    if (!mesh)
        return NULL;
    model->mesh = mesh;
    /* Budget for the strips generated from lines and strokes too. */
    model->cost = mesh->verts + mesh->line_verts * 3 + mesh->stroke_count * 6;
    for (int i = 0; i < mesh->circle_count; i++)
        model->cost += mesh->circles[i].radius ? 48 : 1;
    if (DETAIL_PIXELS > 0 && mesh->circle_count >= 8)
        compact_cluster(mesh->circles, mesh->circle_count, &model->cluster);
    return model;
}

static void expand_model(Instance *item, float distance_sq)
{
    const Mesh *mesh = item->model->mesh;
    if (item->decal < 0)
        item->decal = (int8_t)is_decal(item, mesh);
    if (scenery_billboard_count + mesh->billboard_count > scenery_billboard_cap) {
        int next = scenery_billboard_cap * 2 + mesh->billboard_count;
        MeshBillboard *grown = realloc(scenery_billboards,
                                       (size_t)next * sizeof *grown);
        if (!grown)
            return;
        scenery_billboards = grown;
        scenery_billboard_cap = next;
    }
    for (int i = 0; i < mesh->billboard_count; i++) {
        MeshBillboard sprite = mesh->billboards[i];
        sprite.x += item->x;
        sprite.y += item->y;
        sprite.z += item->z;
        scenery_billboards[scenery_billboard_count++] = sprite;
    }
    const MeshCircle *circles = mesh->circles;
    int count = mesh->circle_count;
    const MeshCircle *cluster = &item->model->cluster;
    if (cluster->radius > 0.f &&
        2.f * cluster->radius <= DETAIL_PIXELS * select_pixel * sqrtf(distance_sq)) {
        circles = cluster;
        count = 1;
    }
    if (scenery_circle_count + count > scenery_circle_cap) {
        int next = scenery_circle_cap * 2 + count;
        MeshCircle *grown = realloc(scenery_circles, (size_t)next * sizeof *grown);
        if (!grown)
            return;
        scenery_circles = grown;
        scenery_circle_cap = next;
    }
    for (int i = 0; i < count; i++) {
        MeshCircle circle = circles[i];
        circle.x += item->x;
        circle.y += item->y;
        circle.z += item->z;
        scenery_circles[scenery_circle_count++] = circle;
    }
}

static float distance_squared(const Instance *item)
{
    float dx = item->x - select_eye[0];
    float dy = item->y - select_eye[1];
    float dz = item->z - select_eye[2];
    return dx * dx + dy * dy + dz * dz;
}

void island_select(float eye_x, float eye_y, float eye_z, float pixel)
{
    if (select_valid && (!DETAIL_PIXELS || pixel == select_pixel)) {
        float dx = eye_x - select_eye[0];
        float dy = eye_y - select_eye[1];
        float dz = eye_z - select_eye[2];
        if (dx * dx + dy * dy + dz * dz < RESELECT_DISTANCE * RESELECT_DISTANCE)
            return;
    }
    if (!selected && instance_count) {
        selected = malloc((size_t)instance_count * sizeof *selected);
        selection_order = malloc(2 * (size_t)instance_count * sizeof *selection_order);
        if (!selected || !selection_order) {
            free(selected);
            free(selection_order);
            selected = NULL;
            selection_order = NULL;
            return;
        }
    }
    select_valid = 1;
    select_eye[0] = eye_x;
    select_eye[1] = eye_y;
    select_eye[2] = eye_z;
    select_pixel = pixel;
    scenery_billboard_count = 0;
    scenery_circle_count = 0;
    selected_count = 0;
    float detail_scale = DETAIL_PIXELS * pixel;
    int group = 0;
    int64_t total = 0;
    for (int i = 0; i < instance_count;) {
        int first = i++;
        Instance *item = &instances[first];
        float d = distance_squared(item);
        while (group < lod_count && lods[group].first <= first) {
            Lod *lod = &lods[group++];
            if (lod->first != first || lod->end <= first || detail_scale <= 0.f)
                continue;
            /* Use one level for both eyes. Switch when the node's
             * detail length spans at most six pixels at its near edge.
             * A zoom or a higher resolution retains more detail. */
            float range = lod->radius + lod->detail / detail_scale;
            float coarse = distance_squared(&lod->model);
            if (coarse < range * range)
                continue;
            item = &lod->model;
            d = coarse;
            i = lod->end;
            break;
        }
        if (d > VIEW_RADIUS * VIEW_RADIUS)
            continue;
        int cost = item->model->cost;
        selected[selected_count++] = (Candidate){d, cost, item};
        total += cost;
    }
    if (total > VERT_MAX)
        limit_selection();
    for (int i = 0; i < selected_count; i++)
        expand_model(selected[i].item, selected[i].distance);
}

const Mesh *island_selected_model(int index, float *x, float *y, float *z, int *decal)
{
    if (index < 0 || index >= selected_count)
        return NULL;
    const Instance *item = selected[index].item;
    *x = item->x;
    *y = item->y;
    *z = item->z;
    *decal = item->decal;
    return item->model->mesh;
}

SceneryModelCache *island_selected_cache(int index, ScenerySlot **slot)
{
    Instance *item = selected[index].item;
    *slot = &item->slot;
    return &item->model->cache;
}

const MeshBillboard *island_billboards(int *count)
{
    *count = scenery_billboard_count;
    return scenery_billboards;
}

const MeshCircle *island_circles(int *count)
{
    *count = scenery_circle_count;
    return scenery_circles;
}

/* floor(v) without libm, for a value that fits in an int. */
static int floor_int(double v)
{
    int i = (int)v;
    if ((double)i > v)
        i--;
    return i;
}

/* The eye high word is the 10-foot half of a world coordinate. */
static int high_horiz(float feet)
{
    return floor_int(((double)feet - 100000.0) / 10.0);
}

static int high_alt(float feet)
{
    return floor_int(-(double)feet / 10.0);
}

const float *island_terrain(float eye_x, float eye_y, float eye_z, int rank, int *count)
{
    int ex = high_horiz(eye_x);
    int ey = high_alt(eye_y);
    int ez = high_horiz(eye_z);
    int n = 0;
    for (int i = 0; i < patch_count; i++) {
        Patch *p = &patches[i];
        if (p->rank != rank)
            continue;
        uint32_t acc = (uint32_t)(int32_t)(p->nx * (int16_t)ex);
        acc += (uint32_t)(int32_t)(p->ny * (int16_t)ey);
        acc += (uint32_t)(int32_t)(p->nz * (int16_t)ez);
        uint32_t rel = acc - p->d;
        if ((int32_t)rel >= 0)
            continue;
        if (!ensure_buf(&visible, &n, &visible_cap, p->count))
            break;
        memcpy(visible + n * 6, terrain + p->begin * 6,
               (size_t)p->count * 6 * sizeof(float));
        n += p->count;
    }
    if (count)
        *count = n;
    return visible;
}

int island_instance_count(void)
{
    return instance_count;
}

int island_instance(int index, unsigned *shape, float *x, float *y, float *z)
{
    if (index < 0 || index >= instance_count)
        return 0;
    const Instance *item = &instances[index];
    if (shape)
        *shape = item->shape;
    if (x)
        *x = item->x;
    if (y)
        *y = item->y;
    if (z)
        *z = item->z;
    return 1;
}

int island_terrain_ranks(void)
{
    int ranks = 1;
    for (int i = 0; i < patch_count; i++)
        if (patches[i].rank + 1 > ranks)
            ranks = patches[i].rank + 1;
    return ranks;
}

int island_ground(float x, float y, float z, float *ground)
{
    int found = 0;
    float best = 0;
    for (int i = 0; i + 2 < terrain_count; i += 3) {
        const float *a = terrain + (size_t)i * 6;
        const float *b = terrain + (size_t)(i + 1) * 6;
        const float *c = terrain + (size_t)(i + 2) * 6;
        float den = (b[2] - c[2]) * (a[0] - c[0]) + (c[0] - b[0]) * (a[2] - c[2]);
        if (den < 1e-4f && den > -1e-4f)
            continue;
        float w0 = ((b[2] - c[2]) * (x - c[0]) + (c[0] - b[0]) * (z - c[2])) / den;
        float w1 = ((c[2] - a[2]) * (x - c[0]) + (a[0] - c[0]) * (z - c[2])) / den;
        float w2 = 1.f - w0 - w1;
        if (w0 < -0.02f || w1 < -0.02f || w2 < -0.02f)
            continue;
        float h = w0 * a[1] + w1 * b[1] + w2 * c[1];
        /* A bridge deck above the object is not the ground under it. */
        if (h > y + 2.f)
            continue;
        if (!found || h > best) {
            best = h;
            found = 1;
        }
    }
    if (!found)
        return 0;
    if (ground)
        *ground = best;
    return 1;
}
