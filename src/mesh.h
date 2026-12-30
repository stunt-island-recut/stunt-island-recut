/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef STUNT_MESH_H
#define STUNT_MESH_H

#include "film-pack.h"
#include <stddef.h>
#include <stdint.h>

/* Shape meshes from the game's RES archives. A shape id is the archive
 * id in the high byte and the model index in the low byte. Model 0 is
 * the archive directory and model 1 is the name table. Model N (N >= 2)
 * is RS member N-2. */

typedef struct {
    float x, y, z, side;
    uint16_t sprite;
} MeshBillboard;

/* Opcode 28. The center is in the same Y-up feet as a mesh vertex.
 * radius is that length. The draw rebuilds the circle in the view
 * plane, so a tree crown stays round. A zero radius represents a
 * single pixel (opcode 80 or a primitive reduced to a point).
 * Opcode 30 is a mesh polygon unless its axis is zero, in which
 * case the game draws nothing. */
typedef struct {
    float x, y, z, radius;
    float r, g, b;
} MeshCircle;

/* An opcode 19 or 21 line that lies inside an earlier polygon, such
 * as the outline of a wing cross. The game paints it over that
 * polygon. A GL line gets no polygon offset and loses the depth test
 * to the decal under it, so the draw widens a stroke into a strip in
 * the plane of its polygon and ranks it like one. a, b, and n are in
 * the same Y-up feet as a mesh vertex. n is the polygon's front
 * normal, and the stroke shows only from that side. rank is one past
 * every earlier polygon it lies on. facing is as in MeshLight. */
typedef struct {
    float a[3], b[3], n[3];
    float rgb[3];
    uint16_t facing;
    uint8_t rank;
} MeshStroke;

/* A polygon that lies on an earlier one is the next rank, so the
 * draw can pull it toward the camera. xyzrgb is grouped by rank and
 * the counts sum to verts. */
enum { MESH_PAINTER_RANKS = 4 };

/* Polygons fed in paint order. A zeroed struct is empty. */
typedef struct PainterPoly PainterPoly;
typedef struct {
    PainterPoly *polys;
    struct PainterBlock *blocks;
    int count;
    int cap;
} MeshPainter;

/* xyz holds n integer points, at most 32, in one plane. Returns the
 * rank, from 0 to MESH_PAINTER_RANKS - 1, and remembers the polygon.
 * The overlap test allows three units of distance from the plane. */
int mesh_painter_rank(MeshPainter *painter, const int *xyz, int n);
void mesh_painter_clear(MeshPainter *painter);

/* One entry per vertex, parallel to xyzrgb. shift 0 keeps the color
 * already stored there. Otherwise nx, ny, nz are the object-space
 * normal in the same Y-up space as the position, at 1.15 scale, and
 * base is the dark palette index. shift is the arithmetic shift
 * applied to the shade word: 1 for opcodes 36, 37, and 40, and 2 for
 * opcodes 77 and 78. bias is the flat-color adjustment opcodes 36,
 * 37, and 77 apply when the base is 16. sided is 1 on the triangles
 * of a polygon opcode (26, 27, 40, 78), whose winding is
 * counterclockwise from the front. A draw may drop those triangles
 * when they face away, which stands in for the facing branches
 * (opcodes 42 and 43) that hide the far side of a wing. Discs and
 * markers are 0 and stay two-sided. NULL when the mesh has neither. */
typedef struct {
    int16_t nx, ny, nz;
    uint8_t base;
    uint8_t shift;
    uint8_t bias;
    uint8_t sided;
    /* 1 + the index in Mesh.facing of the innermost facing test (opcode
     * 42) this triangle was drawn under, 0 when there is none. Such a
     * triangle follows that test instead of its own winding. */
    uint16_t facing;
} MeshLight;

/* An opcode 49 facing flag that an opcode 42 tested. p holds three
 * points in the same Y-up feet as a mesh vertex. They face the eye
 * when the eye is on the side their counterclockwise winding points
 * to, the test a sided triangle uses. front is the outcome the guarded
 * code needs. parent is 1 + the index of the enclosing test, or 0. A
 * parent always comes before its children. */
