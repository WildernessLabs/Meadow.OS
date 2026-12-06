#!/bin/bash
#
#   Run clang-tidy over the Wilderness Labs C sources and list what it finds.
#
#   Checks F7MeadowOS (less the vendored libyaml and libcyaml) and apps/system/hcom.
#
#   clang-tidy reads the compile commands of a build: run scripts/clion_compile_commands.sh
#   first, which builds under bear and writes compile_commands.json in the workspace root (see
#   Documentation/CLion.md).  Those commands are for arm-none-eabi-gcc, which clang cannot use
#   as they are, so the database clang-tidy reads is made from them in .clang-tidy-database and
#   remade whenever compile_commands.json changes.
#
#   clang-tidy is taken from $CLANG_TIDY if set, then the path, then Homebrew's llvm
#   (brew install llvm), then the copy bundled with CLion.  It must support the ARM target;
#   the ESP-IDF esp-clang one does not.  --fix also needs clang-apply-replacements, which
#   Homebrew's llvm provides.
#
#   The clang-tidy workflow (.github/workflows/clang-tidy.yml) runs clang-tidy-ci.sh, which
#   uses clang-tidy 23 from apt.llvm.org (DockerFiles/ClangTidy/Dockerfile) and fails on any
#   issue.  Other versions can report different issues: LLVM 22 reports
#   readability-implicit-bool-conversion for C logical expressions returned as bool, which
#   LLVM 23 and later do not.
#

scriptdir="$( cd "$(dirname "$0")" ; pwd -P )"

CHECKS=
OUTPUT=
SUMMARY=false
FIX=false
FAIL=false
REMAKE_DATABASE=false
JOBS=8
FILES=
HELP=false

#
#   Checks used when neither --checks nor a .clang-tidy file says otherwise.
#
DEFAULT_CHECKS='-*,bugprone-*,performance-*,readability-*'

#
#   Work out which options are on the command line.
#
for i in "$@"
do
case $i in
    -c=*|--checks=*)
    CHECKS="${i#*=}"
    ;;
    -o=*|--output=*)
    OUTPUT="${i#*=}"
    ;;
    -s|--summary)
    SUMMARY=true
    ;;
    --fix)
    FIX=true
    ;;
    --fail)
    FAIL=true
    ;;
    -d|--database)
    REMAKE_DATABASE=true
    ;;
    -j=*|--jobs=*)
    JOBS="${i#*=}"
    ;;
    -h|--help)
    HELP=true
    ;;
    -*)
    echo "Unknown command line option ($i)."
    echo "Run clang-tidy.sh --help for information on valid options."
    exit 1
    ;;
    *)
    if [ -n "$FILES" ]; then
        echo "Only one file pattern can be given; use a regular expression such as '(espcp|hcom_nx)/'."
        exit 1
    fi
    FILES="$i"
    ;;
esac
done

if $HELP; then
    echo "$0: Run clang-tidy and list the issues it finds."
    echo ""
    echo "Usage: clang-tidy.sh [options] [FILES]"
    echo ""
    echo "FILES is a regular expression matched against the full path of each source file,"
    echo "for example 'espcp/', 'meadow_os/meadow_sdmmc\\.c' or '(espcp|hcom/esp32)/'.  Quote it."
    echo "Without it, every source in F7MeadowOS (less libyaml and libcyaml) and"
    echo "apps/system/hcom is checked.  Headers are checked through the sources that include them."
    echo ""
    echo "Options:"
    echo "-c=LIST | --checks=LIST  Checks to run, in clang-tidy form: '-*,readability-*,-readability-magic-numbers'"
    echo "                         Default: a .clang-tidy file if there is one, otherwise"
    echo "                         $DEFAULT_CHECKS"
    echo "-o=FILE | --output=FILE  Write the issue list to FILE instead of the terminal"
    echo "-s | --summary           Also print how many issues each check and each file has"
    echo "--fix                    Apply the fixes clang-tidy offers.  Review them, and run the checks"
    echo "                         again: one fix can make another possible"
    echo "--fail                   Exit with status 1 if there are any issues or compiler errors, for CI"
    echo "-d | --database          Remake the clang-tidy compile database even if it looks current"
    echo "-j=N | --jobs=N          Number of files to check at once (default $JOBS)"
    echo "-h | --help              Display this message"
    echo ""
    echo "Examples:"
    echo "  ./clang-tidy.sh --summary"
    echo "  ./clang-tidy.sh --checks='-*,readability-isolate-declaration' 'espcp/'"
    echo "  ./clang-tidy.sh --checks='-*,readability-braces-around-statements' --fix 'meadow_os/meadow_sdmmc\\.c'"
    echo ""
    exit 0
