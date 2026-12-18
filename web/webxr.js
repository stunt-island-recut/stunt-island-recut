// SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
"use strict";

// The player iframe owns both the WebGL context and the session. The
// parent only supplies the user gesture and displays the current state.
class FilmXR {
  constructor() {
    this.enabled = false;
    this.reason = "Checking for immersive VR…";
    this.session = null;
    this.layer = null;
    this.pending = null;
    this.request = null;
    this.selected = false;
    this.frame = this.frame.bind(this);
    if (!window.isSecureContext) {
      this.reason = "WebXR needs a secure connection. Open the player over HTTPS or on localhost.";
    } else if (!navigator.xr?.isSessionSupported || !navigator.xr.requestSession) {
      this.reason = "This browser does not expose the WebXR session API.";
    } else if (!window.XRWebGLLayer) {
      this.reason = "This browser lacks WebXR graphics support (XRWebGLLayer).";
    } else {
      navigator.xr.addEventListener("devicechange", () => this.check());
      this.check();
    }
  }

  async check() {
    try {
      const supported = await navigator.xr.isSessionSupported("immersive-vr");
      this.reason = supported ? "" : "WebXR is available, but the browser reports no immersive VR support.";
    } catch (error) {
      this.reason = "WebXR could not check for immersive VR. " + error.message;
    }
    this.update();
  }

  update() {
    let reason = this.reason;
    if (this.enabled && !reason && !this.gl.makeXRCompatible)
      reason = "This WebGL context lacks WebXR support (makeXRCompatible).";
    parent.vrControls(window, {
      enabled: this.enabled, active: !!this.layer, pending: !!this.request, reason
    });
  }

  enable(enabled, gl) {
    this.enabled = enabled;
    this.gl = gl;
    if (enabled) this.update();
    else this.exit();
  }

  async enter() {
    if (!this.enabled || this.session || this.request) return;
    this.gl.canvas.focus();
    // Request immediately during the click. Stop or a change of film
    // can dispose of this player while the permission prompt is open.
    const request = this.request = navigator.xr.requestSession("immersive-vr");
    this.update();
    try {
      const session = await request;
      if (this.request !== request) {
        await session.end();
        return;
      }
      this.session = session;
      session.addEventListener("end", () => {
        if (this.session === session) this.reset();
      }, {once: true});
      await this.gl.makeXRCompatible();
      const local = await session.requestReferenceSpace("local");
      if (this.session !== session) return;
      const layer = new XRWebGLLayer(session, this.gl, {depth: true, stencil: true, alpha: false});
      session.updateRenderState({baseLayer: layer});
      this.layer = layer;
      this.local = this.space = local;
      this.recenter = true;
      local.addEventListener("reset", () => { this.recenter = true; });
      session.addEventListener("select", () => {
        if (this.session === session) this.selected = !this.selected;
      });
      session.addEventListener("squeeze", () => {
        if (this.session === session) this.recenter = true;
      });
      this.schedule();
    } catch (error) {
      if (this.request === request) {
        this.exit();
        parent.report("Could not start VR. " + error.message);
      }
    } finally {
      if (this.request === request) {
        this.request = null;
        this.update();
      }
    }
  }

  exit() {
    const session = this.session;
    this.reset();
    if (session) session.end().catch(error => console.warn(error));
  }

  reset() {
    this.session = this.layer = this.local = this.space = null;
    this.request = null;
    this.selected = false;
    this.schedule();
    this.update();
  }

  takeSelect() {
    const selected = this.selected;
    this.selected = false;
    return selected;
  }

  // At most one suspended player loop. Transfer its pending callback
  // between clocks even if the previous clock has stopped ticking.
  next(resume) {
    this.pending = resume;
    this.schedule();
  }

  schedule() {
    if (!this.pending) return;
    if (this.clock) this.clock.cancelAnimationFrame(this.id);
    this.clock = this.layer ? this.session : window;
    this.id = this.clock.requestAnimationFrame(this.frame);
  }

  pose(frame) {
    if (this.recenter) {
      // Put the seat at the head, matching yaw but keeping the horizon level.
      const pose = frame.getViewerPose(this.local);
      if (!pose) return null;
      const head = pose.transform;
      const yaw = Math.atan2(head.matrix[8], head.matrix[10]);
      this.space = this.local.getOffsetReferenceSpace(new XRRigidTransform(
        head.position, {y: Math.sin(yaw / 2), w: Math.cos(yaw / 2)}));
      this.recenter = false;
    }
    return frame.getViewerPose(this.space);
  }

  frame(time, frame) {
    if (this.clock !== (frame ? frame.session : window)) return;
    this.clock = null;
    if (frame) {
      try {
        this.views = this.pose(frame)?.views;
      } catch (error) {
        this.exit();
        parent.report("VR tracking stopped. " + error.message);
        return;
      }
      if (!this.views?.length) {
        this.schedule();
        return;
      }
    }
    const resume = this.pending;
    this.pending = null;
    resume(frame ? this.layer.framebuffer : null);
    this.views = null;
  }
}

window.filmXR = new FilmXR();
