#!/bin/bash

set -e
scriptdir="$( cd "$(dirname "$0")" ; pwd -P )"

#
#   Work out the OS so that we can change actions per OS where necessary.
#
shopt -s nocasematch
case "$(uname -a)" in
  *darwin*)
    OS="mac"
    ;;
  *linux*)
    OS="linux"
    ;;
  cygwin*|mingw32*|msys*|mingw*)
    OS="windows"
    ;;
  *)
    OS="unknown"
    ;;
esac

VERBOSE_FLAGS=
HELP=false

#
#   Work out which options are on the command line.
#
for i in "$@"
do
case $i in
    -v|--verbose)
    VERBOSE_FLAGS=--verbose
    ;;
    -h|--help)
    HELP=true
    ;;
    *)
    printf "Unknown command line option ($i).\n"
    printf "Run run-checks.sh --help for information on valid options.\n"
    exit 1
    ;;
esac
done

if $HELP; then
    echo "$0: Run code checks."
    echo ""
    echo "Options:"
    echo "-h | --help             Display this message"
    echo "-v | --verbose          Execute in verbose mode (useful for debugging)"
    echo ""
    exit 0
fi


SOURCE_DIR=$scriptdir

#
#   Our code is everything under these directories.  libyaml and libcyaml are vendored third
#   party code and are not checked.  Every C and C++ source and header is checked, so a new
#   subdirectory or file type is picked up without changing this list.
#
CHECK_DIRECTORIES=("F7MeadowOS" "apps/system/hcom")
EXCLUDE_DIRECTORIES=("F7MeadowOS/libyaml" "F7MeadowOS/libcyaml")

cd "$SOURCE_DIR"

echo "Running cppcheck"

CPPCHECK_EXCLUDES=()
for directory in "${EXCLUDE_DIRECTORIES[@]}"
do
    CPPCHECK_EXCLUDES+=("-i$directory")
done

#
#   Give cppcheck the NuttX configuration and include paths used by the build so that it sees the
#   CONFIG_* symbols and the chip, board and Meadow macros.  NuttX's own headers are not analysed
#   (--config-exclude and the nuttx suppression) as they are not our code.
#
#   hcom_nuttx_shared.h holds ###...### placeholders that build.sh stamps at build time.  cppcheck
#   analyses the __CPPCHECK__ branch of that header, which has dummy values, but --force also tries
#   the unstamped branch and reports a syntaxError there, so that error is suppressed for this file.
#
CPPCHECK_CONFIG=(
    "--include=nuttx/include/nuttx/config.h"
    "-Inuttx/include"
    "-Inuttx"
    "-Inuttx/arch/arm/src/chip"
    "-Inuttx/boards/arm/stm32f7/stm32f777zit6-meadow/include"
    "-IF7MeadowOS/include"
    "--config-exclude=nuttx"
    "--suppress=*:nuttx/*"
    "--suppress=syntaxError:F7MeadowOS/include/meadow/hcom_nuttx_shared.h"
)

if [ ! -f nuttx/include/nuttx/config.h ]; then
    echo "nuttx/include/nuttx/config.h not found, run ./build.sh --configure first."
    exit 1
fi

cppcheck --error-exitcode=1 --quiet --check-level=exhaustive --force --inline-suppr "${CPPCHECK_CONFIG[@]}" "${CPPCHECK_EXCLUDES[@]}" "${CHECK_DIRECTORIES[@]}"

echo "Running clang-format"
FIND_EXCLUDES=()
for directory in "${EXCLUDE_DIRECTORIES[@]}"
do
    FIND_EXCLUDES+=(-path "$directory" -prune -o)
done

FORMAT_FILES=()
while IFS= read -r -d '' file
do
    FORMAT_FILES+=("$file")
done < <(find "${CHECK_DIRECTORIES[@]}" "${FIND_EXCLUDES[@]}" -type f \( -name '*.c' -o -name '*.h' -o -name '*.cpp' -o -name '*.hpp' \) -print0 | sort -z)

if [ ${#FORMAT_FILES[@]} -eq 0 ]; then
    echo "No source files found to check."
    exit 1
fi
clang-format --dry-run --Werror $VERBOSE_FLAGS "${FORMAT_FILES[@]}"