fi

#
#   Find clang-tidy.
#
if [ -z "$CLANG_TIDY" ]; then
    for candidate in "$(command -v clang-tidy)" \
                     /opt/homebrew/opt/llvm/bin/clang-tidy \
                     /usr/local/opt/llvm/bin/clang-tidy \
                     /Applications/CLion.app/Contents/bin/clang/mac/aarch64/bin/clang-tidy \
                     /Applications/CLion.app/Contents/bin/clang/mac/x64/bin/clang-tidy
    do
        if [ -n "$candidate" ] && [ -x "$candidate" ]; then
            CLANG_TIDY="$candidate"
            break
        fi
    done
fi
if [ -z "$CLANG_TIDY" ] || [ ! -x "$CLANG_TIDY" ]; then
    echo "clang-tidy not found.  Install it (brew install llvm) or set CLANG_TIDY to its path."
    exit 1
fi

APPLY_REPLACEMENTS=
if $FIX; then
    for candidate in "$(dirname "$CLANG_TIDY")/clang-apply-replacements" \
                     "$(command -v clang-apply-replacements)" \
                     /opt/homebrew/opt/llvm/bin/clang-apply-replacements \
                     /usr/local/opt/llvm/bin/clang-apply-replacements
    do
        if [ -n "$candidate" ] && [ -x "$candidate" ]; then
            APPLY_REPLACEMENTS="$candidate"
            break
        fi
    done
    if [ -z "$APPLY_REPLACEMENTS" ]; then
        echo "--fix needs clang-apply-replacements, which is not installed (brew install llvm)."
        exit 1
    fi
fi

#
#   Make the database clang-tidy reads from the one the build wrote.  Only our sources are
#   kept, and their gcc commands are changed into ones clang can use:
#
#     - clang is told the target (arm-none-eabi);
#     - gcc only options (--param, -Wa,..., -mtune) are dropped;
#     - -Werror is dropped, so compiler warnings are listed rather than stopping the file;
#     - warnings clang does not know (-Wno-psabi and others) are not reported;
#     - gcc's own include directories (stdarg.h, and newlib's math.h) are added after the
#       others, as gcc searches them, since not every clang-tidy has clang's built in headers
#       (CLion's does not).
#
SOURCE_DATABASE=$scriptdir/compile_commands.json
DATABASE_DIR=$scriptdir/.clang-tidy-database
DATABASE=$DATABASE_DIR/compile_commands.json

if [ ! -f "$SOURCE_DATABASE" ]; then
    echo "No compile_commands.json in the workspace root.  Make one first:"
    echo "  scripts/clion_compile_commands.sh"
    exit 1
fi

#
#   compile_commands.json is only written by scripts/clion_compile_commands.sh, so it goes out
#   of date when the build files change: a source added or removed, include paths or options
#   altered, or the configuration changed.  Warn when any of those files is newer than it.
#   The check is a warning only: switching branches also makes files newer.
#
STALE_FILES=$(cd "$scriptdir" && find build.sh scripts/configuration_tweaks.sh \
                   F7MeadowOS apps/system/hcom nuttx/boards/arm/stm32f7/stm32f777zit6-meadow \
                   nuttx/boards/arm/stm32f7/common/Makefile \
                   \( -path F7MeadowOS/libyaml -o -path F7MeadowOS/libcyaml \) -prune -o \
                   -type f \( -name build.sh -o -name configuration_tweaks.sh -o -name Make.defs \
                              -o -name Makefile -o -name Kconfig -o -name defconfig \) \
                   -newer "$SOURCE_DATABASE" -print 2> /dev/null | sort)
