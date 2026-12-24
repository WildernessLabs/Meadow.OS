#!/bin/bash
#
#   Locate the .NET Mono runtime checkout and move it to the head of the
#   runtime branch.  Used by build-mono.sh and build-managed-assemblies.sh.
#
#   The runtime is a fork of dotnet/runtime kept outside this repository.  Its
#   location comes from MEADOW_RUNTIME_DIR, or ../runtime (relative to the
#   repository root) when MEADOW_RUNTIME_DIR is not set.  ../runtime is cloned
#   if it does not exist.
#
#   Set MEADOW_RUNTIME_NO_SYNC=1 to build the checkout as it is, for example
#   while developing the runtime.  Set MEADOW_RUNTIME_BRANCH to follow another
#   branch.
#
#   Requires $scriptdir (the repository root) and the colours and fail()
#   function of the calling script.
#
#   On return these are set:
#     RUNTIME_DIR      absolute path of the runtime checkout
#     RUNTIME_COMMIT   its HEAD commit
#     RUNTIME_TREE     its HEAD tree
#

RUNTIME_REPOSITORY=https://github.com/WildernessLabs/runtime.git
RUNTIME_BRANCH="${MEADOW_RUNTIME_BRANCH:-meadow-3.0}"

#
#   Move the checkout to the head of origin/$RUNTIME_BRANCH.  Local work is
#   never discarded: uncommitted changes, or commits on the local branch that
#   are not on origin, stop the build.
#
sync_runtime_checkout() {
  local remote_ref=refs/remotes/origin/$RUNTIME_BRANCH

  printf "Fetching the runtime branch %s\n" "$RUNTIME_BRANCH"
  if ! git -C "$RUNTIME_DIR" fetch --quiet --no-tags origin "+refs/heads/$RUNTIME_BRANCH:$remote_ref"; then
    fail "Cannot fetch $RUNTIME_BRANCH in $RUNTIME_DIR.  Set MEADOW_RUNTIME_NO_SYNC=1 to build the checkout as it is."
  fi
  if [ "$(git -C "$RUNTIME_DIR" rev-parse HEAD)" = "$(git -C "$RUNTIME_DIR" rev-parse "$remote_ref")" ]; then
    return
  fi

  if [ "$(git -C "$RUNTIME_DIR" symbolic-ref -q --short HEAD)" != "$RUNTIME_BRANCH" ]; then
    printf "Switching the runtime checkout to %s\n" "$RUNTIME_BRANCH"
    if git -C "$RUNTIME_DIR" show-ref --verify --quiet "refs/heads/$RUNTIME_BRANCH"; then
      git -C "$RUNTIME_DIR" checkout --quiet "$RUNTIME_BRANCH"
    else
      git -C "$RUNTIME_DIR" checkout --quiet -b "$RUNTIME_BRANCH" --track "origin/$RUNTIME_BRANCH"
    fi
    if [ $? -ne 0 ]; then
      fail "Cannot switch $RUNTIME_DIR to $RUNTIME_BRANCH.  Set MEADOW_RUNTIME_NO_SYNC=1 to build the checkout as it is."
    fi
  fi
  if ! git -C "$RUNTIME_DIR" merge --quiet --ff-only "$remote_ref"; then
    fail "The local $RUNTIME_BRANCH branch in $RUNTIME_DIR has diverged from origin.  Set MEADOW_RUNTIME_NO_SYNC=1 to build it as it is."
  fi
  if [ "$(git -C "$RUNTIME_DIR" rev-parse HEAD)" != "$(git -C "$RUNTIME_DIR" rev-parse "$remote_ref")" ]; then
    fail "The local $RUNTIME_BRANCH branch in $RUNTIME_DIR has commits that are not on origin.  Set MEADOW_RUNTIME_NO_SYNC=1 to build them."
  fi
}

locate_runtime_checkout() {
  RUNTIME_DIR="${MEADOW_RUNTIME_DIR:-$scriptdir/../runtime}"
  if [ -z "${MEADOW_RUNTIME_DIR:-}" ] && [ ! -e "$RUNTIME_DIR" ]; then
    printf "Cloning %s into %s\n" "$RUNTIME_REPOSITORY" "$RUNTIME_DIR"
    if ! git clone --filter=blob:none --branch "$RUNTIME_BRANCH" "$RUNTIME_REPOSITORY" "$RUNTIME_DIR"; then
      fail "Cannot clone the runtime."
    fi
  fi
  if [ ! -f "$RUNTIME_DIR/src/mono/build-nuttx.sh" ]; then
    fail "No runtime checkout at $RUNTIME_DIR.  Set MEADOW_RUNTIME_DIR to the WildernessLabs/runtime checkout."
  fi
  RUNTIME_DIR="$( cd "$RUNTIME_DIR" ; pwd -P )"
  printf "Runtime:   %s\n" "$RUNTIME_DIR"

  local runtime_changes
  runtime_changes=$(git -C "$RUNTIME_DIR" status --porcelain --untracked-files=no 2> /dev/null)
  if [ "${MEADOW_RUNTIME_NO_SYNC:-0}" = "1" ]; then
    printf "Building the runtime checkout as it is (MEADOW_RUNTIME_NO_SYNC=1).\n"
    if [ -n "$runtime_changes" ]; then
      printf "${red}WARNING:${reset} the runtime checkout has local changes.\n"
    fi
  else
    if [ -n "$runtime_changes" ]; then
      fail "The runtime checkout has local changes.  Set MEADOW_RUNTIME_NO_SYNC=1 to build them."
    fi
    sync_runtime_checkout
  fi

  RUNTIME_COMMIT=$(git -C "$RUNTIME_DIR" rev-parse HEAD 2> /dev/null)
  RUNTIME_TREE=$(git -C "$RUNTIME_DIR" rev-parse "HEAD^{tree}" 2> /dev/null)
  printf "Commit:    %s\n" "$(git -C "$RUNTIME_DIR" log -1 --format='%H %s')"
}
