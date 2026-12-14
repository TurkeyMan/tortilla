#!/bin/bash
# Use the pinned static libgit2 so the bundle only needs system libraries.
set -euo pipefail
cmake -S . -B build-ci -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_OSX_DEPLOYMENT_TARGET=27.0 -DCMAKE_OSX_ARCHITECTURES=arm64 \
    -DCMAKE_DISABLE_FIND_PACKAGE_PkgConfig=ON -DCMAKE_DISABLE_FIND_PACKAGE_libgit2=ON \
    -DUSE_HTTPS=OFF -DUSE_SHA256=Builtin -DREGEX_BACKEND=builtin \
    -DRAPPORT_EXAMPLES=ON
cmake --build build-ci --target tortilla tortilla-welcome-test tortilla-log-test tortilla-windows-test \
    tortilla-remote-test tortilla-shell-probe tortilla-tests tortilla-rebase-tests \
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
# Finder uses the shell provider's roots and badge artwork.
(
    export XDG_CONFIG_HOME="$scratch/config"
    mkdir -p "$XDG_CONFIG_HOME/tortilla"
    printf 'log.recentRepositories=%s\t%s\n' "$scratch/a repo" "$scratch/another" >"$XDG_CONFIG_HOME/tortilla/settings"
    build-ci/bin/tortilla-shell-probe --configuration >"$scratch/provider"
    grep -Fx "directory $scratch/a repo" "$scratch/provider"
    grep -Fx "directory $scratch/another" "$scratch/provider"
    for kind in clean added modified conflicted; do
        grep -Fx "badge $kind tortilla-badge-$kind" "$scratch/provider"
    done
)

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

# Drive both ends of a remote workflow locally, without network credentials.
(
    export HOME="$scratch/home" GIT_CONFIG_NOSYSTEM=1 GIT_ALLOW_PROTOCOL=file
    mkdir -p "$HOME"
    remote_test() {
        build-ci/bin/tortilla-remote-test "$scratch" "$1"
    }
    git init -q -b main "$scratch/seed"
    seed="$scratch/seed"
    repo="$scratch/origin"
    bare="$scratch/origin.git"
    echo base >"$seed/file"
    git -C "$seed" add file
    git -C "$seed" commit -qm Initial
    git clone -q --bare "$seed" "$bare"
    remote_test clone
    git -C "$repo" config user.name "Tortilla CI"
    git -C "$repo" config user.email ci@tortilla.invalid
    base=$(git -C "$repo" rev-parse HEAD)
    git -C "$seed" commit -q --allow-empty -m Incoming
    git -C "$seed" push -q "$bare" main
    incoming=$(git -C "$seed" rev-parse HEAD)
    remote_test fetch
    test "$(git -C "$repo" rev-parse origin/main)" = "$incoming"
    test "$(git -C "$repo" rev-parse HEAD)" = "$base"
    remote_test pull
    test "$(git -C "$repo" rev-parse HEAD)" = "$incoming"
    remote_test branch
    remote_test switch
    test "$(git -C "$repo" branch --show-current)" = topic
    echo topic >"$repo/file"
    git -C "$repo" commit -qam Topic
    remote_test tag
    topic=$(git -C "$repo" rev-parse HEAD)
    test "$(git -C "$repo" rev-parse v1)" = "$topic"
    git -C "$repo" switch -q main
    remote_test merge
    test "$(git -C "$repo" rev-parse HEAD)" = "$topic"
    remote_test push
    test "$(git -C "$bare" rev-parse main)" = "$topic"

    # Create a conflict locally and check that Abort Merge restores the file.
    git -C "$repo" switch -qc other "$incoming"
    echo other >"$repo/file"
    git -C "$repo" commit -qam Other
    git -C "$repo" switch -q main
    git -C "$repo" merge other >/dev/null || test -f "$repo/.git/MERGE_HEAD"
    remote_test mergeabort
    test ! -f "$repo/.git/MERGE_HEAD"
    test "$(cat "$repo/file")" = topic

    test "$(remote_test username)" = "test answer"
    test "$(remote_test password)" = "test answer"
    test "$(remote_test host)" = no
    code=0
    remote_test cancel >"$scratch/answer" || code=$?
    test "$code" = 1
    test ! -s "$scratch/answer"

    code=0
    TORTILLA_ASKPASS=never build-ci/bin/Tortilla.app/Contents/MacOS/Tortilla \
        "Password for test:" >"$scratch/answer" || code=$?
    test "$code" = 1
    test ! -s "$scratch/answer"
)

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
