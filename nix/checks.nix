# SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later

# Checks that every game has, from gamepkgstd (FLAKE-11). The projects have
# copies of this file in nix/: change it there first.
#
#   checks = packages // import ./nix/checks.nix {
#     inherit pkgs self version;
#     programs = { wrf = wrf; };
#   };
{ pkgs
, self
, version # the full one, VER-3
, programs # name of the program = its package
}:
let
  inherit (pkgs) lib;
  each = f: lib.concatStrings (lib.mapAttrsToList (name: package: f name "${package}/bin/${name}") programs);
in {
  version = pkgs.runCommand "check-version" { } (each (name: program: ''
    actual=$(${program} --version)
    if [ "$actual" != "${name} ${version}" ]; then
      echo "${name} --version prints '$actual', not '${name} ${version}'" >&2
      exit 1
    fi
  '') + "touch $out\n");

  # Without a home directory, a display or data, on stdout.
  help = pkgs.runCommand "check-help" { } (each (name: program: ''
    env -u HOME ${program} --help > help.txt
    grep -q ${name} help.txt
    env -u HOME ${program} --show-paths > /dev/null
    if ${program} --no-such-option > /dev/null 2>&1; then
      echo "${name} accepts an unknown option" >&2
      exit 1
    fi
  '') + "touch $out\n");

  reuse = pkgs.runCommand "check-reuse" { nativeBuildInputs = [ pkgs.reuse ]; } ''
    cd ${self}
    reuse lint
    touch $out
  '';
}
