// SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later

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
  inputSources = [];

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

// Missing APIs and insecure origins should explain the greyed-out button.
for (const [page, message] of [
  [load(undefined, false), /HTTPS or on localhost/],
  [load(undefined), /does not support WebXR/],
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
player.enable(false, gl);
assert.match(window.controls.reason, /not available right now/);
player.enable(true, gl);
for (const [probe, message] of [
  [async () => false, /No VR headset detected/],
  [async () => { throw new Error("broken"); }, /broken/],
  [async () => { throw new DOMException("", "SecurityError"); }, /permissions policy/],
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

// Controllers reach the player as a left and a right slot per frame.
const button = (pressed = false) => ({pressed});
const controller = (handedness, gamepad) => ({
  handedness, gamepad, targetRayMode: "tracked-pointer", targetRaySpace: {}
});
const select = (type, inputSource) =>
  session.dispatchEvent(Object.assign(new Event(type), {inputSource}));
const sample = () => {
  session.tick({
    session, getViewerPose: () => ({views: [{}, {}], transform}), getPose: () => ({transform})
  });
  return player.inputs;
};
const right = controller("right", {
  mapping: "xr-standard", axes: [0, 0, 0.75, -0.5],
  buttons: [button(), button(), button(), button(), button(true)]
});
const left = controller("left");
session.inputSources = [right, left];
let inputs = sample();
assert.equal(inputs[1].menu, 1);
assert.deepEqual([...inputs[1].stick], [0.75, 0.5]);
assert.equal(inputs[1].matrix, transform.matrix);
assert.equal(inputs[0].select, 0);

// A tap between two frames is pressed for exactly one of them. A held
// trigger lasts until its release.
select("selectstart", left);
select("selectend", left);
assert.equal(sample()[0].select, 1);
assert.equal(sample()[0].select, 0);
select("selectstart", right);
assert.equal(sample()[1].select, 1);
assert.equal(sample()[1].select, 1);
select("selectend", right);
assert.equal(sample()[1].select, 0);

// A clicked pad seeks unless the same click is the select action.
const pad = controller("none", {
  mapping: "xr-standard", axes: [-1, 0], buttons: [button(), button(), button()]
});
session.inputSources = [pad];
assert.deepEqual([...sample()[1].stick], [0, 0]);
pad.gamepad.buttons[2].pressed = true;
assert.equal(sample()[1].stick[0], -1);
select("selectstart", pad);
assert.deepEqual([...sample()[1].stick], [0, 0]);

// Losing focus releases the trigger without waiting for selectend.
session.visibilityState = "visible-blurred";
session.dispatchEvent(new Event("visibilitychange"));
assert.equal(sample()[1].select, 0);
draws.length = 2;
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
