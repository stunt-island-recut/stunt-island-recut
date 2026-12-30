# SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later
{
  description = "Stunt Island SDL3 video and DOS reference tooling";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs = { self, nixpkgs }:
    let
      filmSources = "user_dirs.c startup_report.c open-dirs.c cockpit.c film-player.c film-audio.c film-pcm.c film-synth.c mesh.c film-pack.c island.c mz.c video.c";
      wasmFor = system: import ./wasm.nix {
        pkgs = nixpkgs.legacyPackages.${system};
        sources = filmSources;
        inherit version;
      };
      forLinux = nixpkgs.lib.genAttrs [ "x86_64-linux" "aarch64-linux" ];
      versionBase = nixpkgs.lib.fileContents ./VERSION;
      version =
        if nixpkgs.lib.hasInfix "-dev" versionBase
        then "${versionBase}.${toString (self.revCount or 0)}+g${self.shortRev or self.dirtyShortRev or "dirty"}"
        else versionBase;
    in {
      packages = forLinux (system:
        let
          pkgs = nixpkgs.legacyPackages.${system};
          mkLauncher = { name, executable, directoryArg ? "GAME_DIRECTORY",
                         directoryDescription ? "Extracted game directory",
                         defaultDirectory ? "StuntIsl" }: pkgs.writeShellApplication {
            inherit name;
            runtimeInputs = [ pkgs.dosbox-x ];
            text = ''
              case ''${1:-} in
                -h|--help)
                  cat <<'HELP'
Run ${executable} in DOSBox-X.

Usage: ${name} [--] [${directoryArg} [DOS_ARGUMENTS...]]

  ${directoryArg}   ${directoryDescription}. Defaults to ${defaultDirectory}.
  DOS_ARGUMENTS    Additional simple DOS argument tokens.
  -h, --help       Show this help and exit.
  --               Treat the next argument as the directory.
HELP
                  exit 0
                  ;;
                --) shift ;;
                -*) printf '%s: unknown option %q. See --help.\n' "${name}" "$1" >&2; exit 2 ;;
              esac

              data_dir="''${1:-${defaultDirectory}}"
              if (( $# )); then
                shift
              fi
              if [[ ! -d "$data_dir" || ! -f "$data_dir/${executable}" ]]; then
                printf '%s: expected %s in %s\n' "${name}" "${executable}" "$data_dir" >&2
                exit 1
              fi

              command="${executable}"
              for argument in "$@"; do
                if [[ ! "$argument" =~ ^[a-zA-Z0-9_./\\-]+$ ]]; then
                  printf '%s: unsupported DOS argument %q\n' "${name}" "$argument" >&2
                  exit 2
                fi
                command+=" $argument"
              done

              cd -- "$data_dir"
              exec dosbox-x -defaultconf -fastlaunch -exit \
                -c 'mount c .' -c 'c:' -c "$command"
            '';
          };
          stunt-island-dosbox = mkLauncher { name = "stunt-island-dosbox"; executable = "STUNT.EXE"; };
          playone-dosbox = mkLauncher { name = "playone-dosbox"; executable = "PLAYONE.EXE"; };
          makeone-dosbox = mkLauncher { name = "makeone-dosbox"; executable = "MAKEONE.EXE"; };
          stunt-editor = mkLauncher {
            name = "stunt-editor";
            executable = "SD.EXE";
            directoryArg = "EDITOR_DIRECTORY";
            directoryDescription = "Stunt Island editor directory";
            defaultDirectory = "../sitools";
          };
          mkNative = name: sources: libraries: modules:
          let
            # In src/, for the package and the development shell
            compile = text: out: ''
          "$CC" -O2 -std=c17 -Wall -Wextra -DSTUNT_VERSION='"${text}"' ${pkgs.lib.optionalString (modules != "") "$(pkg-config --cflags ${modules})"} \
            -o ${out} ${sources} ${pkgs.lib.optionalString (modules != "") "$(pkg-config --libs ${modules})"} -lm
            '';
          in pkgs.stdenv.mkDerivation {
            passthru = { inherit compile; };
            pname = name;
            inherit version;
            src = ./src;
            strictDeps = true;
            nativeBuildInputs = [ pkgs.pkg-config ];
            buildInputs = libraries;
            buildPhase = ''
              runHook preBuild
              ${compile version name}
              runHook postBuild
            '';
            installPhase = ''
              runHook preInstall
              install -Dm755 ${name} "$out/bin/${name}"
              runHook postInstall
            '';
            meta = {
              mainProgram = name;
              license = pkgs.lib.licenses.gpl3Plus;
            };
          };
          stunt-extract = pkgs.stdenv.mkDerivation {
            pname = "stunt-extract";
            inherit version;
            src = ./tools;
            strictDeps = true;
            nativeBuildInputs = [ pkgs.makeWrapper ];
            installPhase = ''
              runHook preInstall
              install -Dm644 extract-assets.py dump-set.py -t "$out/share/stunt-island"
              makeWrapper ${pkgs.python3}/bin/python3 "$out/bin/stunt-extract" \
                --add-flags "$out/share/stunt-island/extract-assets.py"
              runHook postInstall
            '';
            meta.mainProgram = "stunt-extract";
          };
          patch3 = pkgs.writeShellApplication {
            name = "stunt-patch3";
            runtimeInputs = [ pkgs.coreutils pkgs.unzip ];
            text = builtins.readFile ./tools/patch3.sh;
          };
          stunt-map = mkNative "stunt-map" "island-map.c island.c mesh.c film-pack.c mz.c signature.c" [ ] "";
          frame-viewer = mkNative "stunt-frame-viewer" "frame-viewer.c video.c"
            [ pkgs.sdl3 ] "sdl3";
          renderSources = "${filmSources} signature.c cpu.c vr.c";
          wasm = wasmFor system;
          renderLibraries = [ pkgs.sdl3 pkgs.libglvnd pkgs.fluidsynth pkgs.openxr-loader ];
          renderModules = "sdl3 glesv2 fluidsynth openxr";
          # SteamVR loads these libraries by name. vr.c preloads them
          # from the wrapped executable's RUNPATH.
          vrRunpath = name: ''
            patchelf --add-rpath ${pkgs.lib.makeLibraryPath [ pkgs.libuuid pkgs.libglvnd pkgs.vulkan-loader ]} \
              "$out/bin/.${name}-wrapped"
          '';
          film-player = (mkNative "stunt-film" "film-main.c ${renderSources}"
            renderLibraries renderModules).overrideAttrs (old: {
              nativeBuildInputs = old.nativeBuildInputs ++ [ pkgs.makeWrapper ];
              postFixup = (old.postFixup or "") + vrRunpath "stunt-film";
              postInstall = ''
                wrapProgram "$out/bin/stunt-film" \
                  --prefix PATH : ${pkgs.lib.makeBinPath [ pkgs.innoextract pkgs.coreutils pkgs.xvfb-run ]} \
                  --set STUNT_MESA_DRIVERS ${pkgs.mesa}/lib/dri \
                  --set STUNT_MESA_EGL ${pkgs.mesa}/share/glvnd/egl_vendor.d/50_mesa.json \
                  --set-default STUNT_SOUNDFONT \
                  "${pkgs.soundfont-generaluser-gs}/share/soundfonts/GeneralUser-GS.sf2"
              '';
            });
          stunt-island = (mkNative "stunt-island"
            "startup-probe.c game_data.c dos.c sound.c midi.c controls.c flight.c render.c hires.c report.c scene.c wide.c launch.c live.c hud.c ${renderSources}"
            (renderLibraries ++ [ pkgs.libx11 ]) "${renderModules} egl glx").overrideAttrs (old: {
              nativeBuildInputs = old.nativeBuildInputs ++ [ pkgs.makeWrapper ];
              postFixup = (old.postFixup or "") + vrRunpath "stunt-island";
              postInstall = (import ./nix/launcher.nix { inherit pkgs; game = "stunt-island"; }).install + ''
                wrapProgram "$out/bin/stunt-island" \
                  --prefix PATH : ${pkgs.lib.makeBinPath [ pkgs.innoextract pkgs.coreutils ]} \
                  --set-default STUNT_SOUNDFONT \
                  "${pkgs.soundfont-generaluser-gs}/share/soundfonts/GeneralUser-GS.sf2"
              '';
            });
          stunt-editor-sdl3 = pkgs.writeShellApplication {
            name = "stunt-editor-sdl3";
            text = ''
              exec ${pkgs.lib.getExe stunt-island} --editor "$@"
            '';
          };
          capture-reference = pkgs.stdenv.mkDerivation {
            pname = "stunt-island-reference-capture";
            inherit version;
            src = ./tools;
            strictDeps = true;
            nativeBuildInputs = [ pkgs.pkg-config ];
            buildInputs = [ pkgs.sdl2-compat ];
            buildPhase = ''
              runHook preBuild
              "$CC" -Wall -Wextra -shared -fPIC $(pkg-config --cflags sdl2) \
                -o capture.so capture-reference.c $(pkg-config --libs sdl2) -ldl
              runHook postBuild
            '';
            installPhase = ''
              runHook preInstall
              install -Dm755 capture.so "$out/lib/capture.so"
              install -Dm644 reference.conf "$out/share/stunt-island/reference.conf"
              runHook postInstall
            '';
          };
        in {
          inherit stunt-island-dosbox playone-dosbox makeone-dosbox stunt-editor stunt-editor-sdl3 capture-reference frame-viewer film-player stunt-island patch3 stunt-extract stunt-map;
          film-player-wasm = wasm.site;
          website = pkgs.runCommand "stunt-island-recut-website" { } ''
            install -Dm644 ${./website}/* -t "$out"
            cp -r ${wasm.site} "$out/film-player"
            install -Dm644 ${./films}/*.{FLM,ALL} ${./sets}/*.SET -t "$out/downloads"
            for file in "$out"/{index.html,film-player/index.html} \
                "$out"/film-player/assets-*/{library.js,zip.min.js,player.html,webxr.js,player.js,player.wasm,GeneralUser-GS.sf2,films/index.json}; do
              test -s "$file"
            done
          '';
          sdl3-wasm = wasm.sdl;
          default = stunt-island;
        });

      apps = forLinux (system:
        let
          packages = nixpkgs.lib.genAttrs [ "stunt-island-dosbox" "playone-dosbox" "makeone-dosbox" ]
            (name: {
              type = "app";
              program = nixpkgs.lib.getExe self.packages.${system}.${name};
              meta.description = "Run the original DOS program in DOSBox-X";
            });
          native = {
            type = "app";
            program = nixpkgs.lib.getExe self.packages.${system}.stunt-island;
            meta.description = "Run the original executable with the SDL3 startup host";
          };
        in packages // {
          default = native;
          film-player-wasm = (wasmFor system).serve;
          stunt-editor = {
            type = "app";
            program = nixpkgs.lib.getExe self.packages.${system}.stunt-editor;
            meta.description = "Run the Stunt Island development editor in DOSBox-X";
          };
          stunt-island = native;
          stunt-editor-sdl3 = {
            type = "app";
            program = nixpkgs.lib.getExe self.packages.${system}.stunt-editor-sdl3;
            meta.description = "Run the Stunt Island development editor with SDL3";
          };
          patch3 = {
            type = "app";
            program = nixpkgs.lib.getExe self.packages.${system}.patch3;
            meta.description = "Apply Disney Patch #3 to a fresh copy of the game data";
          };
          stunt-extract = {
            type = "app";
            program = nixpkgs.lib.getExe self.packages.${system}.stunt-extract;
            meta.description = "Extract Stunt Island resources and convert known payloads";
          };
          stunt-map = {
            type = "app";
            program = nixpkgs.lib.getExe self.packages.${system}.stunt-map;
            meta.description = "Draw a top-down map of the island and the props of a .SET scene";
          };
          frame-viewer = {
            type = "app";
            program = nixpkgs.lib.getExe self.packages.${system}.frame-viewer;
            meta.description = "Display a VGA indexed frame with SDL3";
          };
        });

      devShells = forLinux (system:
        let
          pkgs = nixpkgs.legacyPackages.${system};
          inherit (self.packages.${system}) stunt-island film-player;
          dev = import ./nix/dev-commands.nix {
            inherit pkgs;
            game = "stunt-island";
            libraries = [ pkgs.libuuid pkgs.libglvnd pkgs.vulkan-loader ];
            build = ''
              cd "$source/src"
              (
                ${stunt-island.compile "'\"$(cat ../VERSION)\"'" "\"$build/stunt-island\""}
              ) &
              ${film-player.compile "'\"$(cat ../VERSION)\"'" "\"$build/stunt-film\""}
              wait $!
              cd - > /dev/null
            '';
          };
        in {
          default = pkgs.mkShell {
            inputsFrom = [ stunt-island ];
            packages = dev.packages ++ [ pkgs.innoextract pkgs.python3 ];
            shellHook = dev.shellHook + ''
              export STUNT_SOUNDFONT="''${STUNT_SOUNDFONT-${pkgs.soundfont-generaluser-gs}/share/soundfonts/GeneralUser-GS.sf2}"
            '';
          };
        });

      checks = forLinux (system:
        let pkgs = nixpkgs.legacyPackages.${system};
        in self.packages.${system} // import ./nix/checks.nix {
          inherit pkgs self version;
          programs = { stunt-island = self.packages.${system}.stunt-island; stunt-film = self.packages.${system}.film-player; };
        });
    };
}
