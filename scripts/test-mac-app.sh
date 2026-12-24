#!/usr/bin/env bash
# Runs RinCast.app on this Mac the way a user would and takes pictures of it: opened from the disk
# image, in German, asked by a headset while its window is closed, and streaming a VR game.
# headset-sim and axrb-sim (docs/macos-streamer.md) stand in for the headset and the game.
#
#   scripts/test-mac-app.sh [--dmg FILE] [--build-dir DIR] [--out DIR]
#
# The app gets a folder of its own for settings and keys, so an installed RinCast keeps what it
# has. Quit that one first: two can't use the same port. On CI (CI=true) it also presses "Copy to
# Applications", which replaces /Applications/RinCast.app.
set -uo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
build_dir="$root/build-mac"
out="$root/dist/screenshots"
dmg=
while (($#)); do
    case "$1" in
        --dmg)       dmg=${2:?--dmg needs a value}; shift 2 ;;
        --build-dir) build_dir=${2:?--build-dir needs a value}; shift 2 ;;
        --out)       out=${2:?--out needs a value}; shift 2 ;;
        *)           sed -n '2,12p' "$0"; exit 2 ;;
    esac
done

work=$(mktemp -d)
home="$work/home"
shots="$work/shots"
state="$work/state.json"
data="$home/Library/Application Support/RinCast"
mkdir -p "$data" "$shots" "$out"
app="$work/RinCast.app"
mount=
pid=
failures=0

cleanup() {
    [[ -n $pid ]] && kill "$pid" 2>/dev/null
    [[ -n $mount ]] && hdiutil detach "$mount" -force -quiet
    cp "$data/logs/streamer.log" "$out/streamer.log" 2>/dev/null
}
trap cleanup EXIT

note() { echo "   $*"; }
check() {  # check "what" command...
    local what=$1; shift
    if "$@"; then echo "ok   $what"; else echo "FAIL $what"; failures=$((failures + 1)); fi
}
field() { plutil -extract "$1" raw -o - "$state" 2>/dev/null; }
is() { [[ $(field "$1") == "$2" ]]; }
has() { [[ $(field "$1") == *"$2"* ]]; }
within() {  # within SECONDS command...: true as soon as the command is
    local end=$((SECONDS + $1)); shift
    until "$@"; do ((SECONDS < end)) || return 1; sleep 0.5; done
}
stopped() { ! kill -0 "$pid" 2>/dev/null; }

# start HOW BUNDLE [arguments]: "open" as from the Finder, with permissions of its own; "run" as a
# child of this shell, with this shell's.
start() {
    local how=$1 bundle=$2; shift 2
    rm -f "$state" "$shots"/home.png
    if [[ $how == open ]]; then
        open -n --env "HOME=$home" --env "RINCAST_UI_DUMP=$state" --env "RINCAST_UI_SHOTS=$shots" "$bundle" --args "$@"
        within 20 pgrep -f "$bundle/Contents/MacOS/RinCast" >/dev/null
        pid=$(pgrep -f "$bundle/Contents/MacOS/RinCast" | head -n 1)
    else
        HOME=$home RINCAST_UI_DUMP=$state RINCAST_UI_SHOTS=$shots "$bundle/Contents/MacOS/RinCast" "$@" \
            >>"$work/output.txt" 2>&1 &
        pid=$!
    fi
}
# Quit, as from its menu.
quit() {
    osascript -e 'tell application id "app.rincast.streamer" to quit' >/dev/null 2>&1 &
    local script=$!
    if ! within 12 stopped; then
        note "it didn't quit when asked: $(kill "$script" 2>/dev/null; echo ending it)"
        kill "$pid" 2>/dev/null
        within 5 stopped || kill -9 "$pid" 2>/dev/null
        pid=
        return 1
    fi
    pid=
}
fresh_home() {  # the next picture of Home, not an older one
    rm -f "$shots/home.png"
    within 20 test -s "$shots/home.png" && sleep 0.5 && cp "$shots/home.png" "$out/$1.png"
}
window() {  # with its title bar; needs Screen Recording for this shell
    screencapture -x -o -l "$(field windowNumber)" "$out/$1.png" 2>/dev/null && [[ -s $out/$1.png ]] ||
        note "no picture of the whole window: screencapture isn't allowed here"
}
# What the user would press. Needs Accessibility for osascript.
ui() { osascript -e 'tell application "System Events" to tell process "RinCast"' -e "$1" -e 'end tell' 2>&1; }
# press NAME: the button of that name on the page, the way VoiceOver would.
press() {
    osascript - "$1" 2>&1 <<'AS'
on run argv
    set wanted to item 1 of argv
    set seen to {}
    tell application "System Events" to tell process "RinCast"
        repeat with e in (get entire contents of window 1)
            try
                if role of e is "AXButton" then
                    set called to {name of e, description of e}
                    if called contains wanted then
                        perform action "AXPress" of e
                        return "pressed " & wanted
                    end if
                    set end of seen to (item 1 of called) as text
                end if
            end try
        end repeat
    end tell
    set AppleScript's text item delimiters to ", "
    return "no button " & wanted & ", only: " & (seen as text)
end run
AS
}
can_click=0
[[ $(osascript -e 'tell application "System Events" to UI elements enabled' 2>/dev/null) == true ]] && can_click=1

