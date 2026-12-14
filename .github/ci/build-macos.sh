#!/bin/bash
# Linux arm64 -> macOS arm64. Use only the open SDK and the target Qt
# frameworks. None of the Mac executables in Qt's distribution run here.
set -euo pipefail
tools="$PWD/build-ci/tools"
mkdir -p "$tools"/{qt,osxcross,bin}
export PATH="$tools/osxcross/target/bin:$tools/bin:$PATH"

download() {
    curl -fLsS --retry 3 "$1" -o "$tools/$2"
    echo "$3  $tools/$2" | sha256sum --check
}

download https://github.com/tpoechtrager/osxcross/archive/b33c43447090a204d16faa54b0cbeccd063b8c5c.tar.gz \
    osxcross.tar.gz 7407e98f45cd71bff6cb079a9a8d5fab31b9f9fbd483ea4d5a54f6aba9660196
tar -xf "$tools/osxcross.tar.gz" --strip-components=1 -C "$tools/osxcross"
sdk=MacOSX26.5-open-sdk-232a9d8.tar.xz
download "https://github.com/tpoechtrager/osxcross-open-sdk/releases/download/232a9d8/$sdk" \
    "osxcross/tarballs/$sdk" e05e37e1f41d77b72fd74ad2ed952439b1f15e2fca50abe3cb943e90348fbff2
UNATTENDED=1 ENABLE_ARCHS=arm64 BUILD_FLAVOR=llvm ENABLE_REPLACEMENT_LIPO=0 \
    DEFAULT_DEPLOYMENT_TARGET=26.0 "$tools/osxcross/build.sh"

# The open SDK exports Foundation functions. Add the class references
# declared in osxcross/Foundation/Foundation.h for Rapport's macos.mm.
sed -i '/^    symbols:/i\    objc-classes: [ NSBundle, NSData, NSDictionary, NSFileManager, NSLocale, NSNumber, NSProcessInfo, NSString, NSURL ]' \
    "$tools/osxcross/target/SDK/MacOSX26.5.sdk/System/Library/Frameworks/Foundation.framework/Foundation.tbd"

qt=https://download.qt.io/online/qtsdkrepository/mac_x64/desktop/qt6_6121/qt6_6121/qt.qt6.6121.clang_64
download "$qt/6.12.1-0-202611180803qtbase-MacOS-MacOS_26-Clang-MacOS-MacOS_26-X86_64-ARM64.7z" \
    qtbase.7z e62976c77ce878b1aa04eac204a5e77eafe08cba7aae7fbf545f00b7df12978c
7z x -y -o"$tools/qt" "$tools/qtbase.7z"

download https://github.com/indygreg/apple-platform-rs/releases/download/apple-codesign/0.29.0/apple-codesign-0.29.0-aarch64-unknown-linux-musl.tar.gz \
    codesign.tar.gz 4af92c87ddf52f5f2d1258a3b4e56c7dcb8f1b2468df744976c5f139e031961f
tar -xf "$tools/codesign.tar.gz" --strip-components=1 -C "$tools/bin" --wildcards '*/rcodesign'
download https://github.com/deploymenttheory/go-macos-pkg/releases/download/v0.7.3/macospkg_0.7.3_linux_arm64.tar.gz \
    pkg.tar.gz 7d1b19eab42c14c8cc99df60f80ea9313ca1b5b8e0f9d88785895ebf1357807f
tar -xf "$tools/pkg.tar.gz" -C "$tools/bin" macospkg

# ICNS stores PNG chunks with big-endian lengths including the chunk header.
python3 - "$tools/Tortilla.icns" <<'PY'
import pathlib, struct, sys
def chunk(kind, data):
    return struct.pack(">4sI", kind, len(data) + 8) + data
icons = {16: b'icp4', 32: b'icp5', 64: b'icp6', 128: b'ic07', 256: b'ic08', 512: b'ic09'}
data = b''.join(chunk(kind, pathlib.Path(f'data/icons/hicolor/{n}x{n}/apps/tortilla.png').read_bytes())
                for n, kind in icons.items())
pathlib.Path(sys.argv[1]).write_bytes(chunk(b'icns', data))
PY

# Fetch the pinned static libgit2. Network operations use the user's Git.
support="$PWD/.github/ci/osxcross"
arm64-apple-darwin25.5-cmake -S . -B build-ci -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=26.0 \
    -DCMAKE_MODULE_PATH="$support" -DQT_ROOT="$tools/qt" -DTORTILLA_ICNS="$tools/Tortilla.icns" \
    -DCMAKE_CXX_FLAGS="-I$support -include $support/pipe.h -F$tools/qt/lib" \
    -DCMAKE_OBJCXX_FLAGS="-I$support" -DCMAKE_EXE_LINKER_FLAGS="-F$tools/qt/lib" \
    -DCMAKE_CXX_STANDARD_LIBRARIES="-lobjc -framework CoreFoundation" \
    -DCMAKE_DISABLE_FIND_PACKAGE_PkgConfig=ON -DUSE_HTTPS=OFF -DUSE_SHA256=Builtin \
    -DREGEX_BACKEND=builtin -DUSE_ICONV=OFF
cmake --build build-ci --target tortilla --parallel "$(nproc)"
