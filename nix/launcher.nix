# SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later

# The launcher, the metainfo and the icons of the program in share/ (INT-6),
# from data/. From gamepkgstd. The projects have copies of this file in nix/:
# change it there first.
#
#   launcher = import ./nix/launcher.nix { inherit pkgs; game = "wrf"; };
#   ...
#   postInstall = launcher.install;
{ pkgs
, game # the app ID, INT-1
, data ? ../data
}:
let
  share = pkgs.runCommand "${game}-launcher" {
    nativeBuildInputs = [ pkgs.desktop-file-utils pkgs.appstream ];
  } ''
    install -Dm644 ${data}/${game}.desktop -t $out/share/applications
    install -Dm644 ${data}/${game}.metainfo.xml -t $out/share/metainfo
    install -Dm644 ${data}/icons/${game}.svg -t $out/share/icons/hicolor/scalable/apps
    for size in 16 24 32 48 64 128 256; do
      install -Dm644 ${data}/icons/${game}-$size.png \
        $out/share/icons/hicolor/''${size}x$size/apps/${game}.png
    done
    desktop-file-validate $out/share/applications/${game}.desktop
    # An ID without a domain is meant to be (INT-1).
    # Nor does every game have a home page yet.
    appstreamcli validate --no-net \
      --override=cid-desktopapp-is-not-rdns=info,url-homepage-missing=info \
      $out/share/metainfo/${game}.metainfo.xml
  '';
in {
  inherit share;
  install = ''
    mkdir -p $out/share
    cp -r --no-preserve=mode ${share}/share/. $out/share/
  '';
}
