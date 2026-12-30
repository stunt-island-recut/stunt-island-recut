// SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later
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
// The films of this project, which come with the player.
const bundled = new Map();
const bundledBase = new URL("films/", document.currentScript.src);
let reader;
let frame;
let current;
// The film in the player section, by its key in the collections.
let shown;
// A film from the address that has not been opened yet.
let pending;
let rerouted = false;
const pageTitle = document.title;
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
  ui.timeLink.disabled = !frame;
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

// The player has exited, or the user closed it.
function finished(code) {
  unload(code);
  if (!code) address("");
}

function unload(code) {
  frame?.contentWindow.filmXR?.exit();
  ui.vr.textContent = "Enter VR";
  ui.vr.disabled = false;
  ui.vrStatus.textContent = "";
  vrBlocked("No film is playing. Choose a film first, then enter VR.");
  ui.screen.classList.remove("immersive");
  frame?.remove();
  frame = null;
  window.playback = null;
  ui.start.hidden = true;
  // Leave the film's description beside a failure message.
  ui.screen.hidden = true;
  if (!code) {
    ui.watch.hidden = true;
    shown = undefined;
    document.title = pageTitle;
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
    thumb: info.image || /^[0-9a-f]{16}\.webp$/.test(info.thumb) &&
      new URL("thumbs/" + info.thumb, archiveBase).href || ""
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
  card.onclick = () => {
    if (busy) return;
    address(filmLink(key));
    play(key);
  };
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

function find(key) {
  return library.get(key) || game.get(key) || bundled.get(key);
}

function isBundled(key) {
  return !!key && bundled.has(key) && find(key) === bundled.get(key);
}

// The archive's GAME.ALL holds the game's models and sounds for its films
// that came without a pack, and for the bundled ones. A game folder is
// more complete.
function sharedPack(key) {
  return !game.size && archive && (library === archive || isBundled(key)) ?
    archive.get("GAME.ALL") : undefined;
}

function findPack(key) {
  return find(key.replace(filmName, ".ALL")) || sharedPack(key);
}

// The packs of bundled films only add models to the game's.
function isPlayable(key) {
  return !!(game.size || sharedPack(key) || !isBundled(key) && findPack(key));
}

function availableFilms() {
  const available = [...new Map([...bundled, ...game, ...library])].filter(([key]) => filmName.test(key));
  const playable = ([key]) => isPlayable(key);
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

function remoteFile(url, name, integrity) {
  return {name, integrity, read: async () => {
    try {
      const file = await fetch(url, {integrity});
      if (!file.ok) throw new Error(file.statusText);
      return new Uint8Array(await file.arrayBuffer());
    } catch {
      throw new Error("Could not download or verify " + name + ". Try reloading the page.");
    }
  }};
}

// See tools/film-index.py.
async function loadBundled() {
  const response = await fetch(new URL("index.json", bundledBase));
  if (!response.ok) throw new Error("Cannot read the index of bundled films.");
  for (const [file, {integrity, info}] of Object.entries(await response.json())) {
    const name = "Recut/" + file;
    bundled.set(name.toUpperCase(), remoteFile(new URL(file, bundledBase), name, integrity));
    if (info) catalog[integrity] = {...info, image: new URL(info.thumb, bundledBase).href};
  }
  listFilms();
  openPending();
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
    entries.set(name.toUpperCase(), remoteFile(url, name, integrity));
  }
  if (!entries.size) return;
  catalog = {...await described, ...catalog};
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
  openPending();
}

ui.archive.onclick = () => working(async () => {
  await reader?.close();
  reader = null;
  library = archive;
  ui.filter.value = "";
  listFilms();
  rerouted = !!pending;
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
    // The address changed meanwhile, or a new collection may have its film.
    if (rerouted) {
      rerouted = false;
      if (pending) openPending();
      else route();
    }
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
    rerouted = !!pending;
  });
}

function companion(name, filename) {
  const files = isBundled(name) ? archive : library;
  const parts = name.split("/");
  parts.pop();
  while (parts.length) {
    const file = files.get(parts.join("/") + "/" + filename);
    if (file) return file;
    parts.pop();
  }
  return files.get(filename) || files.get("FILMS/NEWPLAY/" + filename) ||
    [...files].find(([key]) => key.endsWith("/" + filename))?.[1];
}

// The resource ids of a MAKEONE pack, see docs/formats/all.txt.
function packKeys(data) {
  const view = new DataView(data.buffer, data.byteOffset, data.byteLength);
  const count = Math.min(view.getUint16(0, true), (data.byteLength - 2) >> 1);
  return Array.from({length: count}, (_, i) => view.getUint16(2 + 2 * i, true));
}

// Combines two packs. The second one's members win.
function mergePacks(...packs) {
  const members = new Map();
  for (const data of packs) {
    const view = new DataView(data.buffer, data.byteOffset, data.byteLength);
    const keys = packKeys(data);
    keys.forEach((key, i) => {
      const at = 2 + 2 * keys.length + 4 * i;
      members.set(key, data.subarray(view.getUint32(at, true), view.getUint32(at + 4, true)));
    });
  }
  const sorted = [...members].sort(([a], [b]) => a - b);
  let end = 6 + 6 * sorted.length;
  const out = new Uint8Array(sorted.reduce((size, [, member]) => size + member.length, end));
  const view = new DataView(out.buffer);
  view.setUint16(0, sorted.length, true);
  sorted.forEach(([key, member], i) => {
    view.setUint16(2 + 2 * i, key, true);
    view.setUint32(2 + 2 * sorted.length + 4 * i, end, true);
    out.set(member, end);
    end += member.length;
  });
  view.setUint32(2 + 6 * sorted.length, end, true);
  return out;
}

// Reads a film and what it needs, by path below a directory of its own.
// Only copy selected resources, under fixed paths. ZIP names never
// become paths in the player's filesystem.
async function loadFilm(name) {
  const film = find(name);
  if (!film) throw new Error("This film is no longer open.");
  const pack = findPack(name);
  let packed = pack && await pack.read();
  // A pack without a palette only adds a film's own models to the game.
  let whole = packed && packKeys(packed).includes(0x8042);
  const shared = packed && !whole && sharedPack(name);
  if (shared) {
    packed = mergePacks(await shared.read(), packed);
    whole = true;
  }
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
  return {key: name, film, path, files};
}

function describe(key) {
  const film = find(key);
  if (!film.card) drawCard(key, film);
  const {name, info, card} = film;
  shown = key;
  document.title = info.title + " · " + pageTitle;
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
function showFilm({key, film}) {
  // The collection may have changed while the film loaded.
  if (find(key) !== film) return;
  address(filmLink(key));
  describe(key);
  report(film.name);
}

// Links name a film by its path in the collection and may add a time,
// such as #film=Recut/PELICAN.FLM&t=48.5. The part after the # never
// reaches the server and does not reload the page.
function filmLink(key, seconds) {
  return "#film=" + (find(key)?.name || key).split("/").map(encodeURIComponent).join("/") +
    (seconds ? "&t=" + seconds : "");
}

// Accepts 65.5, 65s, 1m5s and 1:05.
function parseTime(text) {
  if (/^\d+(:\d+){1,2}(\.\d+)?$/.test(text))
    return text.split(":").reduce((sum, part) => sum * 60 + +part, 0);
  const match = /^(?:(\d+)h)?(?:(\d+)m)?(?:(\d+(?:\.\d+)?)s?)?$/.exec(text);
  return match ? 3600 * (match[1] || 0) + 60 * (match[2] || 0) + +(match[3] || 0) : 0;
}

function readLink() {
  const link = new URLSearchParams(location.hash.slice(1));
  const name = link.get("film");
  return name ? {name, key: name.toUpperCase(), start: parseTime(link.get("t") || "")} : undefined;
}

// Shows a link in the address bar, as a new entry in the history.
function address(link) {
  pending = undefined;
  if (link !== location.hash)
    history.pushState(null, "", link || location.pathname + location.search);
}

// Follow the address after an edit, a link, or the back button.
function route() {
  if (busy) {
    rerouted = true;
    return;
  }
  const link = readLink();
  pending = undefined;
  if (!link) {
    if (shown) unload(0);
  } else if (frame && link.key === shown) {
    frame.contentWindow.filmSeek = link.start;
  } else {
    pending = link;
    openPending();
    if (pending) missingFilm();
  }
}

// Open the film from the address once a collection has it.
function openPending() {
  if (!pending) return;
  if (busy) {
    rerouted = true;
    return;
  }
  const {key, start} = pending;
  if (!filmName.test(key) || !find(key) || !isPlayable(key)) return;
  pending = undefined;
  if (navigator.userActivation?.hasBeenActive) {
    play(key, start);
    return;
  }
  // Browsers keep a page silent until the first click, so ask for one.
  unload(0);
  describe(key);
  ui.watch.hidden = ui.screen.hidden = ui.start.hidden = false;
  ui.start.textContent = start ? "▶ Play from " + clock(Math.floor(start)) : "▶ Play";
  ui.start.onclick = () => busy || play(key, start);
  report(find(key).name);
}

function missingFilm() {
  report(find(pending.key) ? "Add a game folder to play " + pending.name + "." :
    pending.name + " is not in this collection. Open the ZIP, files or game folder that has it.");
}

async function copyLink(button, seconds) {
  const link = filmLink(shown, seconds);
  const label = button.dataset.label = button.dataset.label || button.textContent;
  try {
    await navigator.clipboard.writeText(new URL(link, location.href).href);
    button.textContent = "Link copied";
  } catch {
    // Plain HTTP pages have no clipboard.
    history.replaceState(null, "", link);
    button.textContent = "Link is in the address bar";
  }
  setTimeout(() => { button.textContent = label; }, 2000);
}

ui.link.onclick = () => copyLink(ui.link);
ui.timeLink.onclick = () =>
  copyLink(ui.timeLink, Math.floor((frame.contentWindow.filmTime || 0) * 10) / 10);
window.addEventListener("hashchange", route);

const play = (name, start) => working(async () => {
  unload(0);
  const film = find(name);
  describe(name);
  ui.watch.hidden = ui.screen.hidden = false;
  window.scrollTo(0, 0);
  report("Loading " + film.name + "…");
  vrBlocked("The film is still loading. Try again once it plays.");
  // A fresh document owns SDL's callbacks, WebGL context, audio and
  // linear memory. Removing it releases the entire previous session.
  const files = await loadFilm(name);
  if (shown !== name) return;  // Closed meanwhile
  window.playback = {...files, start};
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

pending = readLink();
Promise.all([
  loadBundled().catch(error => console.warn(error)),
  loadArchive().catch(error => console.warn("Local files only.", error))
]).then(() => {
  if (pending && !busy) missingFilm();
});
