// SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later
"use strict";

// The player iframe owns both the WebGL context and the session. The
// parent only supplies the user gesture and displays the current state.
class FilmXR {
  constructor() {
    this.enabled = false;
    this.reason = "Still checking for a VR headset. Try again in a moment.";
    this.session = null;
    this.layer = null;
    this.pending = null;
    this.request = null;
    this.presses = new Map();
    this.inputs = [];
    this.frame = this.frame.bind(this);
    if (!window.isSecureContext) {
      this.reason = "Browsers allow VR only on secure pages, and this one was loaded over plain HTTP. " +
        "Open the player over HTTPS or on localhost.";
    } else if (!navigator.xr?.isSessionSupported || !navigator.xr.requestSession) {
      this.reason = "This browser does not support WebXR, or has it turned off. " +
        "Use the headset's own browser, or Chrome or Edge on a PC with a headset.";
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
      this.reason = supported ? "" : "No VR headset detected. This browser supports WebXR but found no headset. " +
        "Connect one, start its OpenXR runtime (such as SteamVR), then restart the browser." +
        (/Linux/.test(navigator.userAgent) && !/Android/.test(navigator.userAgent) ?
          " On Linux, Chromium also needs --enable-features=OpenXR." : "");
    } catch (error) {
      this.reason = error.name === "SecurityError" ?
        "This site or the page embedding the player blocks VR. Its permissions policy must allow xr-spatial-tracking." :
        "The browser could not check for a VR headset. " + error.message;
    }
    this.update();
  }

  update() {
    let reason = this.reason;
    if (this.enabled && !reason && !this.gl.makeXRCompatible)
      reason = "This browser cannot show WebGL graphics in VR (makeXRCompatible is missing).";
    if (!this.enabled && !reason)
      reason = "VR is not available right now. The film may still be loading, or the model viewer is open.";
    parent.vrControls(window, {
      active: !!this.layer, pending: !!this.request, reason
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
      // Hold a quick tap until the player has sampled it once.
      session.addEventListener("selectstart", ({inputSource}) => {
        if (this.session === session) this.presses.set(inputSource, {down: true, seen: false});
      });
      session.addEventListener("selectend", ({inputSource}) => {
        const press = this.presses.get(inputSource);
        if (press) press.down = false;
        if (press && press.seen) this.presses.delete(inputSource);
      });
      session.addEventListener("visibilitychange", () => {
        if (session.visibilityState !== "visible") this.presses.clear();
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
    this.presses.clear();
    this.inputs = [];
    this.schedule();
    this.update();
  }

  // Slot 0 is the left hand and slot 1 the right. A source without a
  // hand, such as a headset button, takes whichever slot is free.
  readInputs(frame) {
    const inputs = [];
    for (const source of frame.session.inputSources || []) {
      let slot = source.handedness === "left" ? 0 : 1;
      if (inputs[slot]) slot = 1 - slot;
      if (inputs[slot]) break;
      const press = this.presses.get(source);
      if (press) {
        press.seen = true;
        if (!press.down) this.presses.delete(source);
      }
      const pose = frame.getPose(source.targetRaySpace, this.space);
      const pad = source.gamepad && source.gamepad.mapping === "xr-standard" ? source.gamepad : null;
      const button = i => !!(pad && pad.buttons[i] && pad.buttons[i].pressed);
      // Some controllers select by clicking the pad, so that click must
      // not seek as well. An idle thumb on the pad does nothing.
      let at = -1;
      if (pad && pad.axes.length >= 4 && !button(2)) at = 2;
      else if (button(2) && !press) at = 0;
      inputs[slot] = {
        matrix: pose ? pose.transform.matrix : null,
        select: press ? 1 : 0,
        menu: button(4) ? 1 : 0,
        gaze: source.targetRayMode === "tracked-pointer" ? 0 : 1,
        // Gamepad axes point down. OpenXR sticks point up.
        stick: at < 0 ? [0, 0] : [pad.axes[at] || 0, -(pad.axes[at + 1] || 0)]
      };
    }
    return inputs;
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
        if (this.views?.length) this.inputs = this.readInputs(frame);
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
