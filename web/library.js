// SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
"use strict";

const ui = Object.fromEntries([...document.querySelectorAll("[id]")].map(e => [e.id, e]));
const playerURL = new URL("player.html", document.currentScript.src);
const filmName = /\.(FLM|TKE)$/i;
const gameFile = /^(STUNT\.EXE|PFONT\.BIN|RES\/[A-Z0-9_~-]+\.(RES|SMP|XMM))$/;
let library = new Map();
let archive;
// Titles, lengths and thumbnails of known films, keyed by checksum.
let catalog = {};
const archiveBase = new URL("../stunt-island-archive/files/", document.baseURI);
let game = new Map();
let reader;
let frame;
let current;
let busy = false;
// Why VR cannot start, or empty when it can.
let vrReason = "";

function report(message) {
  ui.status.textContent = message;
}

function controls() {
  ui.archive.disabled = busy || library === archive;
  ui.open.disabled = ui.folder.disabled = busy;
  ui.filter.disabled = ui.sort.disabled = !(library.size || game.size);
  ui.full.disabled = !frame || ui.screen.classList.contains("immersive");
}

// The button stays clickable while greyed out, so that it can explain
// itself. An explanation on display follows later changes.
function vrBlocked(reason) {
  vrReason = reason;
  ui.vr.setAttribute("aria-disabled", String(!!reason));
  if (ui.vrStatus.textContent) ui.vrStatus.textContent = reason;
}

function vrControls(source, {active, pending, reason}) {
  if (source !== frame?.contentWindow) return;
  if (pending) report(frame.title);
  vrBlocked(active || pending ? "" : reason);
  ui.vr.textContent = pending ? "Starting VR…" : active ? "Exit VR" : "Enter VR";
  ui.vr.disabled = pending;
  ui.screen.classList.toggle("immersive", active);
  controls();
}

function finished(code) {
  frame?.contentWindow.filmXR?.exit();
  ui.vr.textContent = "Enter VR";
  ui.vr.disabled = false;
  ui.vrStatus.textContent = "";
  vrBlocked("No film is playing. Choose a film first, then enter VR.");
  ui.screen.classList.remove("immersive");
  frame?.remove();
  frame = null;
  window.playback = null;
  // Leave the film's description beside a failure message.
  ui.screen.hidden = true;
  if (!code) {
    ui.watch.hidden = true;
    listFilms();
  }
  if (current) current.removeAttribute("aria-current");
  if (document.fullscreenElement) document.exitFullscreen();
  controls();
}

function clock(seconds) {
  const s = Math.round(seconds);
  const two = n => String(n).padStart(2, "0");
  return s < 3600 ? Math.floor(s / 60) + ":" + two(s % 60) :
    Math.floor(s / 3600) + ":" + two(Math.floor(s / 60) % 60) + ":" + two(s % 60);
}

// Each packet ends with its size, so the times can be added up without
// decoding any commands. See docs/formats/film.txt. Bytes that only look
// like a link skip real packets, and some films have stray bytes after the
// end mark, so the end mark with the longest chain is the real one.
function filmSeconds(data) {
  if (String.fromCharCode(...data.subarray(0, 4)) !== "FILM") return undefined;
  const packets = new Uint32Array(data.length);
  const ticks = new Uint32Array(data.length);
  packets[6] = 1;
  let end = 0;
  for (let at = 10; at < data.length; at++) {
    const from = at - (data[at - 2] | data[at - 1] << 8);
    if (from < 6 || from > at - 4 || !packets[from]) continue;
    // The first packet's time byte has no pose before it.
    if (from > 6 && data[from] >= 0x80) continue;
    packets[at] = packets[from] + 1;
    ticks[at] = ticks[from] + (from > 6 ? data[from] : 0);
    if (data[at] >= 0x80 && packets[at] > packets[end]) end = at;
  }
  return end ? ticks[end] / 50 : undefined;
}

function details(film) {
  const info = catalog[film.integrity] || {};
  const file = film.name.split("/").pop();
  const title = info.title || file.replace(filmName, "");
  return {
    title: info.part ? title + " · " + info.part : title,
    byline: [info.director, info.year, /\.TKE$/i.test(file) && "Take", !info.title && !info.director &&
      film.name.split("/").slice(0, -1).join("/")].filter(Boolean).join(" · "),
    description: info.description || "",
    year: +info.year || 0,
    seconds: info.seconds === undefined ? film.seconds : info.seconds,
    thumb: /^[0-9a-f]{16}\.webp$/.test(info.thumb) ? new URL("thumbs/" + info.thumb, archiveBase).href : ""
  };
}

