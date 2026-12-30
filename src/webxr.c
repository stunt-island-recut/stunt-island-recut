/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "webxr.h"

#include <emscripten.h>
#include <GLES2/gl2.h>

struct Vr {
    GLuint target;
};

static Vr headset;

EM_JS(void, webxr_enable, (int enabled), {
    window.filmXR.enable(!!enabled, GLctx);
});

/* An XR framebuffer is only valid inside the session's frame callback.
 * Rewind the sleeping C loop synchronously there. Give the borrowed
 * framebuffer a GLES name for the duration of the draw so the occlusion
 * passes can save and restore GL_FRAMEBUFFER_BINDING. Never delete it. */
EM_JS(int, wait_for_frame, (), {
    return Asyncify.handleSleep(wake => {
        window.filmXR.next(framebuffer => {
            if (!framebuffer) {
                wake(0);
                return;
            }
            const id = Module.xrTarget || (Module.xrTarget = GL.getNewId(GL.framebuffers));
            GL.framebuffers[id] = framebuffer;
            framebuffer.name = id;
            try {
                wake(id);
            } finally {
                GL.framebuffers[id] = null;
                delete framebuffer.name;
            }
        });
    });
});

void webxr_next_frame(void)
{
    headset.target = wait_for_frame();
}

Vr *webxr_current(void)
{
    return headset.target ? &headset : NULL;
}

EM_JS(void, vr_recenter, (Vr *vr), {
    window.filmXR.recenter = true;
});

EM_JS(int, read_view, (int i, float *pose, float *projection, int *rect), {
    const xr = window.filmXR;
    if (i >= xr.views.length) return 0;
    const view = xr.views[i];
    const vp = xr.layer.getViewport(view);
    HEAPF32.set(view.transform.matrix, pose >> 2);
    HEAPF32.set(view.projectionMatrix, projection >> 2);
    HEAP32.set([vp.x, vp.y, vp.width, vp.height], rect >> 2);
    return 1;
});

EM_JS(int, read_input, (int i, float *pose, float *stick, int *buttons), {
    const input = window.filmXR.inputs[i];
    if (!input) return 0;
    HEAPF32.set(input.stick, stick >> 2);
    HEAP32.set([input.select, input.menu, input.gaze], buttons >> 2);
    if (input.matrix) HEAPF32.set(input.matrix, pose >> 2);
    return 1;
});

/* The page recenters on the session's squeeze event. That also covers
 * controllers without a gamepad, so squeeze stays zero here. */
int vr_pointers(Vr *vr, VrRay rays[2])
{
    (void)vr;
    for (int i = 0; i < 2; i++) {
        float m[16] = {0};
        int buttons[3];
        rays[i] = (VrRay){0};
        if (!read_input(i, m, rays[i].stick, buttons))
            continue;
        rays[i].pressed = buttons[0];
        rays[i].menu = buttons[1];
        rays[i].gaze = buttons[2];
        for (int k = 0; k < 3; k++) {
            rays[i].origin[k] = m[12 + k];
            rays[i].direction[k] = -m[8 + k];
        }
    }
    return 1;
}

/* WebXR and OpenXR use the same metre units and axes. The transforms
 * are column-major. Invert frustum() to retain asymmetric lenses. */
int webxr_views(VrEye eyes[2])
{
    for (int i = 0; i < 2; i++) {
        float m[16], p[16];
        int rect[4];
        if (!read_view(i, m, p, rect))
            return i;
        VrEye *eye = &eyes[i];
        for (int row = 0; row < 3; row++) {
            for (int col = 0; col < 3; col++)
                eye->rot[row * 3 + col] = m[col * 4 + row];
            eye->pos[row] = m[12 + row];
        }
        eye->tan_left = (p[8] - 1) / p[0];
        eye->tan_right = (p[8] + 1) / p[0];
        eye->tan_down = (p[9] - 1) / p[5];
        eye->tan_up = (p[9] + 1) / p[5];
        eye->x = rect[0];
        eye->y = rect[1];
        eye->width = rect[2];
        eye->height = rect[3];
    }
    return 2;
}

void vr_bind_eye(Vr *vr, int eye)
{
    (void)eye;
    glBindFramebuffer(GL_FRAMEBUFFER, vr->target);
}

void vr_end_frame(Vr *vr)
{
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    vr->target = 0;
}
