# SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later

case ${1:-} in
    -h|--help)
        cat <<'HELP'
Install Disney Patch #3 into a separate copy of the game.

Usage: stunt-patch3 [--] GAME_DIRECTORY SIPatch.zip NEW_GAME_DIRECTORY

  GAME_DIRECTORY      Extracted game directory containing STUNT.EXE and RES.
  SIPatch.zip         Disney's official Patch #3 archive.
  NEW_GAME_DIRECTORY  Destination that does not exist. Its parent must exist.
  -h, --help          Show this help and exit.
  --                  Treat all remaining arguments as paths.
HELP
        exit 0
        ;;
    --) shift ;;
    -*) printf 'stunt-patch3: unknown option %q. See --help.\n' "$1" >&2; exit 2 ;;
esac

if (( $# != 3 )); then
    printf 'stunt-patch3: expected a game directory, patch ZIP, and destination. See --help.\n' >&2
    exit 2
fi

source_dir=$(realpath -e -- "$1")
archive=$(realpath -e -- "$2")
destination=$(realpath -m -- "$(dirname -- "$3")")/$(basename -- "$3")
if [[ ! -f "$source_dir/STUNT.EXE" || ! -d "$source_dir/RES" || -L "$source_dir/RES" ]]; then
    printf 'stunt-patch3: expected STUNT.EXE and a RES directory under %q.\n' "$source_dir" >&2
    exit 1
fi
if [[ -e "$destination" || -L "$destination" ]]; then
    printf 'stunt-patch3: destination already exists: %q\n' "$destination" >&2
    exit 1
fi
if [[ "$destination" == "$source_dir/"* ]]; then
    printf 'Place the destination outside the original game directory.\n' >&2
    exit 1
fi

scratch=$(mktemp -d -- "$(dirname -- "$destination")/.stunt-patch3.XXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
cp -a -- "$source_dir" "$scratch/game"

install_part() {
    local part=$1 member
    shift
    unzip -p "$archive" "$part" > "$scratch/part.zip"
    for member in "$@"; do
        unzip -p "$scratch/part.zip" "$member" > "$scratch/replacement"
        mv -fT -- "$scratch/replacement" "$scratch/game/$member"
    done
}

install_part P3-SI1.EXE RES/MUSIC2.ESS
install_part p3-si2.exe RES/MUSIC1.ESS
install_part p3-si3.exe RES/SPRITES.RES
install_part p3-si4.exe RES/COMMNSND.SMP RES/SNDFX2.SMP
install_part p3-si5.exe INSTALL.CFG INSTALL.EXE MAKEONE.EXE PLAYONE.EXE STUNT.EXE WSTUNT.EXE
mv -T --update=none-fail -- "$scratch/game" "$destination"
printf 'Patched game installed in %s\n' "$destination"