function element(tag, className, text) {
  const e = document.createElement(tag);
  e.className = className;
  if (text) e.textContent = text;
  return e;
}

// Fill in a card, again once a local file's details are known.
function drawCard(key, film) {
  const info = film.info = details(film);
  const card = film.card || (film.card = element("button", "card"));
  card.title = film.name;
  card.onclick = () => busy || play(key);
  const thumb = element("span", "thumb");
  if (info.thumb) {
    const image = element("img", "");
    image.alt = "";
    image.loading = "lazy";
    image.onerror = () => image.remove();
    image.src = info.thumb;
    thumb.append(image);
  }
  if (info.seconds !== undefined) thumb.append(element("span", "length", clock(info.seconds)));
  card.textContent = "";
  card.append(thumb, element("span", "title", info.title));
  if (info.byline) card.append(element("span", "byline", info.byline));
  if (info.description) card.append(element("span", "about", info.description));
}

const collator = new Intl.Collator("en", {numeric: true});
// Films without a known year or length go last in either direction.
const known = (value, sign) => value ? sign * value : Infinity;
const sortKeys = {
  title: () => 0,
  newest: info => known(info.year, -1),
  oldest: info => known(info.year, 1),
  longest: info => known(info.seconds, -1),
  shortest: info => known(info.seconds, 1)
};

// The archive's GAME.ALL holds the game's models and sounds for its films
// that came without a pack. A game folder is more complete.
function findPack(key) {
  const name = key.replace(filmName, ".ALL");
  return library.get(name) || game.get(name) ||
    (!game.size && library === archive ? archive.get("GAME.ALL") : undefined);
}

function availableFilms() {
  const available = [...new Map([...game, ...library])].filter(([key]) => filmName.test(key));
  const playable = ([key]) => game.size || findPack(key);
  // The archive holds some films more than once. Show the first playable copy.
  const seen = new Set();
  const distinct = ([, film]) =>
    !film.integrity || !seen.has(film.integrity) && seen.add(film.integrity);
  const films = available.filter(playable).filter(distinct);
  const missing = available.filter(entry => !playable(entry)).filter(distinct).length;
  return {films, missing};
}

function sortFilms(films) {
  const order = sortKeys[ui.sort.value];
  return films.sort(([, a], [, b]) => {
    const x = order(a.info);
    const y = order(b.info);
    return x === y ? collator.compare(a.info.title, b.info.title) : x - y;
  });
}

function listFilms() {
  const {films, missing} = availableFilms();
  for (const [key, film] of films)
    if (!film.card) drawCard(key, film);
  const words = ui.filter.value.toLowerCase().split(/\s+/).filter(Boolean);
  const shown = films.filter(([, {name, info}]) => {
    const text = [name, info.title, info.byline, info.description].join(" ").toLowerCase();
    return words.every(word => text.includes(word));
  });
  sortFilms(shown);
  ui.films.textContent = "";
  for (const [, film] of shown) {
    const item = document.createElement("li");
    item.append(film.card);
    ui.films.append(item);
  }
  ui.empty.hidden = !!(library.size || game.size);
  if (!ui.empty.hidden) return;
  report((words.length ? shown.length + " of " + films.length : films.length) +
    (films.length === 1 ? " film or take." : " films and takes.") +
    (missing ? " Add a game folder for " + missing + " without packs." : ""));
}

// Local files have no index. Read them in the background for their length,
// and recognize those from the archive by checksum.
async function scanFilms() {
  const collections = [library, game];
  const pending = availableFilms().films.filter(([, film]) => !film.integrity && !film.scanned);
  if (!pending.length) return;
  for (const [key, film] of pending) {
    try {
      const data = await film.read();
      film.seconds = filmSeconds(data);
      // Only HTTPS and localhost pages can compute digests.
      if (crypto.subtle) {
        const digest = new Uint8Array(await crypto.subtle.digest("SHA-256", data));
        film.integrity = "sha256-" + btoa(String.fromCharCode(...digest));
      }
    } catch (error) {
      console.warn(film.name, error);
    }
    if (library !== collections[0] || game !== collections[1]) return;
    film.scanned = true;
    drawCard(key, film);
  }
  listFilms();
}

ui.filter.oninput = ui.sort.onchange = listFilms;

function localFile(file, name) {
  return {name, read: async () => new Uint8Array(await file.arrayBuffer())};
}

