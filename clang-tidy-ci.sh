#!/bin/bash
#
#   Run clang-tidy over the Wilderness Labs sources and fail if it reports anything.
#
#   This is the entry point used by the GitHub Actions workflow (.github/workflows/clang-tidy.yml),
#   and is meant to run inside the clang-tidy image (DockerFiles/ClangTidy/Dockerfile).  It can
#   also be run locally against the same image to reproduce a CI failure:
#
#       docker build -t nuttx-build -f DockerFiles/Build/Dockerfile .
#       docker build -t nuttx-clang-tidy DockerFiles/ClangTidy
#       docker run --rm -v $PWD:/project -w /project -e MEADOW_RUNTIME_DIR=/project/runtime-src \
#           -e MEADOW_RUNTIME_NO_SYNC=1 --user "$(id -u):$(id -g)" nuttx-clang-tidy ./clang-tidy-ci.sh
#
#   MEADOW_RUNTIME_DIR must name a checkout of the Mono runtime inside the mounted tree
#   (the workflow fetches it into runtime-src).
#
#   clang-tidy reads the compile commands of a build, so a full clean build is run under bear
#   (scripts/clion_compile_commands.sh).  That replaces the build outputs and
#   compile_commands.json, so run it in a clone rather than in a tree whose build you want to
#   keep.
#

set -e
scriptdir="$( cd "$(dirname "$0")" ; pwd -P )"
cd "$scriptdir"

echo "Using $("$CLANG_TIDY" --version | grep -m1 -o 'LLVM version [0-9.]*')"

echo "Building under bear for the compile commands"
if ! scripts/clion_compile_commands.sh > /tmp/clang-tidy-build.txt 2>&1; then
    echo "The build failed:"
    tail -40 /tmp/clang-tidy-build.txt
    exit 1
fi
tail -1 /tmp/clang-tidy-build.txt

./clang-tidy.sh --fail --summary --database --jobs=$(nproc)
