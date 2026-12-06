#!/usr/bin/env bash
set -euo pipefail

artifacts=$(cd "$1" && pwd -P)
mkdir -p "$2"
dist=$(cd "$2" && pwd -P)

# Verify the Switch 2 audit outputs before including them in the release.
(
    cd "$artifacts/wiliwili-plus"
    sha256sum -c SHA256SUMS
)
cp "$artifacts/wiliwili-plus/"{wiliwili.nro,wiliwili-switch2-sd.zip,wiliwili-switch2-debug-symbols.tar.gz,BUILDINFO.json} "$dist/"

# Keep the app, dependency packages and public certificate together.
uwp="$artifacts/wiliwili-uwp-X64"
if [[ -z $(find "$uwp" -type f \( -name '*.msix' -o -name '*.msixbundle' -o -name '*.appx' \) \
    -not -path '*/Dependencies/*' -print -quit) ]]; then
    echo "Missing UWP install package" >&2
    exit 1
fi
(cd "$uwp" && zip -qr "$dist/wiliwili-uwp-X64.zip" .)

for artifact in "$artifacts"/wiliwili-*; do
    name=${artifact##*/}
    case "$name" in
        wiliwili-plus|wiliwili-uwp-X64) ;;
        wiliwili-Windows-*)
            test -s "$artifact/wiliwili.exe"
            (cd "$artifact" && zip -q "$dist/$name.zip" wiliwili.exe wiliwili.pdb README.md)
            ;;
        wiliwili-NintendoSwitch-*)
            test -s "$artifact/wiliwili.nro"
            zip -jq "$dist/$name.zip" "$artifact/wiliwili.nro"
            ;;
        wiliwili-PSVita-*) cp "$artifact/"*.vpk "$dist/$name.vpk" ;;
        wiliwili-PS4-*) cp "$artifact/"*.pkg "$dist/$name.pkg" ;;
        wiliwili-macOS-*) cp "$artifact/"*.dmg "$dist/$name.dmg" ;;
        wiliwili-Linux-*) cp "$artifact/"*.flatpak "$dist/$name.flatpak" ;;
        *) echo "Unexpected artifact: $name" >&2; exit 1 ;;
    esac
done

(
    cd "$dist"
    sha256sum -- * > SHA256SUMS
    sha256sum -c SHA256SUMS
)
