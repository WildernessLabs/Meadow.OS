#!/bin/bash
#
#   Install or remove the station's launchd services.  They are daemons that run as this user, so
#   they start at boot without anyone logging in.  Uses sudo.
#
#       station service install fixtures              the test servers, always running
#       station service install JOB HOUR MINUTE       run jobs/JOB.yaml every day at that time
#       station service remove fixtures|JOB
#       station service status
#
scriptdir="$( cd "$(dirname "$0")" ; pwd -P )"
STATION_ROOT="${STATION_ROOT:-$HOME/teststation}"
PREFIX=com.meadow.teststation

usage() {
  sed -n '3,10s/^#  *//p' "$0"
  exit 2
}

install_service() {
  local name="$1" arguments="$2" when="$3"
  local label="$PREFIX.$name" file
  file=$(mktemp -t "$label") || exit 1
  cat > "$file" << END
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key><string>$label</string>
    <key>UserName</key><string>$(id -un)</string>
    <key>EnvironmentVariables</key>
    <dict>
        <key>HOME</key><string>$HOME</string>
        <key>STATION_ROOT</key><string>$STATION_ROOT</string>
    </dict>
    <key>ProgramArguments</key>
    <array>
        <string>/bin/bash</string>
        <string>$scriptdir/station</string>
$arguments
    </array>
$when
    <key>StandardOutPath</key><string>$STATION_ROOT/logs/$name.log</string>
    <key>StandardErrorPath</key><string>$STATION_ROOT/logs/$name.log</string>
</dict>
</plist>
END
  plutil -lint -s "$file" || exit 1
  if [ -n "$STATION_PRINT_ONLY" ]; then
    cat "$file"
    return
  fi
  sudo launchctl bootout "system/$label" 2> /dev/null
  sudo install -m 644 -o root -g wheel "$file" "/Library/LaunchDaemons/$label.plist" &&
    sudo launchctl bootstrap system "/Library/LaunchDaemons/$label.plist" && echo "installed $label"
}

case "$1" in
  install)
    if [ "$2" = fixtures ] && [ $# -eq 2 ]; then
      install_service fixtures "        <string>fixtures</string>" "    <key>KeepAlive</key><true/>"
    else
      [ $# -eq 4 ] || usage
      case "$2$3$4" in *[!A-Za-z0-9_-]*) usage ;; esac
      [ -f "$STATION_ROOT/jobs/$2.yaml" ] || { echo "no $STATION_ROOT/jobs/$2.yaml" >&2; exit 1; }
      install_service "$2" "        <string>run</string><string>$2</string><string>--wait</string><string>21600</string>" \
        "    <key>StartCalendarInterval</key><dict><key>Hour</key><integer>$3</integer><key>Minute</key><integer>$4</integer></dict>"
    fi
    ;;
  remove)
    case "$2" in ""|*[!A-Za-z0-9_-]*) usage ;; esac
    sudo launchctl bootout "system/$PREFIX.$2"
    sudo rm -f "/Library/LaunchDaemons/$PREFIX.$2.plist"
    ;;
  status)
    for file in /Library/LaunchDaemons/$PREFIX.*.plist; do
      [ -f "$file" ] || { echo "no services installed"; break; }
      label=$(basename "$file" .plist)
      echo "$label: $(launchctl print "system/$label" 2> /dev/null | awk -F' = ' '/^\tstate/ { print $2 }')"
    done
    ;;
  *)
    usage
    ;;
esac