typedef struct {
    float p[9];
    uint16_t parent;
    uint8_t front;
    /* Distance to the matching front test, zero if evaluated independently. */
    uint8_t opposite;
} MeshFacing;

typedef struct {
    float *xyzrgb;
    int verts;
    int rank_verts[MESH_PAINTER_RANKS];
    float *line_xyzrgb;
    int line_verts;
    MeshStroke *strokes;
    int stroke_count;
    /* Box around polygons, lines and strokes. The bounding sphere
     * uses its center and half its diagonal, with a minimum radius of 1. */
    float center[3];
    float radius;
    MeshBillboard *billboards;
    int billboard_count;
    MeshCircle *circles;
    int circle_count;
    MeshLight *light;
    MeshFacing *facing;
    int facing_count;
} Mesh;

typedef struct {
    int width, height;
    const uint8_t *pixels;
} MeshBitmap;

/* res_dir is the directory that contains PLANES.RES. Missing files are
 * skipped. Returns 0 when the directory was opened. */
int mesh_load(const char *res_dir);
/* Discard decoded meshes before replacing the current film pack. */
void mesh_set_pack(const FilmPack *pack);
/* A pack that supplies the shapes missing from the archives of mesh_load.
 * Call it after mesh_unload, as decoded meshes are kept. */
void mesh_set_extra(const FilmPack *pack);
/* Discard the archives of mesh_load too, before loading another directory. */
void mesh_unload(void);
const Mesh *mesh_shape(unsigned shape);

typedef struct {
    /* Selector 0x10: the scene's playback tick shifted left 12. */
    uint16_t scene_time;
    uint16_t propeller_speed;
    uint16_t propeller_angle;
    uint16_t gear_angle;
    uint16_t object_parameter;
} MeshRuntime;

/* Animated geometry is valid until the next runtime lookup of this shape. */
const Mesh *mesh_shape_at(unsigned shape, MeshRuntime runtime);
int mesh_bitmap(uint16_t sprite, MeshBitmap *bitmap);

/* Palette index from SPRITES.RES. Returns 0 when that table is absent
 * or the index is outside it, and leaves rgb unchanged. */
int mesh_color(int index, float rgb[3]);

/* 6599 recolors palette indexes 0xD1 through 0xEF with the time of
 * day and leaves some of them out of the night dimming. A vertex
 * with one of those colors stores MESH_TIME_TAG in red and the index
 * minus MESH_TIME_FIRST in green, and the shader looks the color up.
 * Every other index stores its SPRITES.RES color. */
enum {
    MESH_TIME_FIRST = 0xd1,
    MESH_TIME_LAST = 0xef,
    MESH_TIME_COLORS = MESH_TIME_LAST - MESH_TIME_FIRST + 1,
    MESH_TIME_TAG = 2,
};
int mesh_vertex_color(int index, float rgb[3]);

/* Every model id in the loaded archives, by archive and then index.
 * Returns the total, which may exceed cap; only cap ids are stored. */
int mesh_shape_ids(unsigned *ids, int cap);
/* The archive file a shape comes from, or NULL. */
const char *mesh_archive_file(unsigned shape);
/* The library archives' member name, such as "Warehouse #1". Returns
 * 0 and stores an empty string when the archive has no name table or
 * the table ends before this model, as in PLANES.RES. */
int mesh_shape_name(unsigned shape, char *out, size_t size);
/* The title of the shape's library, such as "Structures". Returns 0 and stores an empty
 * string when the archive has no name table. */
int mesh_shape_group(unsigned shape, char *out, size_t size);

/* World-down Y added to a scenery model's origin. The model header
 * stores the word at file offset 4 and the shift at file byte 6.
 * Zero when the shape is not a mesh. */
int32_t mesh_y_bias(unsigned shape);

#endif
