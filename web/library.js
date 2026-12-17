// SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
"use strict";

const ui = Object.fromEntries([...document.querySelectorAll("[id]")].map(e => [e.id, e]));
const playerURL = new URL("player.html", document.currentScript.src);
const filmName = /\.(FLM|TKE)$/i;
const gameFile = /^(STUNT\.EXE|PFONT\.BIN|RES\/[A-Z0-9_~-]+\.(RES|SMP|XMM))$/;
let library = new Map();
let archive;
let game = new Map();
let reader;
let frame;
let busy = false;

function report(message) {
  ui.status.textContent = message;
}

function controls() {
  ui.archive.disabled = busy || library === archive;
  ui.open.disabled = ui.folder.disabled = busy;
  ui.play.disabled = ui.film.disabled = busy || !ui.film.value;
  ui.filter.disabled = busy || !(library.size || game.size);
  ui.stop.disabled = !frame;
  ui.full.disabled = !frame || ui.screen.classList.contains("immersive");
}

function vrControls(source, {enabled, active, pending, reason}) {
  if (source !== frame?.contentWindow) return;
  if (pending) report(frame.title);
  ui.vr.hidden = (!enabled || !!reason) && !active && !pending;
  ui.vrHelp.hidden = enabled && ui.vr.hidden;
  ui.vrStatus.hidden = !ui.vrHelp.hidden;
  ui.vrStatus.textContent = reason;
  ui.vr.textContent = pending ? "Starting VR…" : active ? "Exit VR" : "Enter VR";
  ui.vr.disabled = pending;
  ui.screen.classList.toggle("immersive", active);
  controls();
}

function finished(code) {
  frame?.contentWindow.filmXR?.exit();
  ui.vr.hidden = true;
  ui.vrHelp.hidden = false;
  ui.vrStatus.hidden = true;
  ui.screen.classList.remove("immersive");
  frame?.remove();
  frame = null;
  window.playback = null;
  ui.empty.hidden = false;
  if (!code) report("Playback stopped.");
  if (document.fullscreenElement) document.exitFullscreen();
  controls();
}

function listFilms() {
  ui.prompt.textContent = library === archive ? "Choose a film from the Stunt Island Archive 2026" :
    library.size || game.size ? "Choose a film and press Play" : "Open the Stunt Island Archive ZIP";
  const available = new Map([...game, ...library]);
  const all = [...available.keys()].filter(name => filmName.test(name));
  const playable = all.filter(name => game.size || library.has(name.replace(filmName, ".ALL")));
  const query = ui.filter.value.trim().toUpperCase();
  const names = playable.filter(name => name.includes(query));
  names.sort(new Intl.Collator("en", {numeric: true}).compare);
  const current = ui.film.value;
  ui.film.options.length = 0;
  for (const name of names)
    ui.film.add(new Option(available.get(name).name, name));
  if (names.includes(current)) ui.film.value = current;
  if (!names.length) ui.film.add(new Option("No playable films", ""));
  const missing = all.length - playable.length;
  report(names.length + " of " + all.length + " films and takes listed." +
    (missing ? " Add a game folder for " + missing + " without packs." : ""));
}

ui.filter.oninput = () => {
  listFilms();
  controls();
};

async function chooseFilm() {
  // Finish rendering the current XR frame before leaving its session.
  const xr = frame?.contentWindow.filmXR;
  if (xr?.session) queueMicrotask(() => xr.exit());
  if (document.fullscreenElement) await document.exitFullscreen();
  ui.filter.focus();
  ui.filter.select();
}

function localFile(file, name) {
  return {name, read: async () => new Uint8Array(await file.arrayBuffer())};
}

// An independently hosted library is optional. Standalone builds and
// offline sessions can still open local files without waiting for it.
async function loadArchive() {
  const base = new URL("../stunt-island-archive/files/", document.baseURI);
  const response = await fetch(new URL("index.json", base));
  if (response.status === 404) return;
  if (!response.ok) throw new Error("Cannot read the archive index.");
  const entries = new Map();
  for (const [name, integrity] of Object.entries(await response.json())) {
    const parts = name.split("/");
    if (parts.some(p => !p || p === "." || p === "..") ||
        !/^sha256-[A-Za-z0-9+/]{43}=$/.test(integrity))
      throw new Error("Invalid archive entry: " + name);
    // Names such as WOW#1.FLM must reach the server literally.
    const url = new URL(parts.map(encodeURIComponent).join("/"), base);
    entries.set(name.toUpperCase(), {name, read: async () => {
      try {
        const file = await fetch(url, {integrity});
        if (!file.ok) throw new Error(file.statusText);
        return new Uint8Array(await file.arrayBuffer());
      } catch {
        throw new Error("Could not download or verify " + name + ". Try reloading the page.");
      }
    }});
  }
  if (!entries.size) return;
  archive = entries;
  ui.archive.hidden = false;
  // Never replace a collection the user opened while the request ran.
  if (!library.size && !busy) {
    library = archive;
    listFilms();
  }
  controls();
}

