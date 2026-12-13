/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */

#ifndef STUNT_ISLAND_H
#define STUNT_ISLAND_H

#include "mesh.h"

/* The static island stored in STUNT.EXE. Vertices are absolute Y-up
 * feet, six floats each (position, then color). */

/* 0 when the island was loaded. -1 when the file is missing, with no
 * message. Any other nonzero value means the image did not unpack or
 * has no world tree. An unpack error is printed. */
int island_load_exe(const char *exe_path);
/* The host already has the relocated image and its initial stack segment. */
int island_load_image(const uint8_t *image, size_t size, uint16_t ss);

/* Choose the scenery instances around this eye. The buffers below
 * stay valid until the next call. Nearer models are kept first. A
 * call near the eye of the last selection keeps that selection. */
void island_select(float eye_x, float eye_y, float eye_z);

/* Scenery models for one painter rank. Rank 0 is the model surface.
 * A later rank lies on an earlier polygon. The count is the number
 * of vertices. The pointer is valid until the next island_select.
 * With decals set, only the flat models lying on the terrain, such
 * as fields, which the game paints before an object's shadow;
 * otherwise only the rest. The decals are all in rank 0, in paint
 * order: tree order, and each model's own ranks in turn. */
const float *island_scenery(int decals, int rank, int *count);
/* Selected models with line segments and their world origins, starting
 * at index zero. Returns NULL past the last placement. */
const Mesh *island_line_model(int index, float *x, float *y, float *z);
const MeshBillboard *island_billboards(int *count);
const MeshCircle *island_circles(int *count);

/* Terrain of one painter rank on the camera's side of each patch
 * plane. A patch of a later rank lies on an earlier one. eye is
 * absolute Y-up feet, the same space as a film pose. The pointer is
 * valid until the next call. */
const float *island_terrain(float eye_x, float eye_y, float eye_z, int rank, int *count);

/* One more than the highest terrain rank, and at least 1. */
int island_terrain_ranks(void);

/* Scenery placements, in tree order. Each is a RES model at an
 * absolute Y-up position in feet, the same space as a film pose. */
int island_instance_count(void);
int island_instance(int index, unsigned *shape, float *x, float *y, float *z);

/* Highest terrain triangle at (x, z) that is not above y. Returns 0
 * when no triangle covers that column. */
int island_ground(float x, float y, float z, float *ground);

#endif
