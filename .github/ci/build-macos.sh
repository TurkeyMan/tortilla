#!/bin/bash
# Use the pinned static libgit2 so the bundle only needs system libraries.
set -euo pipefail
cmake -S . -B build-ci -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_OSX_DEPLOYMENT_TARGET=27.0 -DCMAKE_OSX_ARCHITECTURES=arm64 \
    -DCMAKE_DISABLE_FIND_PACKAGE_PkgConfig=ON -DCMAKE_DISABLE_FIND_PACKAGE_libgit2=ON \
    -DUSE_HTTPS=OFF -DUSE_SHA256=Builtin -DREGEX_BACKEND=builtin \
    -DRAPPORT_EXAMPLES=ON
cmake --build build-ci --target tortilla tortilla-welcome-test \
    tortilla-tests tortilla-rebase-tests \
    rapport-demo rapport-frame rapport-canvas --parallel "$(sysctl -n hw.ncpu)"

export RAPPORT_NO_ACTIVATE=1
build-ci/bin/rapport-frame --cycle | grep -E '^cycle: pixels, presented [1-9]'
build-ci/bin/tortilla-welcome-test build-ci/welcome.png

# Git's canonical repository paths must agree with the test directory, even
# when TMPDIR starts with /var (a symlink to /private/var).
export GIT_AUTHOR_NAME="Tortilla CI" GIT_COMMITTER_NAME="Tortilla CI"
export GIT_AUTHOR_EMAIL=ci@tortilla.invalid GIT_COMMITTER_EMAIL=ci@tortilla.invalid
scratch=$(realpath "$(mktemp -d)")
trap 'rm -r "$scratch"' EXIT
for test in tortilla-tests tortilla-rebase-tests; do
    mkdir "$scratch/$test"
    "build-ci/bin/$test" "$scratch/$test"
done
