#!/bin/sh
# Test of packaging/macos/statusbar-widget-bridge-agent against a scratch
# LaunchAgents directory, a stand-in bridge and a stand-in launchctl that
# records its calls. No launchd needed, so it runs on any system.
# Usage: bridge_agent_test.sh <atdecc-control source dir>
set -eu

SRC="${1:?usage: $0 <atdecc-control source dir>}"
TOOL="$SRC/packaging/macos/statusbar-widget-bridge-agent"
T=$(mktemp -d "${TMPDIR:-/tmp}/bridge-agent.XXXXXX")
trap 'rm -rf "$T"' EXIT

fail() {
    echo "FAIL: $*" >&2
    exit 1
}
expect_eq() {  # expect_eq <what> <expected> <actual>
    [ "$2" = "$3" ] || fail "$1: expected [$2], got [$3]"
}

mkdir -p "$T/bin"
printf '#!/bin/sh\n' > "$T/bin/statusbar-widget-bridge"
chmod +x "$T/bin/statusbar-widget-bridge"
# launchctl: records its arguments; `print` and `bootout` fail unless loaded.
# As launchd does, `bootout` answers before the agent is gone: the agent stays
# loaded until `print` has been asked twice more, and `bootstrap` is refused
# while it is still there.
cat > "$T/launchctl" <<STUB
#!/bin/sh
echo "\$*" >> "$T/launchctl.log"
case "\$1" in
    bootstrap)
        [ -f "$T/refuse-bootstrap" ] && exit 5
        [ -f "$T/loaded" ] && exit 5
        touch "$T/loaded"
        ;;
    bootout)
        [ -f "$T/loaded" ] || exit 3
        [ -f "$T/stuck" ] || echo 2 > "$T/leaving"
        ;;
    print)
        [ -f "$T/loaded" ] || exit 113
        [ -f "$T/leaving" ] || exit 0
        left=\$(cat "$T/leaving")
        if [ "\$left" -le 0 ]; then rm -f "$T/loaded" "$T/leaving"; exit 113; fi
        echo \$((left - 1)) > "$T/leaving"
        ;;
esac
STUB
chmod +x "$T/launchctl"

export STATUSBAR_WIDGET_BRIDGE="$T/bin/statusbar-widget-bridge"
export STATUSBAR_LAUNCH_AGENTS_DIR="$T/LaunchAgents"
export STATUSBAR_LOG_DIR="$T/Logs"
export LAUNCHCTL="$T/launchctl"
export STATUSBAR_UID=501
PLIST="$T/LaunchAgents/com.statusbar.widget-bridge.plist"
SERVICE=gui/501/com.statusbar.widget-bridge
calls() { cat "$T/launchctl.log" 2>/dev/null | tr '\n' ';'; rm -f "$T/launchctl.log"; }
agent() { sh "$TOOL" "$@"; }
# The program arguments of a property list on standard input, on one line.
arguments() {
    sed -n '/<array>/,/<\/array>/p' | sed -n 's/.*<string>\(.*\)<\/string>.*/\1/p' | tr '\n' ' ' | sed 's/ $//'
}
# Fails unless <plist file> parses as a property list: by plutil on a Mac, and
# elsewhere by Python where there is one. Other systems have programs named
# plutil that take other arguments, so the name alone is not asked for.
well_formed() {  # well_formed <plist file>
    if [ "$(uname -s)" = Darwin ]; then
        plutil -lint "$1" > /dev/null || fail "$1 is not a property list"
    elif command -v python3 > /dev/null 2>&1; then
        python3 -I -c 'import plistlib, sys; plistlib.load(open(sys.argv[1], "rb"))' "$1" 2> /dev/null ||
            fail "$1 is not a property list"
    fi
}

# Nothing is installed at the start, and status says so without launchctl.
expect_eq "status before" "not installed" "$(agent status)"
expect_eq "status asked launchctl nothing" "" "$(calls)"

# print: the bridge, the interface, loopback by default; nothing is written.
expect_eq "print default" "$T/bin/statusbar-widget-bridge en7 --listen loopback" "$(agent print en7 | arguments)"
[ ! -e "$PLIST" ] || fail "print wrote the agent's file"
expect_eq "print called launchctl" "" "$(calls)"

# The options are passed as given, in order, after the default listen address.
expect_eq "print options" "$T/bin/statusbar-widget-bridge en7 --listen loopback --port 8089 --backend raw" \
    "$(agent print en7 --port 8089 --backend raw | arguments)"

# A --listen of the caller's is kept and none is added.
expect_eq "print own listen" "$T/bin/statusbar-widget-bridge en7 --port 8089 --listen any" \
    "$(agent print en7 --port 8089 --listen any | arguments)"

# Text with XML's own characters stays one argument.
agent print en7 --manifest '/a&b/<site>/manifest.toml' > "$T/escaped.plist"
well_formed "$T/escaped.plist"
grep -q '<string>/a&amp;b/&lt;site&gt;/manifest.toml</string>' "$T/escaped.plist" || fail "a path is not escaped"