if [ -n "$STALE_FILES" ]; then
    echo "Warning: these build files are newer than compile_commands.json, which may be out of date:"
    echo "$STALE_FILES" | head -10 | sed 's/^/  /'
    if [ "$(echo "$STALE_FILES" | wc -l)" -gt 10 ]; then
        echo "  ... and $(( $(echo "$STALE_FILES" | wc -l) - 10 )) more"
    fi
    echo "Remake it with scripts/clion_compile_commands.sh if the results look wrong."
    echo ""
fi

if [ ! -f "$DATABASE" ] || [ "$SOURCE_DATABASE" -nt "$DATABASE" ] || [ "$0" -nt "$DATABASE" ]; then
    REMAKE_DATABASE=true
fi
if $REMAKE_DATABASE; then
    mkdir -p "$DATABASE_DIR"
    python3 -I - "$scriptdir" "$SOURCE_DATABASE" "$DATABASE" << 'EOF' || exit 1
import json
import os
import subprocess
import sys

root, source, output = sys.argv[1:4]


def CompilerIncludes(compiler, cache={}):
    """
    Return the directories the compiler searches for <...> by itself, in its order.
    """
    if compiler not in cache:
        try:
            result = subprocess.run([compiler, '-xc', '-E', '-v', os.devnull],
                                    capture_output=True, text=True)
            lines = result.stderr.splitlines()
        except OSError:
            sys.exit('Cannot run %s to find its include directories.' % compiler)
        directories = []
        inList = False
        for line in lines:
            if line.startswith('#include <...> search starts here'):
                inList = True
            elif line.startswith('End of search list'):
                inList = False
            elif inList:
                directories.append(os.path.normpath(line.strip()))
        cache[compiler] = directories
    return cache[compiler]

INCLUDE = (os.path.join(root, 'F7MeadowOS') + '/', os.path.join(root, 'apps/system/hcom') + '/')
EXCLUDE = (os.path.join(root, 'F7MeadowOS/libyaml') + '/', os.path.join(root, 'F7MeadowOS/libcyaml') + '/')

#
#   Options that clang does not understand or that should not apply here.  Matched as prefixes.
#
DROP = ('--param', '-Wa,', '-mtune=', '-Werror')

with open(source) as f:
    entries = json.load(f)

kept = {}
for e in entries:
    path = os.path.realpath(e['file'])
    if (not path.startswith(INCLUDE)) or path.startswith(EXCLUDE) or (path in kept):
        continue
    args = ['clang', '--target=arm-none-eabi']
    for a in e['arguments'][1:]:
        if a.startswith(DROP):
            continue
        args.append(a)
    for directory in CompilerIncludes(e['arguments'][0]):
        args += ['-idirafter', directory]
    args.append('-Wno-unknown-warning-option')
    kept[path] = {'directory': e['directory'], 'file': path, 'arguments': args}

if not kept:
    sys.exit('No F7MeadowOS or apps/system/hcom sources in %s; remake it with scripts/clion_compile_commands.sh.' % source)

with open(os.path.join(output), 'w') as f:
    json.dump(list(kept.values()), f, indent=2)

print('clang-tidy database: %d files' % len(kept))
EOF
fi

#
#   Work out which files to check.
#
WORK_DIR=$(mktemp -d)
trap 'rm -rf "$WORK_DIR"' EXIT

PROJECT_SOURCES="^$scriptdir/(F7MeadowOS|apps/system/hcom)/"
if [ -z "$FILES" ]; then
    FILES="$PROJECT_SOURCES"
fi

python3 -I -c '
import json, re, sys
pattern = re.compile(sys.argv[2])
for e in json.load(open(sys.argv[1])):
    if pattern.search(e["file"]):
        print(e["file"])
' "$DATABASE" "$FILES" > "$WORK_DIR/files.txt" || exit 1
FILE_COUNT=$(grep -c . "$WORK_DIR/files.txt")

TIDY_OPTIONS=(-p "$DATABASE_DIR" --quiet)
if [ -n "$CHECKS" ]; then
    TIDY_OPTIONS+=(--checks="$CHECKS")