if [[ -n $dmg ]]; then
    echo "== From the disk image"
    mount=$(hdiutil attach -readonly -nobrowse -noautoopen "$dmg" | sed -n 's/.*\(\/Volumes\/.*\)$/\1/p' | head -n 1)
    ditto "$mount/RinCast.app" "$app"
    start open "$mount/RinCast.app"
    check "the page runs and asks for the state" within 40 is page true
    check "its window is open" is windowVisible true
    check "it notices that it runs from the disk image" is mac.applications temporary
    note "Screen Recording: $(field mac.screenRecording), Accessibility: $(field mac.accessibility)"
    check "every page has a picture" within 30 is pictures true
    for page in video audio vr devices general account; do cp "$shots/$page.png" "$out/page-$page.png"; done
    check "Home at the first launch" fresh_home first-launch
    window first-launch-window
    if ((can_click)) && [[ ${CI:-} == true ]]; then
        rm -rf /Applications/RinCast.app
        note "$(press "Copy to Applications")"
        if within 40 stopped; then
            echo "ok   it copied itself and quit"
            check "the copy opened from Applications" within 20 pgrep -f "^/Applications/RinCast.app/Contents/MacOS/RinCast"
            check "the copy's signature is intact" codesign --verify --deep "/Applications/RinCast.app"
            pid=$(pgrep -f "^/Applications/RinCast.app/Contents/MacOS/RinCast" | head -n 1)
            sleep 3
        else
            check "it copied itself and quit" false
        fi
        # Before the image goes: its programs die with it.
        [[ -z $pid ]] || check "it quits" quit
    else
        note "Copy to Applications isn't tried here"
        check "it quits" quit
    fi
    hdiutil detach "$mount" -quiet || hdiutil detach "$mount" -force -quiet
    mount=
else
    ditto "$build_dir/RinCast.app" "$app"
fi

echo "== In German; closing the window"
start run "$app" -AppleLanguages '(de)'
check "the page runs" within 40 is page true
check "every page has a picture" within 30 is pictures true
check "Home in German" fresh_home first-launch-german
if ((can_click)); then
    note "$(press Ausblenden)"
    check "the welcome can be dismissed" within 5 is mac.welcome false
fi
if ((can_click)); then
    ui 'click (first button of window 1 whose subrole is "AXCloseButton")' >/dev/null
    check "the close button closes the window" within 5 is windowVisible false
    sleep 2
    check "and the app goes on" kill -0 "$pid"
    open "$app"
    check "opening it again shows the window" within 10 is windowVisible true
else
    note "the close button isn't tried: osascript has no Accessibility permission here"
fi
check "it quits" quit

echo "== A new headset while the window is closed"
start run "$app" --minimized
check "it starts without a window" within 40 is page true
check "and leaves it closed" is windowVisible false
"$build_dir/headset-sim" --pc 127.0.0.1 --vr --seconds 30 --out "$work" >"$work/headset.txt" 2>&1 &
sim=$!
check "the headset brings the window up" within 20 is windowVisible true
within 30 is pictures true
check "the approval dialog" fresh_home approval
window approval-window
if ((can_click)); then
    note "$(press "Allow once")"
    check "Allow once lets it in" within 10 has headset Simulator
fi
kill "$sim" 2>/dev/null
check "it quits" quit

echo "== Streaming a VR game"
python3 - "$data/settings.json" <<'PY'
import json, sys
path = sys.argv[1]
settings = json.load(open(path))
settings["requireApproval"] = False
json.dump(settings, open(path, "w"))
PY
start run "$app"
within 40 is page true && within 30 is pictures true
"$build_dir/headset-sim" --pc 127.0.0.1 --vr --seconds 45 --out "$work" >"$work/headset.txt" 2>&1 &
sim=$!
check "the headset connects" within 20 has headset "Simulator"
"$build_dir/axrb-sim" --seconds 40 >"$work/game.txt" 2>&1 &
check "the game streams" within 25 has stream "VR"
sleep 20
note "$(field headset), $(field stream)"
check "Home while streaming" fresh_home streaming
window streaming-window
wait "$sim"
check "the menu bar item says that the headset left" within 20 has headset none
"$build_dir/headset-sim" --pc 127.0.0.1 --desktop --seconds 12 --out "$work" >"$work/desktop.txt" 2>&1 &
sim=$!
within 10 has stream desktop && note "the desktop streams as well: $(field stream)"
wait "$sim"
check "it quits" quit
tail -n 5 "$work/headset.txt" "$work/game.txt"
cp "$work"/*.txt "$out/" 2>/dev/null

reports=$(find "$HOME/Library/Logs/DiagnosticReports" -name 'RinCast*' -newer "$home" 2>/dev/null)
check "no crash reports" test -z "$reports"
[[ -n $reports ]] && while IFS= read -r report; do cp "$report" "$out/"; done <<<"$reports"

echo "== Pictures in $out"
ls "$out"
((failures == 0)) || { echo "$failures check(s) failed"; exit 1; }
