/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

/* stunt-map: a top-down picture of the island in .SET coordinates,
 * for laying out scenes. It draws the terrain and the scenery from
 * STUNT.EXE, and with --set the props of a scene file, as a 24-bit
 * BMP with a labelled grid. North is up and east is right. A prop
 * that moves gets a line to where it will be after --travel seconds
 * if it keeps its course. */

#include "island.h"
#include "mesh.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    int width, height;
    double west, north; /* feet at the top left corner */
    double feet;        /* per pixel */
    uint8_t *rgb;
    float *top;         /* highest altitude drawn at each pixel */
} Canvas;

static void to_pixel(const Canvas *c, double we, double sn, double *px, double *py)
{
    *px = (we - c->west) / c->feet;
    *py = (c->north - sn) / c->feet;
}

static void plot(Canvas *c, int x, int y, const uint8_t rgb[3])
{
    if (x < 0 || y < 0 || x >= c->width || y >= c->height)
        return;
    memcpy(c->rgb + ((size_t)y * c->width + x) * 3, rgb, 3);
}

/* Fills a triangle given in pixels with altitudes. A pixel takes it
 * when it is not below what is there, so later decals on the same
 * plane win, as in the game's painter order. */
static void fill_triangle(Canvas *c, const double p[3][3], const uint8_t rgb[3])
{
    double minx = fmin(p[0][0], fmin(p[1][0], p[2][0]));
    double maxx = fmax(p[0][0], fmax(p[1][0], p[2][0]));
    double miny = fmin(p[0][1], fmin(p[1][1], p[2][1]));
    double maxy = fmax(p[0][1], fmax(p[1][1], p[2][1]));
    int x0 = (int)floor(minx), x1 = (int)ceil(maxx);
    int y0 = (int)floor(miny), y1 = (int)ceil(maxy);
    if (x1 < 0 || y1 < 0 || x0 >= c->width || y0 >= c->height)
        return;
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 >= c->width)
        x1 = c->width - 1;
    if (y1 >= c->height)
        y1 = c->height - 1;
    double den = (p[1][1] - p[2][1]) * (p[0][0] - p[2][0]) +
                 (p[2][0] - p[1][0]) * (p[0][1] - p[2][1]);
    if (fabs(den) < 1e-9) {
        /* Edge-on from above, such as a wall or a window: draw its
         * longest edge so thin things still show. */
        int a = 0, b = 1;
        double best = -1;
        for (int i = 0; i < 3; i++)
            for (int j = i + 1; j < 3; j++) {
                double d = hypot(p[i][0] - p[j][0], p[i][1] - p[j][1]);
                if (d > best) {
                    best = d;
                    a = i;
                    b = j;
                }
            }
        int steps = (int)best + 1;
        for (int s = 0; s <= steps; s++) {
            double t = (double)s / steps;
            int x = (int)floor(p[a][0] + (p[b][0] - p[a][0]) * t);
            int y = (int)floor(p[a][1] + (p[b][1] - p[a][1]) * t);
            double h = fmax(p[a][2], p[b][2]);
            if (x >= 0 && y >= 0 && x < c->width && y < c->height &&
                h >= c->top[(size_t)y * c->width + x]) {
                c->top[(size_t)y * c->width + x] = (float)h;
                plot(c, x, y, rgb);
            }
        }
        return;
    }
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++) {
            double cx = x + 0.5, cy = y + 0.5;
            double w0 = ((p[1][1] - p[2][1]) * (cx - p[2][0]) + (p[2][0] - p[1][0]) * (cy - p[2][1])) / den;
            double w1 = ((p[2][1] - p[0][1]) * (cx - p[2][0]) + (p[0][0] - p[2][0]) * (cy - p[2][1])) / den;
            double w2 = 1 - w0 - w1;
            if (w0 < 0 || w1 < 0 || w2 < 0)
                continue;
            double h = w0 * p[0][2] + w1 * p[1][2] + w2 * p[2][2];
            size_t at = (size_t)y * c->width + x;
            if (h + 0.01 < c->top[at])
                continue;
            c->top[at] = (float)h;
            plot(c, x, y, rgb);
        }
}

