#!/bin/bash
#
#   Set up a Mac as a Meadow.OS test station.  Safe to run again: each step first checks whether the
#   tool is already there, and leaves it alone when it is.
#
#       ./station setup --check          report what is installed and what is missing; change nothing
#       ./station setup                  install what is missing
#       ./station setup --with-model     also pull the local model (Ollama)
#       ./station setup --with-build     also install the OS build tools (not needed for CI builds)
#
scriptdir="$( cd "$(dirname "$0")" ; pwd -P )"
STATION_ROOT="${STATION_ROOT:-$HOME/teststation}"
MODEL="${STATION_MODEL:-qwen3.5:4b}"
CLI_VERSION="${MEADOW_CLI_VERSION:-3.0.4}"
MANAGED_BRANCH="${MEADOW_MANAGED_BRANCH:-meadow-3.0}"

CHECK=false
WITH_MODEL=false
WITH_BUILD=false
MISSING=0

for i in "$@"
do
case $i in
    --check)
    CHECK=true
    ;;
    --with-model)
    WITH_MODEL=true
    ;;
    --with-build)
    WITH_BUILD=true
    ;;
    *)
    echo "Usage: station setup [--check] [--with-model] [--with-build]"
    [ "$i" = "--help" ] && exit 0
    exit 2
    ;;
esac
done

ok()      { printf "  ok       %s\n" "$1"; }
missing() { printf "  MISSING  %s\n" "$1"; MISSING=$((MISSING + 1)); }
note()    { printf "  note     %s\n" "$1"; }
fail()    { printf "ERROR: %s\n" "$1" >&2; exit 1; }

#
#   need NAME TEST INSTALL: run INSTALL when TEST fails (or only report it, with --check).
#
need() {
  if eval "$2" > /dev/null 2>&1; then
    ok "$1"
    return
  fi
  if $CHECK; then
    missing "$1"
    return
  fi
  printf "  install  %s\n" "$1"
  eval "$3" || fail "could not install $1"
  eval "$2" > /dev/null 2>&1 || fail "$1 was installed but its check still fails: $2"
  ok "$1"
}

[ "$(uname -s)" = Darwin ] || fail "this script is for macOS."
[ "$(id -u)" -ne 0 ] || fail "run this as the station user, not as root."

for brew in /opt/homebrew/bin/brew /usr/local/bin/brew; do
  [ -x "$brew" ] && eval "$("$brew" shellenv)" && break
done
#
#   Use the .NET installation that has SDK 10.  A Mac can have several, and one without SDK 10 that
#   comes first on the PATH hides the right one.
#
DOTNET_DIR="$HOME/.dotnet"
for directory in "$HOME/.dotnet" /usr/local/share/dotnet /opt/homebrew/opt/dotnet/libexec; do
  if [ -x "$directory/dotnet" ] && "$directory/dotnet" --list-sdks | grep -q '^10\.'; then
    DOTNET_DIR="$directory"
    break
  fi
done
export DOTNET_ROOT="$DOTNET_DIR"
export PATH="$DOTNET_DIR:$HOME/.dotnet/tools:$HOME/.local/bin:$PATH"

echo "Machine"
note "$(sysctl -n machdep.cpu.brand_string), $(( $(sysctl -n hw.memsize) / 1073741824 )) GB memory, macOS $(sw_vers -productVersion)"
FREE_GB=$(df -g "$HOME" | awk 'NR == 2 { print $4 }')
if [ "$FREE_GB" -lt 60 ]; then
  note "only $FREE_GB GB free; allow 60 GB for sources, builds, runs and a model"
else
  note "$FREE_GB GB free"
fi
if [ "$(pmset -g | awk '$1 == "sleep" { print $2 }')" = 0 ]; then
  ok "system sleep is off"
elif $CHECK; then
  missing "system sleep is on: a sleeping Mac loses the board"
else
  echo "  Turning system sleep off and restart after a power cut on (asks for your password)."
  sudo pmset -a sleep 0 disksleep 0 autorestart 1 || note "pmset failed; turn sleep off in System Settings"
fi
if fdesetup status 2> /dev/null | grep -q "is On"; then
  note "FileVault is on: after a power cut nothing runs until someone unlocks this Mac"
fi

echo "Base tools"
need "Xcode command line tools" "xcode-select -p" \
     "xcode-select --install; echo 'Finish the installer window, then run setup again.'; false"
if ! command -v brew > /dev/null; then
  if $CHECK; then
    missing "Homebrew"
  else
    fail "install Homebrew first (it is interactive): see https://brew.sh, then run setup again."
  fi
fi
need "git"                 "command -v git"                "brew install git"
need "GitHub CLI"          "command -v gh"                 "brew install gh"
need "tmux"                "command -v tmux"               "brew install tmux"
need "Python 3.11+"        "python3 -c 'import sys; sys.exit(sys.version_info < (3, 11))'" "brew install python3"

echo "Board tools"
need "OpenOCD (STM32)"     "[ -x \"\$(brew --prefix)/bin/openocd\" ]" "brew install open-ocd"
if $WITH_BUILD; then
  need "Arm GNU Toolchain 16" "arm-none-eabi-gcc -dumpversion | grep -q '^16'" "brew install --cask gcc-arm-embedded"