else
    if [ ! -f "$scriptdir/.clang-tidy" ]; then
        TIDY_OPTIONS+=(--checks="$DEFAULT_CHECKS")
    fi
fi

#
#   Run clang-tidy, JOBS files at a time.  Each file's output goes to its own log so that the
#   lines of two files are not mixed; the issues are picked out of them below.  clang-tidy
#   fails on a file with a compiler error; those are reported below, so its exit status is
#   not needed.
#
mkdir -p "$WORK_DIR/logs" "$WORK_DIR/fixes"
echo "Running clang-tidy for $FILE_COUNT files matching $FILES"
export CLANG_TIDY WORK_DIR FIX
TIDY_OPTIONS_TEXT=$(printf '%q ' "${TIDY_OPTIONS[@]}")
export TIDY_OPTIONS_TEXT
tr '\n' '\0' < "$WORK_DIR/files.txt" | xargs -0 -n 1 -P "$JOBS" bash -c '
    eval "OPTIONS=($TIDY_OPTIONS_TEXT)"
    name=$(printf "%s" "$1" | tr "/" "_")
    if $FIX; then
        OPTIONS+=(--export-fixes="$WORK_DIR/fixes/$name.yaml")
    fi
    "$CLANG_TIDY" "${OPTIONS[@]}" "$1" > "$WORK_DIR/logs/$name.txt" 2>&1
    exit 0
' tidy
cat "$WORK_DIR"/logs/*.txt > "$WORK_DIR/log.txt" 2> /dev/null

#
#   One line per issue, relative to the project, ordered by file, line and column.
#
grep -E ': (warning|error): ' "$WORK_DIR/log.txt" \
    | sed "s|^$scriptdir/||" \
    | sort -u \
    | sort -t: -k1,1 -k2,2n -k3,3n > "$WORK_DIR/issues.txt"

ISSUE_COUNT=$(grep -c ': warning: ' "$WORK_DIR/issues.txt")
ERROR_COUNT=$(grep -c ': error: ' "$WORK_DIR/issues.txt")

if [ -n "$OUTPUT" ]; then
    cp "$WORK_DIR/issues.txt" "$OUTPUT"
    echo "$ISSUE_COUNT issues written to $OUTPUT"
else
    cat "$WORK_DIR/issues.txt"
    echo "$ISSUE_COUNT issues"
fi

if [ "$ERROR_COUNT" -gt 0 ]; then
    echo ""
    echo "$ERROR_COUNT compiler errors: clang could not parse some files, so their issues are missing."
    echo "If the build is current, try --database to remake the compile database."
fi

if $SUMMARY && [ "$ISSUE_COUNT" -gt 0 ]; then
    echo ""
    echo "Issues by check:"
    grep ': warning: ' "$WORK_DIR/issues.txt" | grep -oE '\[[a-z0-9.,-]+\]$' | sort | uniq -c | sort -rn
    echo ""
    echo "Issues by file:"
    grep ': warning: ' "$WORK_DIR/issues.txt" | cut -d: -f1 | sort | uniq -c | sort -rn
fi

#
#   A header included by several sources receives the same fix from each of them;
#   clang-apply-replacements drops the duplicates.
#
if $FIX; then
    echo ""
    if ls "$WORK_DIR"/fixes/*.yaml > /dev/null 2>&1; then
        "$APPLY_REPLACEMENTS" --style=file "$WORK_DIR/fixes" || exit 1
        echo "Review the changes, check them with run-checks.sh and run clang-tidy.sh again."
    else
        echo "No fixes to apply."
    fi
fi

#
#   For CI: any issue fails the run, and so does a compiler error, as the issues in a file
#   clang could not parse are missing from the list.  So does a run that checked no files,
#   which would otherwise pass with nothing found.
#
if $FAIL; then
    if [ "${FILE_COUNT:-0}" -eq 0 ]; then
        echo "No files were checked."
        exit 1
    fi
    if [ "$ISSUE_COUNT" -gt 0 ] || [ "$ERROR_COUNT" -gt 0 ]; then
        exit 1
    fi
fi
exit 0