static void vertex_rgb(const float *v, uint8_t out[3])
{
    float rgb[3] = {v[3], v[4], v[5]};
    if (v[3] == MESH_TIME_TAG && v[5] == 0.f)
        mesh_color(MESH_TIME_FIRST + (int)v[4], rgb);
    for (int i = 0; i < 3; i++) {
        float f = rgb[i] < 0 ? 0 : rgb[i] > 1 ? 1 : rgb[i];
        out[i] = (uint8_t)(f * 255.f + 0.5f);
    }
}

/* The game's rotation: roll, then pitch, then yaw, with angles in
 * radians and yaw as stored (negated from the compass). See
 * rotate_point in film-player.c. */
static void rotate(double yaw, double pitch, double roll, const float *in, double *out)
{
    pitch = -pitch;
    roll = -roll;
    double x = in[0], y = in[1], z = in[2];
    double x1 = cos(roll) * x - sin(roll) * y;
    double y1 = sin(roll) * x + cos(roll) * y;
    double y2 = cos(pitch) * y1 - sin(pitch) * z;
    double z2 = sin(pitch) * y1 + cos(pitch) * z;
    out[0] = cos(yaw) * x1 + sin(yaw) * z2;
    out[1] = y2;
    out[2] = -sin(yaw) * x1 + cos(yaw) * z2;
}

static void draw_mesh(Canvas *c, const Mesh *mesh, double we, double alt, double sn,
                      double yaw, double pitch, double roll, int tint)
{
    if (!mesh)
        return;
    for (int i = 0; i + 2 < mesh->verts; i += 3) {
        double p[3][3];
        for (int k = 0; k < 3; k++) {
            const float *v = mesh->xyzrgb + (size_t)(i + k) * 6;
            double w[3];
            rotate(yaw, pitch, roll, v, w);
            to_pixel(c, we + w[0], sn + w[2], &p[k][0], &p[k][1]);
            p[k][2] = alt + w[1];
        }
        uint8_t rgb[3];
        vertex_rgb(mesh->xyzrgb + (size_t)i * 6, rgb);
        if (tint) {
            /* Invisible production props (windows, spheres) show as
             * a pale magenta outline color. */
            rgb[0] = 255;
            rgb[1] = 120;
            rgb[2] = 255;
        }
        fill_triangle(c, p, rgb);
    }
}

static void line(Canvas *c, double x0, double y0, double x1, double y1, const uint8_t rgb[3])
{
    int steps = (int)fmax(fabs(x1 - x0), fabs(y1 - y0)) + 1;
    for (int s = 0; s <= steps; s++) {
        double t = (double)s / steps;
        plot(c, (int)floor(x0 + (x1 - x0) * t), (int)floor(y0 + (y1 - y0) * t), rgb);
    }
}

/* 3×5 digits for the grid labels, one row per byte, high bit left. */
static const uint8_t digits[10][5] = {
    {7, 5, 5, 5, 7}, {2, 6, 2, 2, 7}, {7, 1, 7, 4, 7}, {7, 1, 7, 1, 7}, {5, 5, 7, 1, 1},
    {7, 4, 7, 1, 7}, {7, 4, 7, 5, 7}, {7, 1, 1, 1, 1}, {7, 5, 7, 5, 7}, {7, 5, 7, 1, 7},
};

static void text(Canvas *c, int x, int y, const char *s, const uint8_t rgb[3])
{
    static const uint8_t shade[3] = {0, 0, 0};
    for (; *s; s++, x += 8) {
        if (*s < '0' || *s > '9')
            continue;
        const uint8_t *g = digits[*s - '0'];
        for (int pass = 0; pass < 2; pass++)
            for (int row = 0; row < 5; row++)
                for (int col = 0; col < 3; col++)
                    if (g[row] & (4 >> col))
                        for (int dy = 0; dy < 2; dy++)
                            for (int dx = 0; dx < 2; dx++)
                                plot(c, x + col * 2 + dx + (pass ? 0 : 1),
                                     y + row * 2 + dy + (pass ? 0 : 1), pass ? rgb : shade);
    }
}

