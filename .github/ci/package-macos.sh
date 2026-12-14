#!/bin/bash
# A non-relocatable package, even when a development build is on disk.
set -euo pipefail
base=$(sed -n 's/^project(tortilla VERSION \([0-9.]*\).*/\1/p' CMakeLists.txt)
case "${GITHUB_REF:-}" in
  refs/tags/v*)
    version=${GITHUB_REF#refs/tags/v}
    if [ "${version%%-*}" != "$base" ]; then
      echo "::error::Tag v$version doesn't match CMakeLists.txt's version, $base" >&2
      exit 1
    fi ;;
  *) count=$(git -c safe.directory="$PWD" rev-list --count HEAD)
     commit=$(git -c safe.directory="$PWD" rev-parse --short=7 HEAD)
     version="$base.r$count.g$commit" ;;
esac

stage=$(mktemp -d)
trap 'rm -r "$stage"' EXIT
app="$stage/root/Tortilla.app"
mkdir "$stage/root"
cp -a build-ci/bin/Tortilla.app "$app"
cp LICENSE "$app/Contents/Resources/LICENSE"
cp NOTICES.md "$app/Contents/Resources/NOTICES.md"
cp rapport/LICENSE "$app/Contents/Resources/Rapport-LICENSE"
cp build-ci/_deps/tortilla_libgit2-src/COPYING "$app/Contents/Resources/libgit2-COPYING"
codesign --force --sign - "$app"

mkdir -p dist
out="dist/tortilla-$version-macos-arm64.pkg"
pkgbuild --analyze --root "$stage/root" "$stage/components.plist"
plutil -replace 0.BundleIsRelocatable -bool NO "$stage/components.plist"
pkgbuild --root "$stage/root" --component-plist "$stage/components.plist" \
    --identifier org.tortilla.Tortilla --version "$base" --install-location /Applications "$out"

pkgutil --expand-full "$out" "$stage/expanded"
app="$stage/expanded/Payload/Tortilla.app"
codesign --verify --deep --strict "$app"
finder="$app/Contents/PlugIns/TortillaFinder.appex"
shell="$finder/Contents/XPCServices/TortillaShell.xpc"
for binary in "$app/Contents/MacOS/Tortilla" "$finder/Contents/MacOS/TortillaFinder" \
              "$shell/Contents/MacOS/TortillaShell"; do
    lipo "$binary" -verify_arch arm64
    otool -L "$binary" | awk 'NR > 1 && $1 !~ /^\/(System\/Library|usr\/lib)\// {
        print "::error::Unexpected dependency " $1
        exit 1
    }'
done
for badge in clean modified added conflicted; do
    test -s "$finder/Contents/Resources/tortilla-badge-$badge.png"
done
"$app/Contents/MacOS/Tortilla" --which-ui | grep -Fx 'backends: cocoa'