fi
need "arm-none-eabi-gdb"   "arm-none-eabi-gdb --version"   "brew install arm-none-eabi-gdb"
need "arm-none-eabi-nm"    "command -v arm-none-eabi-nm"   "brew install arm-none-eabi-binutils"
need "dfu-util"            "command -v dfu-util"           "brew install dfu-util"
need "uhubctl (USB power)" "command -v uhubctl"            "brew install uhubctl"

echo ".NET and the Meadow CLI"
install_dotnet() {
  local script
  script=$(mktemp -t dotnet-install) || return 1
  curl -fsSL https://dot.net/v1/dotnet-install.sh -o "$script" || return 1
  bash "$script" --channel 10.0 --install-dir "$DOTNET_DIR" || return 1
}
need ".NET SDK 10"         "dotnet --list-sdks | grep -q '^10\\.'" install_dotnet
need "Meadow CLI 3.x"      "meadow --version | grep -q '^3\\.'" \
     "dotnet tool update --global WildernessLabs.Meadow.CLI --version $CLI_VERSION"

if $WITH_BUILD; then
  echo "OS build tools"
  need "CMake"             "command -v cmake"              "brew install cmake"
  need "ninja"             "command -v ninja"              "brew install ninja"
  need "genromfs"          "command -v genromfs"           "brew install genromfs"
  need "xxd"               "command -v xxd"                "brew install vim"
  note "kconfig-tweak and the kconfiglib commands still have to be copied from the development Mac"
fi

echo "Station directory: $STATION_ROOT"
if ! $CHECK; then
  mkdir -p "$STATION_ROOT"/{src/managed,builds,runs,jobs,logs,www,state,secrets}
  chmod 700 "$STATION_ROOT/secrets"
  [ -f "$STATION_ROOT/www/index.html" ] || echo "<html><body>Meadow test station</body></html>" > "$STATION_ROOT/www/index.html"
  [ -f "$STATION_ROOT/station.yaml" ] || cp "$scriptdir/station.example.yaml" "$STATION_ROOT/station.yaml"
  for job in "$scriptdir"/jobs/*.yaml; do
    [ -f "$STATION_ROOT/jobs/$(basename "$job")" ] || cp "$job" "$STATION_ROOT/jobs/"
  done
  cat > "$STATION_ROOT/env.sh" << END
#
#   Written by tools/teststation/setup.sh; sourced by tools/teststation/station.
#
export DOTNET_ROOT="$DOTNET_DIR"
export PATH="$DOTNET_DIR:\$HOME/.dotnet/tools:\$HOME/.local/bin:$(brew --prefix)/bin:/usr/bin:/bin:/usr/sbin:/sbin:/usr/local/bin"
export DOTNET_CLI_TELEMETRY_OPTOUT=1
export MEADOW_TELEMETRY=false
[ -f "\$STATION_ROOT/secrets/gh_token" ] && export GH_TOKEN="\$(cat "\$STATION_ROOT/secrets/gh_token")"
END
fi
need "Python packages"     "$STATION_ROOT/venv/bin/python -c 'import yaml, serial'" \
     "python3 -m venv $STATION_ROOT/venv && $STATION_ROOT/venv/bin/pip install --quiet pyyaml pyserial"

#
#   Sources.  The Meadow.OS and runtime trees that a build is tested with are fetched by
#   "station install", at the commits of that build.
#
echo "Managed sources (branch $MANAGED_BRANCH)"
for repository in Meadow.Core Meadow.Contracts Meadow.Units Meadow.Logging Meadow.Foundation; do
  need "$repository"       "[ -d $STATION_ROOT/src/managed/$repository/.git ]" \
       "git clone --quiet --filter=blob:none --branch $MANAGED_BRANCH https://github.com/WildernessLabs/$repository.git $STATION_ROOT/src/managed/$repository"
done

echo "Agents"
need "Claude Code"         "command -v claude"             "curl -fsSL https://claude.ai/install.sh | bash"
need "Ollama"              "command -v ollama"             "brew install ollama"
if $WITH_MODEL; then
  need "model $MODEL"      "ollama list | grep -q '^$MODEL'" "ollama pull $MODEL"
elif ! ollama list 2> /dev/null | grep -q "^$MODEL"; then
  note "model $MODEL is not pulled (use --with-model), or Ollama is not running"
fi

echo "Accounts"
if gh auth status > /dev/null 2>&1 || [ -s "$STATION_ROOT/secrets/gh_token" ]; then
  ok "GitHub access"
else
  note "no GitHub login: put a read-only token in $STATION_ROOT/secrets/gh_token (mode 600)"
fi
[ -f "$STATION_ROOT/secrets/wifi.config.yaml" ] || note "no $STATION_ROOT/secrets/wifi.config.yaml: needed once to provision WiFi"

echo ""
if [ "$MISSING" -gt 0 ]; then
  echo "$MISSING missing.  Run 'station setup' to install."
  exit 1
fi
$CHECK || echo "Done.  Next: connect one board with its probes, and run 'station ports --save BOARD' (ccm or feather)."