// An independently hosted library is optional. Standalone builds and
// offline sessions can still open local files without waiting for it.
async function loadArchive() {
  const base = archiveBase;
  const described = fetch(new URL("catalog.json", base))
    .then(r => r.ok ? r.json() : {})
    .catch(() => ({}));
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
    entries.set(name.toUpperCase(), {name, integrity, read: async () => {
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
  catalog = await described;
  archive = entries;
  ui.archive.hidden = false;
  // Never replace a collection the user opened while the request ran.
  if (!library.size && !busy) {
    library = archive;
  }
  // The catalog may also describe files opened in the meantime.
  for (const [key, film] of [...library, ...game])
    if (film.card) drawCard(key, film);
  listFilms();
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
    if (gameFile.test(key) || filmName.test(key) || /\.(SET|ALL)$/.test(key))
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
    scanFilms();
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

// The resource ids of a MAKEONE pack, see docs/formats/all.txt.
function packKeys(data) {
  const view = new DataView(data.buffer, data.byteOffset, data.byteLength);
  const count = Math.min(view.getUint16(0, true), (data.byteLength - 2) >> 1);
  return Array.from({length: count}, (_, i) => view.getUint16(2 + 2 * i, true));
}

// Reads a film and what it needs, by path below a directory of its own.
// Only copy selected resources, under fixed paths. ZIP names never
// become paths in the player's filesystem.
async function loadFilm(name) {
  const film = library.get(name) || game.get(name);
  if (!film) throw new Error("This film is no longer open.");
  const pack = findPack(name);
  const packed = pack && await pack.read();
  // A pack without a palette only adds a film's own models to the game.
  const whole = packed && packKeys(packed).includes(0x8042);
  if (packed && !whole && !game.size)
    throw new Error(film.name + " needs a game folder. Add one to play it.");
  const path = "VAULT/MOVIE" + name.slice(-4);
  const files = new Map([[path, await film.read()]]);
  if (packed) files.set("VAULT/MOVIE.ALL", packed);
  if (whole) {
    for (const filename of ["PLAYONE.EXE", "PFONT.BIN"]) {
      const file = companion(name, filename);
      if (file) files.set(filename, await file.read());
    }
  } else {
    for (const [key, file] of game)
      if (gameFile.test(key)) files.set(key, await file.read());
  }
  const setName = name.split("/").pop().replace(filmName, ".SET");
  const set = library.get(name.replace(filmName, ".SET")) || game.get("SETS/" + setName);
  if (set) files.set("SETS/MOVIE.SET", await set.read());
  return {film, path, files};
}

function describe({name, info, card}) {
  ui.title.textContent = info.title;
  ui.byline.textContent = [info.seconds !== undefined && clock(info.seconds), info.byline]
    .filter(Boolean).join(" · ");
  ui.description.textContent = info.description;
  if (current) current.removeAttribute("aria-current");
  current = card;
  current.setAttribute("aria-current", "true");
  if (frame) frame.title = name;
}

// The player's own film list, which also works in the headset. It has
// the page's order but not its search, since there is no way to type.
// The game's font covers ASCII only.
function filmList() {
  const plain = text => text.normalize("NFKD").replace(/ · /g, ", ").replace(/[‘’]/g, "'")
    .replace(/[“”]/g, '"').replace(/[–—]/g, "-").replace(/[^ -~]/g, "");
  return sortFilms(availableFilms().films).map(([key, {name, info, card}]) => ({
    key, title: plain(info.title) || name.split("/").pop(),
    length: info.seconds === undefined ? "" : clock(info.seconds),
    detail: plain(info.byline), current: card === current
  }));
}

// The player has switched to a film from its list.
function showFilm({film}) {
  describe(film);
  report(film.name);
}

const play = name => working(async () => {
  finished(0);
  const film = library.get(name) || game.get(name);
  describe(film);
  ui.watch.hidden = ui.screen.hidden = false;
  window.scrollTo(0, 0);
  report("Loading " + film.name + "…");
  vrBlocked("The film is still loading. Try again once it plays.");
  // A fresh document owns SDL's callbacks, WebGL context, audio and
  // linear memory. Removing it releases the entire previous session.
  window.playback = await loadFilm(name);
  frame = document.createElement("iframe");
  frame.title = film.name;
  frame.allow = "autoplay; fullscreen; xr-spatial-tracking";
  frame.src = playerURL.href;
  ui.screen.append(frame);
  report(film.name);
});
ui.stop.onclick = () => finished(0);
ui.vr.onclick = () => {
  ui.vrStatus.textContent = vrReason;
  if (vrReason) return;
  const xr = frame.contentWindow.filmXR;
  if (xr.session) xr.exit();
  else xr.enter();
};
ui.full.onclick = async () => {
  await ui.screen.requestFullscreen();
  frame?.contentDocument.querySelector("canvas")?.focus();
};

loadArchive().catch(error => console.warn("Local files only.", error));