ui.archive.onclick = () => working(async () => {
  await reader?.close();
  reader = null;
  library = archive;
  ui.filter.value = "";
  listFilms();
});

async function openLibrary(files) {
  const entries = new Map();
  let next;
  for (const file of files) {
    if (/\.zip$/i.test(file.name)) {
      if (next) throw new Error("Open one ZIP at a time.");
      // Early DecompressionStream implementations lack ZIP's raw DEFLATE.
      let useCompressionStream = true;
      try {
        new DecompressionStream("deflate-raw");
      } catch {
        useCompressionStream = false;
      }
      next = new zip.ZipReader(new zip.BlobReader(file), {useCompressionStream});
      for (const entry of await next.getEntries()) {
        const name = entry.filename.replace(/\\/g, "/");
        if (entry.directory || !/\.(flm|tke|all|set|exe|bin)$/i.test(name)) continue;
        entries.set(name.toUpperCase(), {name, read: async () => {
          if (entry.uncompressedSize > 32 * 1024 * 1024)
            throw new Error("Oversized ZIP member " + name);
          return entry.getData(new zip.Uint8ArrayWriter(), {checkSignature: true});
        }});
      }
    } else {
      entries.set(file.name.toUpperCase(), localFile(file, file.name));
    }
  }
  await reader?.close();
  reader = next;
  library = entries;
}

function addGame(files) {
  const entries = new Map();
  for (const file of files) {
    const name = file.webkitRelativePath.split("/").slice(1).join("/");
    const key = name.toUpperCase();
    if (gameFile.test(key) || filmName.test(key) || key.endsWith(".SET"))
      entries.set(key, localFile(file, name));
  }
  if (!entries.has("RES/PLANES.RES") || !entries.has("STUNT.EXE"))
    throw new Error("Select the extracted folder containing STUNT.EXE and RES/PLANES.RES.");
  game = entries;
}

async function working(action) {
  busy = true;
  controls();
  try {
    await action();
  } catch (error) {
    report(error.message);
  } finally {
    busy = false;
    controls();
  }
}

for (const [button, input, load] of [[ui.open, ui.files, openLibrary], [ui.folder, ui.game, addGame]]) {
  button.onclick = () => input.click();
  input.onchange = () => working(async () => {
    const files = Array.from(input.files);
    input.value = "";
    if (!files.length) return;
    report("Reading directory…");
    await load(files);
    ui.filter.value = "";
    listFilms();
  });
}

function companion(name, filename) {
  const parts = name.split("/");
  parts.pop();
  while (parts.length) {
    const file = library.get(parts.join("/") + "/" + filename);
    if (file) return file;
    parts.pop();
  }
  return library.get(filename) || library.get("FILMS/NEWPLAY/" + filename) ||
    [...library].find(([key]) => key.endsWith("/" + filename))?.[1];
}

ui.play.onclick = () => working(async () => {
  finished(0);
  const name = ui.film.value;
  report("Loading " + name + "…");
  const pack = library.get(name.replace(filmName, ".ALL"));
  // Only copy selected resources, under fixed paths. ZIP names never
  // become paths in the player's filesystem.
  const path = "/film/VAULT/MOVIE" + name.slice(-4);
  const files = new Map();
  const args = [path];
  files.set(path, await (library.get(name) || game.get(name)).read());
  if (pack) {
    files.set("/film/VAULT/MOVIE.ALL", await pack.read());
    for (const filename of ["PLAYONE.EXE", "PFONT.BIN"]) {
      const file = companion(name, filename);
      if (file) files.set("/film/" + filename, await file.read());
    }
  } else {
    for (const [key, file] of game)
      if (gameFile.test(key)) files.set("/film/" + key, await file.read());
    args.push("/film");
  }
  const setName = name.split("/").pop().replace(filmName, ".SET");
  const set = library.get(name.replace(filmName, ".SET")) || game.get("SETS/" + setName);
  if (set) files.set("/film/SETS/MOVIE.SET", await set.read());

  // A fresh document owns SDL's callbacks, WebGL context, audio and
  // linear memory. Removing it releases the entire previous session.
  window.playback = {args, files};
  ui.empty.hidden = true;
  frame = document.createElement("iframe");
  frame.title = name;
  frame.allow = "autoplay; fullscreen; xr-spatial-tracking";
  frame.src = playerURL.href;
  ui.screen.append(frame);
  report(name);
});
ui.stop.onclick = () => finished(0);
ui.vr.onclick = () => {
  const xr = frame.contentWindow.filmXR;
  if (xr.session) xr.exit();
  else xr.enter();
};
ui.full.onclick = async () => {
  await ui.screen.requestFullscreen();
  frame?.contentDocument.querySelector("canvas")?.focus();
};

loadArchive().catch(error => console.warn("Local files only.", error));