static int write_bmp(const char *path, const Canvas *c)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return 1;
    int stride = (c->width * 3 + 3) & ~3;
    uint32_t data = (uint32_t)stride * (uint32_t)c->height;
    uint8_t h[54] = {'B', 'M'};
    uint32_t fields[] = {54 + data, 0, 54, 40, (uint32_t)c->width, (uint32_t)c->height};
    for (int i = 0; i < 6; i++)
        for (int b = 0; b < 4; b++)
            h[2 + i * 4 + b] = (uint8_t)(fields[i] >> (8 * b));
    h[26] = 1;
    h[28] = 24;
    for (int b = 0; b < 4; b++)
        h[34 + b] = (uint8_t)(data >> (8 * b));
    fwrite(h, 1, sizeof h, f);
    uint8_t *row = calloc(1, (size_t)stride);
    for (int y = c->height - 1; y >= 0; y--) {
        for (int x = 0; x < c->width; x++) {
            const uint8_t *p = c->rgb + ((size_t)y * c->width + x) * 3;
            row[x * 3] = p[2];
            row[x * 3 + 1] = p[1];
            row[x * 3 + 2] = p[0];
        }
        fwrite(row, 1, (size_t)stride, f);
    }
    free(row);
    return fclose(f) ? 1 : 0;
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

static double horiz(uint32_t raw)
{
    return (int32_t)raw / 6553.6 + 100000.0;
}

static double turn(uint16_t raw)
{
    return (int16_t)raw / 65536.0 * 6.283185307179586;
}

static void draw_set(Canvas *c, const char *path, double travel)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "stunt-map: cannot open %s\n", path);
        exit(1);
    }
    uint8_t buf[0x54 + 67 * 255 + 64 * 64];
    size_t size = fread(buf, 1, sizeof buf, f);
    fclose(f);
    if (size < 0x54) {
        fprintf(stderr, "stunt-map: %s is too short for a .SET\n", path);
        exit(1);
    }
    size_t off = 0x54 + 67 * (size_t)buf[0x53];
    static const uint8_t path_rgb[3] = {255, 255, 0};
    static const uint8_t camera_rgb[3] = {255, 40, 40};
    for (; off + 64 <= size; off += 64) {
        const uint8_t *r = buf + off;
        unsigned slot = rd16(r);
        unsigned shape = rd16(r + 4);
        double we = horiz(rd32(r + 6));
        double alt = -(int32_t)rd32(r + 10) / 6553.6;
        double sn = horiz(rd32(r + 14));
        double roll = turn(rd16(r + 18)), pitch = turn(rd16(r + 20));
        double yaw = -turn(rd16(r + 22));
        unsigned speed = rd16(r + 30);
        double hpitch = turn(rd16(r + 40)), hyaw = -turn(rd16(r + 42));
        unsigned method = rd16(r + 48);
        char group[64];
        mesh_shape_group(shape, group, sizeof group);
        int marker = strcmp(group, "Production Tools") == 0;
        double px, py;
        to_pixel(c, we, sn, &px, &py);
        if (slot < 8) {
            /* Recording slots: the player, the spotter, the cameras. */
            for (int d = -4; d <= 4; d++) {
                plot(c, (int)px + d, (int)py, camera_rgb);
                plot(c, (int)px, (int)py + d, camera_rgb);
            }
        } else {
            draw_mesh(c, mesh_shape(shape), we, alt, sn, yaw, pitch, roll, marker);
        }
        if (slot == 0 || slot == 1) {
            /* The player and the spotter fly the way they face. */
            hyaw = yaw;
            hpitch = pitch;
        }
        /* Face and Free props move with their own speed; the others
         * follow another prop, and their word is a distance. */
        if (speed && (method <= 1 || slot == 0) && travel > 0) {
            double feet = speed / 12.02 * 5280.0 / 3600.0 * travel;
            double dx = sin(method == 0 ? yaw : hyaw) * cos(method == 0 ? pitch : hpitch) * feet;
            double dz = cos(method == 0 ? yaw : hyaw) * cos(method == 0 ? pitch : hpitch) * feet;
            double qx, qy;
            to_pixel(c, we + dx, sn + dz, &qx, &qy);
            line(c, px, py, qx, qy, path_rgb);
        }
        char name[64];
        if (!mesh_shape_name(shape, name, sizeof name))
            snprintf(name, sizeof name, "%04x", shape);
        printf("#%-2u %-24s WE %7.0f SN %7.0f alt %6.0f\n", slot + 1, name, we, sn, alt);
    }
}

