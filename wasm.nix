# SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>

{ pkgs, sources }:
let
  # The Nix store cache is read-only. emcc also needs to cache the
  # system libraries for the selected WebGL and Asyncify options.
  setup = ''
    export EM_CACHE="$TMPDIR/emcache"
    cp -r ${pkgs.emscripten}/share/emscripten/cache "$EM_CACHE"
    chmod -R u+w "$EM_CACHE"
  '';
  sdl = pkgs.stdenv.mkDerivation {
    pname = "sdl3-wasm";
    inherit (pkgs.sdl3) version src;
    nativeBuildInputs = [ pkgs.emscripten pkgs.cmake pkgs.python3 ];
    dontUseCmakeConfigure = true;
    configurePhase = ''
      ${setup}
      emcmake cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="$out" -DSDL_SHARED=OFF -DSDL_STATIC=ON \
        -DSDL_TESTS=OFF -DSDL_STATIC_PIC=ON
    '';
    buildPhase = ''cmake --build build --parallel "$NIX_BUILD_CORES"'';
    installPhase = ''cmake --install build'';
    dontStrip = true;
  };
  tsf = pkgs.fetchzip rec {
    name = "a3621a19c6504885cd9583e6e26c35bc954fc8ec";
    url = "https://codeload.github.com/schellingb/TinySoundFont/tar.gz/${name}";
    extension = "tar.gz";
    sha256 = "1vwng62x03wcqk22dwd704li8129n562sk8mbpzs35z9anbbpwjv";
  };
  zip = pkgs.fetchzip {
    name = "zip.js-2.8.11.tgz";
    url = "https://registry.npmjs.org/@zip.js/zip.js/-/zip.js-2.8.11.tgz";
    sha256 = "1z4pplfcnskg0ry6lxxpvm61r54hha17v6346b4a4xjmv11wz4lq";
  };
  site = pkgs.stdenv.mkDerivation {
    pname = "stunt-film-wasm";
    version = "0.1.0";
    src = ./src;
    nativeBuildInputs = [ pkgs.emscripten pkgs.python3 ];
    buildPhase = ''
      ${setup}
      emcc -std=c17 -O3 -Wall -Wextra -I${sdl}/include -isystem ${tsf} \
        film-main.c webxr.c ${sources} ${sdl}/lib/libSDL3.a -lm \
        -sENVIRONMENT=web -sALLOW_MEMORY_GROWTH \
        -sSTACK_SIZE=4MB -sASYNCIFY -sASYNCIFY_STACK_SIZE=65536 \
        -sASYNCIFY_IMPORTS=wait_for_frame \
        -sEXPORTED_RUNTIME_METHODS=FS -sEXIT_RUNTIME -o player.js
    '';
    doCheck = true;
    checkPhase = ''
      ${pkgs.nodejs}/bin/node ${./tools/test-webxr.mjs} ${./web/webxr.js}
    '';
    installPhase = ''
      install -Dm644 player.js player.wasm ${./web}/* ${zip}/dist/zip.min.js \
        ${pkgs.soundfont-generaluser-gs}/share/soundfonts/GeneralUser-GS.sf2 -t "$out"
      install -m644 ${zip}/LICENSE "$out/zip.js-LICENSE"
      install -m644 ${tsf}/LICENSE "$out/TinySoundFont-LICENSE"
    '';
    dontStrip = true;
  };
in {
  inherit site sdl;
  serve = {
    type = "app";
    program = toString (pkgs.writeShellScript "serve-stunt-film" ''
      set -eu
      root=${site}
      archive="$PWD/../stunt-island-archive/public/files"
      if [ -f "$archive/index.json" ]; then
        # Mirror the two Pages sites locally without copying the archive
        # into the Nix store or exposing either repository's .git directory.
        export PATH=${pkgs.coreutils}/bin:$PATH
        root=$(mktemp -d)
        trap 'rm -rf -- "$root"' EXIT
        ln -s ${site}/* "$root/"
        mkdir "$root/stunt-island-archive"
        ln -s "$archive" "$root/stunt-island-archive/files"
      fi
      ${pkgs.python3}/bin/python3 -m http.server --bind 127.0.0.1 \
        --directory "$root" "''${1:-8000}"
    '');
    meta.description = "Serve the WebAssembly film player on localhost";
  };
}
