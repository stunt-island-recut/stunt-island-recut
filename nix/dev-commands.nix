# SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later

# The commands of the development shell, from gamepkgstd (DEV-1 to DEV-9):
# <game>-configure, -build, -run and -run-gdb. The projects have copies of this
# file in nix/: change it there first.
#
#   dev = import ./nix/dev-commands.nix { inherit pkgs; game = "wrf"; };
#   devShells.default = pkgs.mkShell {
#     inputsFrom = [ wrf ];
#     packages = dev.packages ++ [ ... ];
#     inherit (dev) shellHook;
#   };
{ pkgs
, game # the name of the program
, binary ? game # below the build directory
, build ? null # shell commands that build in $build from $source, instead of CMake
, cmakeFlags ? [ ]
, buildType ? "RelWithDebInfo" # emulators are too slow in Debug
, libraries ? [ ] # that are loaded by name, as in postFixup of the package
}:
let
  inherit (pkgs) lib;
  prefix = lib.toUpper (lib.replaceStrings [ "-" ] [ "_" ] game);
  command = name: text: pkgs.writeShellScriptBin "${game}-${name}" ''
    set -euo pipefail
    if [ -z "''${${prefix}_SOURCE:-}" ]; then
      echo "${game}-${name}: ${prefix}_SOURCE is not set; enter the shell with: nix develop" >&2
      exit 1
    fi
    source=''$${prefix}_SOURCE
    build=''${${prefix}_BUILD_DIR:-/tmp/${game}-build}
    ${text}
  '';
  configure = command "configure" (if build != null then ''
    mkdir -p "$build"
  '' else ''
    cmake -S "$source" -B "$build" -G Ninja \
      -DCMAKE_BUILD_TYPE="''${CMAKE_BUILD_TYPE:-${buildType}}" \
      -DCMAKE_EXPORT_COMPILE_COMMANDS=ON ${lib.escapeShellArgs cmakeFlags} "$@"
    # For clangd. Anything else of that name stays.
    if [ ! -e "$source/build" ] && [ ! -L "$source/build" ]; then
      ln -s "$build" "$source/build"
    fi
  '');
  builder = command "build" (if build != null then ''
    mkdir -p "$build"
    ${build}
  '' else ''
    home=$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$build/CMakeCache.txt" 2>/dev/null || true)
    if [ -n "$home" ] && [ "$(realpath -m "$home")" != "$(realpath "$source")" ]; then
      echo "${game}-build: $build belongs to $home." >&2
      echo "Set ${prefix}_BUILD_DIR to another directory, or remove that one." >&2
      exit 1
    fi
    if [ ! -e "$build/build.ninja" ]; then
      ${configure}/bin/${game}-configure
    fi
    cmake --build "$build" "$@"
  '');
  run = command "run" ''
    ${builder}/bin/${game}-build
    exec "$build/${binary}" "$@"
  '';
  runGdb = command "run-gdb" ''
    ${builder}/bin/${game}-build
    exec ${pkgs.gdb}/bin/gdb -q \
      -ex "set pagination off" \
      -ex "set confirm off" \
      -ex "set debuginfod enabled off" \
      -ex run \
      -ex 'python
    try:
      if int(gdb.parse_and_eval("$_exitcode")) == 0:
        gdb.execute("quit")
    except Exception:
      pass
    ' \
      --args "$build/${binary}" "$@"
  '';
in {
  packages = [ configure builder run runGdb pkgs.gdb pkgs.ccache ]
    ++ lib.optionals (build == null) [ pkgs.cmake pkgs.ninja ];
  shellHook = ''
    export ${prefix}_SOURCE="$PWD"
    export ${prefix}_BUILD_DIR="''${${prefix}_BUILD_DIR:-/tmp/${game}-build}"
  '' + lib.optionalString (libraries != [ ]) ''
    export LD_LIBRARY_PATH=${lib.makeLibraryPath libraries}''${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
  '';
}
