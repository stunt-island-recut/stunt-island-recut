/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef STUNT_ISLAND_H
#define STUNT_ISLAND_H

#include "mesh.h"
#include <stdbool.h>

/* The static island stored in STUNT.EXE. Vertices are absolute Y-up
 * feet, six floats each (position, then color). */

/* 0 when the island was loaded. -1 when the file is missing, with no
 * message. Any other nonzero value means the image did not unpack or
 * has no world tree. An unpack error is printed. */
void island_reset(void);
int island_load_exe(const char *exe_path);
/* The host already has the relocated image and its initial stack segment. */
int island_load_image(const uint8_t *image, size_t size, uint16_t ss);

/* Choose the scenery instances around this eye. The buffers below
 * stay valid until the next call. Nearer models are kept first. A
 * call near the previous eye keeps that selection unless the pixel
 * height at unit distance changes the browser detail level. */
void island_select(float eye_x, float eye_y, float eye_z, float pixel);

/* Selected models in tree order, starting at index zero. Returns NULL
 * past the last placement. Ground decals are painted before other scenery. */
const Mesh *island_selected_model(int index, float *x, float *y, float *z, int *decal);

/* What the renderer keeps with a model and with each placement of it.
 * Both start zeroed. island_reset frees the runs. */
typedef struct {
    struct SceneryRun *runs;
    int run_count;
    bool ready, lit, stacked;
} SceneryModelCache;
typedef struct {
    unsigned generation, sun;
    int first;
} ScenerySlot;
SceneryModelCache *island_selected_cache(int index, ScenerySlot **slot);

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
