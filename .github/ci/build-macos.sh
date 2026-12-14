#!/bin/bash
# Use the pinned static libgit2 so the bundle only needs system libraries.
set -euo pipefail
cmake -S . -B build-ci -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_OSX_DEPLOYMENT_TARGET=27.0 -DCMAKE_OSX_ARCHITECTURES=arm64 \
    -DCMAKE_DISABLE_FIND_PACKAGE_PkgConfig=ON -DCMAKE_DISABLE_FIND_PACKAGE_libgit2=ON \
    -DUSE_HTTPS=OFF -DUSE_SHA256=Builtin -DREGEX_BACKEND=builtin \
    -DRAPPORT_EXAMPLES=ON
cmake --build build-ci --target tortilla tortilla-welcome-test tortilla-log-test tortilla-windows-test \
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

# Exercise the file lists, including a multi-row toggle, in a fresh repository.
(
    git init -q -b main "$scratch/changes"
    cd "$scratch/changes"
    git config user.name "Tortilla CI"
    git config user.email ci@tortilla.invalid
    echo original >tracked.txt
    mkdir -p one/two
    echo nested >one/two/file.txt
    git add tracked.txt one/two/file.txt
    git commit -qm Initial
    git branch topic/test
    echo "updated 🥑" >tracked.txt
    echo one >a.txt
    echo two >b.txt
)
changes="$scratch/changes"
for window in status diff add revert commit browser refs settings cancel; do
    build-ci/bin/tortilla-windows-test "$scratch" "$window"
    case "$window" in
        add) test "$(git -C "$changes" diff --cached --name-only)" = a.txt ;;
        revert)
            git -C "$changes" diff --cached --quiet
            test -f "$changes/a.txt"
            ;;
        commit)
            test "$(git -C "$changes" log -1 --format=%s)" = "Native commit"
            test "$(git -C "$changes" diff HEAD^ HEAD --name-only)" = tracked.txt
            ;;
    esac
done

# A rebase onto a diverged main, with a commit dragged in from another branch.
(
    export HOME="$scratch/home" GIT_CONFIG_NOSYSTEM=1 GIT_ALLOW_PROTOCOL=file
    mkdir -p "$HOME"
    git init -q -b main "$scratch/edit"
    test_window="$PWD/build-ci/bin/tortilla-windows-test"
    cd "$scratch/edit"
    echo base >file
    git add file
    git commit -qm base
    git switch -qc extra
    echo extra >extra
    git add extra
    git commit -qm extra
    git rev-parse HEAD >"$scratch/extra"
    git switch -q main
    git branch topic
    echo main >file
    git commit -qam main
    git switch -q topic
    for name in first second; do
        echo "$name" >"$name"
        git add "$name"
        git commit -qm "$name"
    done
    "$test_window" "$scratch" rebase
    test "$(git branch --show-current)" = topic
    test "$(git log -4 --format=%s | paste -sd, -)" = first,second,extra,main
    git switch -qc conflicting main^
    echo other >file
    git commit -qam conflict
    git switch -q topic
    git merge conflicting >/dev/null || test -f .git/MERGE_HEAD
    test -n "$(git ls-files -u)"
    echo resolved >file
    "$test_window" "$scratch" resolve
    test -z "$(git ls-files -u)"
    test "$(git show :file)" = resolved
)

for test in tortilla-tests tortilla-rebase-tests; do
    mkdir "$scratch/$test"
    "build-ci/bin/$test" "$scratch/$test"
done
