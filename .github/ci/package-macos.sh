#!/bin/bash
# Create a flat Installer package from the OSXCross build on Linux.
set -euo pipefail
tools="$PWD/build-ci/tools"
export PATH="$tools/bin:$PATH"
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
contents="$app/Contents"
qt="$tools/qt"
for name in QtCore QtDBus QtGui QtWidgets QtPrintSupport; do
    framework="$contents/Frameworks/$name.framework"
    src="$qt/lib/$name.framework/Versions/A"
    mkdir -p "$framework/Versions/A"
    cp -a "$src/Resources" "$framework/Versions/A/"
    llvm-lipo "$src/$name" -thin arm64 -output "$framework/Versions/A/$name"
    ln -s A "$framework/Versions/Current"
    ln -s "Versions/Current/$name" "$framework/$name"
    ln -s Versions/Current/Resources "$framework/Resources"
done
for plugin in platforms/libqcocoa.dylib styles/libqmacstyle.dylib imageformats/libq{gif,ico,jpeg}.dylib; do
    mkdir -p "$contents/PlugIns/${plugin%/*}"
    llvm-lipo "$qt/plugins/$plugin" -thin arm64 -output "$contents/PlugIns/$plugin"
done
printf '[Paths]\nPlugins = PlugIns\n' >"$contents/Resources/qt.conf"
cp LICENSE "$contents/Resources/Tortilla-LICENSE"
cp rapport/LICENSE "$contents/Resources/Rapport-LICENSE"
cp build-ci/_deps/tortilla_libgit2-src/COPYING "$contents/Resources/libgit2-COPYING"

# Ad hoc sign the complete bundle, including the embedded Qt frameworks.
rcodesign sign "$app"
mkdir -p dist
out="dist/tortilla-$version-macos-arm64.pkg"
macospkg build "$stage/root" "$out" --identifier org.tortilla.Tortilla \
    --version "$base" --install-location /Applications --min-os-version 26.0
# Check the paths the installer will actually lay down. Every non-system
# dependency must resolve within the app, including Qt's own dependencies.
macospkg expand --full "$out" "$stage/expanded"
contents="$stage/expanded/Payload/Tortilla.app/Contents"
test -x "$contents/MacOS/Tortilla"
test -f "$contents/PlugIns/platforms/libqcocoa.dylib"
for binary in "$contents/MacOS/Tortilla" "$contents"/PlugIns/*/*.dylib "$contents"/Frameworks/*/Versions/A/Qt*; do
    llvm-lipo "$binary" -verify_arch arm64
    llvm-otool -L "$binary" | awk 'NR > 1 { print $1 }' | while read -r lib; do
        case "$lib" in
          /System/Library/*|/usr/lib/*) continue ;;
          @rpath/*) [ ! -f "$contents/Frameworks/${lib#@rpath/}" ] || continue ;;
        esac
        echo "::error::$binary needs $lib" >&2
        exit 1
    done
done
chmod 644 "$out"
ls -lh "$out"