# The label, the log file and the restart keys.
agent print en7 > "$T/plain.plist"
well_formed "$T/plain.plist"
grep -A1 '<key>Label</key>' "$T/plain.plist" | grep -q '<string>com.statusbar.widget-bridge</string>' || fail "label"
grep -A1 '<key>StandardErrorPath</key>' "$T/plain.plist" | grep -q "<string>$T/Logs/statusbar-widget-bridge.log</string>" || fail "log path"
grep -A1 '<key>KeepAlive</key>' "$T/plain.plist" | grep -q '<true/>' || fail "KeepAlive"
grep -A1 '<key>RunAtLoad</key>' "$T/plain.plist" | grep -q '<true/>' || fail "RunAtLoad"

# install: the file is written, an old agent is stopped first, then it is loaded.
# With nothing loaded, one look is enough to know there is nothing to wait for.
agent install en7 --port 8089 > "$T/install.out"
[ -f "$PLIST" ] || fail "install wrote no file"
well_formed "$PLIST"
[ -d "$T/Logs" ] || fail "install made no log directory"
expect_eq "install file" "$T/bin/statusbar-widget-bridge en7 --listen loopback --port 8089" "$(arguments < "$PLIST")"
expect_eq "install calls" "bootout $SERVICE;print $SERVICE;bootstrap gui/501 $PLIST;" "$(calls)"
grep -q "^installed $PLIST\$" "$T/install.out" || fail "install does not name the file"
expect_eq "status after install" "installed: $PLIST loaded" "$(agent status | tr '\n' ' ' | sed 's/ $//')"
calls > /dev/null

# install again replaces the agent: the new arguments, and it is loaded only
# after launchd no longer has the old one.
agent install en8 > /dev/null
expect_eq "reinstall file" "$T/bin/statusbar-widget-bridge en8 --listen loopback" "$(arguments < "$PLIST")"
expect_eq "reinstall calls" "bootout $SERVICE;print $SERVICE;print $SERVICE;print $SERVICE;bootstrap gui/501 $PLIST;" "$(calls)"
expect_eq "status after reinstall" "installed: $PLIST loaded" "$(agent status | tr '\n' ' ' | sed 's/ $//')"
calls > /dev/null
[ ! -e "$PLIST.new" ] || fail "install left its scratch file"

# uninstall: stopped, and the file is gone; a second uninstall is no error.
agent uninstall > /dev/null
[ ! -e "$PLIST" ] || fail "uninstall left the file"
expect_eq "uninstall calls" "bootout $SERVICE;print $SERVICE;print $SERVICE;print $SERVICE;" "$(calls)"
agent uninstall > /dev/null || fail "a second uninstall failed"
expect_eq "status after uninstall" "not installed" "$(agent status)"
calls > /dev/null

# A file that launchd has not loaded is said to be not loaded.
agent install en7 > /dev/null
rm -f "$T/loaded"
expect_eq "status unloaded" "installed: $PLIST not loaded" "$(agent status | tr '\n' ' ' | sed 's/ $//')"
agent uninstall > /dev/null
calls > /dev/null

# An agent that launchd never lets go of: install gives up and says so, and the
# agent loaded keeps its file.
agent install en7 > /dev/null
touch "$T/stuck"
if STATUSBAR_AGENT_STOP_TRIES=3 sh "$TOOL" install en9 > /dev/null 2> "$T/stuck.err"; then
    fail "install succeeded over an agent that did not stop"
fi
grep -q 'the agent did not stop' "$T/stuck.err" || fail "the agent that did not stop is not said"
expect_eq "stuck file" "$T/bin/statusbar-widget-bridge en7 --listen loopback" "$(arguments < "$PLIST")"
[ ! -e "$PLIST.new" ] || fail "a refused install left its scratch file"
rm -f "$T/stuck"
agent uninstall > /dev/null
calls > /dev/null

# launchctl refusing to load is a failure that says so.
touch "$T/refuse-bootstrap"
if agent install en7 > /dev/null 2> "$T/refused.err"; then fail "install succeeded though launchctl refused"; fi
grep -q 'launchctl could not load' "$T/refused.err" || fail "the refusal is not said"
rm -f "$T/refuse-bootstrap" "$PLIST"
calls > /dev/null

# No bridge installed: nothing is written and launchctl is not called.
if STATUSBAR_WIDGET_BRIDGE="$T/bin/missing" sh "$TOOL" install en7 > /dev/null 2> "$T/missing.err"; then
    fail "install succeeded with no bridge"
fi
grep -q 'is not installed' "$T/missing.err" || fail "the missing bridge is not said"
[ ! -e "$PLIST" ] || fail "install without a bridge wrote the file"
expect_eq "no bridge, no launchctl" "" "$(calls)"

# Usage errors: no command, no interface, an option where the interface goes,
# a name with characters no interface has, arguments where none are taken.
for bad in "" "install" "print" "install --port 80" "install en7;rm" "print en/7" "uninstall en7" "status en7" "start"; do
    # shellcheck disable=SC2086
    if agent $bad > /dev/null 2>&1; then fail "accepted: [$bad]"; fi
done
[ ! -e "$PLIST" ] || fail "a usage error wrote the file"
expect_eq "usage errors called launchctl" "" "$(calls)"

echo "PASS"