static void usage(void)
{
    fprintf(stderr,
            "usage: stunt-map [options] GAME_DIR OUTPUT.BMP\n"
            "  --set FILE        draw the props of a .SET scene\n"
            "  --center WE,SN    center of the picture in feet (default: the island)\n"
            "  --size FEET       width and height covered (default: the whole island)\n"
            "  --pixels N        picture width and height (default 2048)\n"
            "  --grid FEET       grid spacing (default: a round value for the size)\n"
            "  --travel SECONDS  length of the course line of moving props (default 60)\n"
            "\n"
            "usage: stunt-map --ground WE,SN... GAME_DIR\n"
            "  prints the terrain altitude at each point\n"
            "usage: stunt-map --shape ID... GAME_DIR\n"
            "  prints a shape's name and its extent in feet; ID is hex, such as 3e03\n");
}

int main(int argc, char **argv)
{
    const char *set = NULL;
    double center_we = NAN, center_sn = NAN, span = 0, grid = 0, travel = 60;
    int pixels = 2048;
    const char *args[2];
    int nargs = 0;
    char *grounds[64], *shapes[64];
    int nground = 0, nshape = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        int more = i + 1 < argc;
        if (!strcmp(a, "--set") && more)
            set = argv[++i];
        else if (!strcmp(a, "--center") && more) {
            if (sscanf(argv[++i], "%lf,%lf", &center_we, &center_sn) != 2) {
                usage();
                return 2;
            }
        } else if (!strcmp(a, "--size") && more)
            span = atof(argv[++i]);
        else if (!strcmp(a, "--pixels") && more)
            pixels = atoi(argv[++i]);
        else if (!strcmp(a, "--grid") && more)
            grid = atof(argv[++i]);
        else if (!strcmp(a, "--ground") && more && nground < 64)
            grounds[nground++] = argv[++i];
        else if (!strcmp(a, "--shape") && more && nshape < 64)
            shapes[nshape++] = argv[++i];
        else if (!strcmp(a, "--travel") && more)
            travel = atof(argv[++i]);
        else if (a[0] == '-' && a[1]) {
            usage();
            return 2;
        } else if (nargs < 2)
            args[nargs++] = a;
        else {
            usage();
            return 2;
        }
    }
    int query = nground || nshape;
    if (nargs != (query ? 1 : 2) || pixels < 16 || pixels > 16384) {
        usage();
        return 2;
    }
    char path[4096];
    snprintf(path, sizeof path, "%s/RES", args[0]);
    if (mesh_load(path)) {
        fprintf(stderr, "stunt-map: cannot open %s\n", path);
        return 1;
    }
    for (int i = 0; i < nshape; i++) {
        unsigned shape = (unsigned)strtoul(shapes[i], NULL, 16);
        const Mesh *mesh = mesh_shape(shape);
        char name[64];
        mesh_shape_name(shape, name, sizeof name);
        if (!mesh || !mesh->verts) {
            printf("%04x %-24s no mesh\n", shape, name);
            continue;
        }
        float lo3[3] = {1e9f, 1e9f, 1e9f}, hi3[3] = {-1e9f, -1e9f, -1e9f};
        for (int v = 0; v < mesh->verts; v++)
            for (int k = 0; k < 3; k++) {
                lo3[k] = fminf(lo3[k], mesh->xyzrgb[(size_t)v * 6 + k]);
                hi3[k] = fmaxf(hi3[k], mesh->xyzrgb[(size_t)v * 6 + k]);
            }
        /* x is the beam, y is up, z runs from tail to nose. */
        printf("%04x %-24s x %7.1f..%-7.1f y %7.1f..%-7.1f z %7.1f..%-7.1f\n", shape, name,
               lo3[0], hi3[0], lo3[1], hi3[1], lo3[2], hi3[2]);
    }
    snprintf(path, sizeof path, "%s/STUNT.EXE", args[0]);
    if ((nground || !query) && island_load_exe(path)) {
        fprintf(stderr, "stunt-map: cannot load the island from %s\n", path);
        return 1;
    }
    for (int i = 0; i < nground; i++) {
        double we, sn;
        float ground;
        if (sscanf(grounds[i], "%lf,%lf", &we, &sn) != 2) {
            usage();
            return 2;
        }
        if (island_ground((float)we, 1e6f, (float)sn, &ground))
            printf("WE %.0f SN %.0f ground %.1f\n", we, sn, ground);
        else
            printf("WE %.0f SN %.0f water\n", we, sn);
    }
    if (query)
        return 0;

    /* The terrain the game draws from straight above. */
    double lo[2] = {1e9, 1e9}, hi[2] = {-1e9, -1e9};
    int ranks = island_terrain_ranks();
    for (int rank = 0; rank < ranks; rank++) {
        int count;
        const float *t = island_terrain(100000.f, 60000.f, 100000.f, rank, &count);
        for (int i = 0; i < count; i++) {
            lo[0] = fmin(lo[0], t[i * 6]);
            hi[0] = fmax(hi[0], t[i * 6]);
            lo[1] = fmin(lo[1], t[i * 6 + 2]);
            hi[1] = fmax(hi[1], t[i * 6 + 2]);
        }
    }
    if (isnan(center_we)) {
        center_we = (lo[0] + hi[0]) / 2;
        center_sn = (lo[1] + hi[1]) / 2;
    }
    if (span <= 0)
        span = fmax(hi[0] - lo[0], hi[1] - lo[1]) * 1.05;
    if (grid <= 0) {
        grid = pow(10, floor(log10(span / 4)));
        if (span / grid > 20)
            grid *= 5;
        else if (span / grid > 10)
            grid *= 2;
    }

    Canvas c = {pixels, pixels, center_we - span / 2, center_sn + span / 2, span / pixels, NULL, NULL};
    c.rgb = malloc((size_t)pixels * pixels * 3);
    c.top = malloc((size_t)pixels * pixels * sizeof(float));
    if (!c.rgb || !c.top)
        return 1;
    float ocean[3] = {0.1f, 0.3f, 0.5f};
    mesh_color(0xd0, ocean);
    for (size_t i = 0; i < (size_t)pixels * pixels; i++) {
        for (int k = 0; k < 3; k++)
            c.rgb[i * 3 + k] = (uint8_t)(ocean[k] * 255.f);
        c.top[i] = -1e9f;
    }
    for (int rank = 0; rank < ranks; rank++) {
        int count;
        const float *t = island_terrain(100000.f, 60000.f, 100000.f, rank, &count);
        for (int i = 0; i + 2 < count; i += 3) {
            double p[3][3];
            for (int k = 0; k < 3; k++) {
                const float *v = t + (size_t)(i + k) * 6;
                to_pixel(&c, v[0], v[2], &p[k][0], &p[k][1]);
                p[k][2] = v[1] + rank * 0.05;
            }
            uint8_t rgb[3];
            vertex_rgb(t + (size_t)i * 6, rgb);
            fill_triangle(&c, p, rgb);
        }
    }
    for (int i = 0; i < island_instance_count(); i++) {
        unsigned shape;
        float x, y, z;
        island_instance(i, &shape, &x, &y, &z);
        draw_mesh(&c, mesh_shape(shape), x, y, z, 0, 0, 0, 0);
    }

    static const uint8_t grid_rgb[3] = {255, 255, 255};
    for (double g = ceil(c.west / grid) * grid; g <= c.west + span; g += grid) {
        double px, py;
        to_pixel(&c, g, c.north, &px, &py);
        for (int y = 0; y < pixels; y += 3)
            plot(&c, (int)px, y, grid_rgb);
        char label[32];
        snprintf(label, sizeof label, "%.0f", g);
        text(&c, (int)px + 3, 3, label, grid_rgb);
    }
    for (double g = floor(c.north / grid) * grid; g >= c.north - span; g -= grid) {
        double px, py;
        to_pixel(&c, c.west, g, &px, &py);
        for (int x = 0; x < pixels; x += 3)
            plot(&c, x, (int)py, grid_rgb);
        char label[32];
        snprintf(label, sizeof label, "%.0f", g);
        text(&c, 3, (int)py + 3, label, grid_rgb);
    }

    if (set)
        draw_set(&c, set, travel);
    printf("west %.0f east %.0f south %.0f north %.0f, %.2f ft per pixel, grid %.0f ft\n",
           c.west, c.west + span, c.north - span, c.north, c.feet, grid);
    if (write_bmp(args[1], &c)) {
        fprintf(stderr, "stunt-map: cannot write %s\n", args[1]);
        return 1;
    }
    return 0;
}
