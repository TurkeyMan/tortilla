#!/bin/bash
# Use the pinned static libgit2 so the bundle only needs system libraries.
set -euo pipefail
cmake -S . -B build-ci -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_OSX_DEPLOYMENT_TARGET=27.0 -DCMAKE_OSX_ARCHITECTURES=arm64 \
    -DCMAKE_DISABLE_FIND_PACKAGE_PkgConfig=ON -DCMAKE_DISABLE_FIND_PACKAGE_libgit2=ON \
    -DUSE_HTTPS=OFF -DUSE_SHA256=Builtin -DREGEX_BACKEND=builtin \
    -DRAPPORT_EXAMPLES=ON
cmake --build build-ci --target tortilla tortilla-welcome-test tortilla-log-test \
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
# A merge at the top, and a file changed only in the oldest commit.
(
    git init -q -b main "$scratch/history"
    cd "$scratch/history"
    echo root >root.txt
    git add root.txt
    git commit -qm "Root commit"
    for n in {1..32}; do git commit -q --allow-empty -m "Change $n"; done
    git switch -qc topic
    echo topic >topic.txt
    git add topic.txt
    git commit -qm "Topic"
    git switch -q main
    git commit -q --allow-empty -m "Main"
    git merge -q --no-ff topic -m "Merge topic"
)
build-ci/bin/tortilla-log-test "$scratch" build-ci/log.png

for test in tortilla-tests tortilla-rebase-tests; do
    mkdir "$scratch/$test"
    "build-ci/bin/$test" "$scratch/$test"
done
