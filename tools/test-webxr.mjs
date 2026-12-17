// SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>

// Run the iframe's scheduler with two independent, manually paced clocks.
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { setImmediate } from "node:timers/promises";
import { runInNewContext } from "node:vm";

class Clock extends EventTarget {
  requestAnimationFrame(callback) {
    assert.ok(!this.callback);
    return this.callback = callback;
  }

  cancelAnimationFrame(callback) {
    assert.equal(this.callback, callback);
    this.callback = null;
  }

  tick(frame) {
    const callback = this.callback;
    this.callback = null;
    callback(0, frame);
  }
}

class Session extends Clock {
  async requestReferenceSpace(type) {
    assert.equal(type, "local");
    const space = new EventTarget();
    space.getOffsetReferenceSpace = () => space;
    return space;
  }

  updateRenderState({baseLayer}) {
    this.target = baseLayer.framebuffer;
  }

  async end() {
    this.ended = true;
    this.dispatchEvent(new Event("end"));
  }
}

class XRWebGLLayer { framebuffer = {}; }
const file = process.argv[2] || new URL("../web/webxr.js", import.meta.url);
const source = readFileSync(file, "utf8");
function load(xr, secure = true, layer = XRWebGLLayer) {
  const window = new Clock();
  window.isSecureContext = secure;
  window.XRWebGLLayer = layer;
  const parent = {
    vrControls(source, state) {
      assert.equal(source, window);
      window.controls = state;
    },
    report(message) { window.error = message; }
  };
  runInNewContext(source, {window, navigator: {xr}, parent, XRWebGLLayer, XRRigidTransform: class {}});
  return window;
}

const gl = {canvas: {focus() {}}, async makeXRCompatible() {}};
const xr = new EventTarget();
xr.isSessionSupported = async mode => {
  assert.equal(mode, "immersive-vr");
  return true;
};
xr.requestSession = async () => { throw new Error("denied"); };

// Missing APIs and insecure origins should explain the absent button.
for (const [page, message] of [
  [load(undefined, false), /HTTPS or on localhost/],
  [load(undefined), /WebXR session API/],
  [load(xr, true, null), /XRWebGLLayer/]
]) {
  page.filmXR.enable(true, gl);
  assert.match(page.controls.reason, message);
}

const window = load(xr);
const player = window.filmXR;
player.enable(true, {});
await setImmediate();
assert.match(window.controls.reason, /makeXRCompatible/);
player.enable(true, gl);
assert.equal(window.controls.reason, "");
for (const [probe, message] of [
  [async () => false, /no immersive VR support/],
  [async () => { throw new Error("blocked"); }, /blocked/],
  [async () => true, /^$/]
]) {
  xr.isSessionSupported = probe;
  xr.dispatchEvent(new Event("devicechange"));
  await setImmediate();
  assert.match(window.controls.reason, message);
}
const draws = [];
function draw(target) {
  draws.push(target);
  player.next(draw);
}

player.next(draw);
await player.enter();
assert.match(window.error, /denied/);
window.tick();
assert.deepEqual(draws, [null]);

const session = new Session();
xr.requestSession = async () => session;
await player.enter();
assert.ok(!window.callback);
session.tick({session, getViewerPose: () => null});
assert.equal(draws.length, 1);
const transform = {matrix: [1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1]};
session.tick({session, getViewerPose: () => ({views: [{}, {}], transform})});
assert.equal(draws[1], session.target);
session.dispatchEvent(new Event("select"));
assert.equal(player.takeSelect(), true);
assert.equal(player.takeSelect(), false);
session.dispatchEvent(new Event("squeeze"));
assert.ok(player.recenter);

// The runtime can end a session without delivering its next frame.
await session.end();
assert.ok(!session.callback);
window.tick();
assert.deepEqual(draws, [null, session.target, null]);

// Stop while permission is pending. A late grant must be released.
const late = new Session();
xr.requestSession = async () => late;
const entering = player.enter();
player.enable(false);
await entering;
assert.ok(late.ended);
assert.ok(!player.session);
