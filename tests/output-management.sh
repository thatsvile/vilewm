#!/bin/bash
# Run from the repository root after building VileWM.
set -euo pipefail
export WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=2 WLR_RENDERER=pixman
runtime=$(mktemp -d)
export XDG_RUNTIME_DIR="$runtime" WAYLAND_DISPLAY=wayland-0
printf '[session]\ndesktop-portals = false\n' > "$runtime/config"
"${1:-build/vilewm}" --config "$runtime/config" --no-effects > "$runtime/log" 2>&1 &
pid=$!
cleanup() {
    if [[ -n $pid ]]; then
        kill "$pid" 2>/dev/null || true
        wait "$pid" || true
        cat "$runtime/log" >&2
    fi
    rm -rf -- "$runtime"
}
trap cleanup EXIT
for ((i=0; i<100; i++)); do
    [[ -S $runtime/wayland-0.vilewm.sock ]] && break
    sleep .05
done
head_one() {
    wlr-randr | awk '/^[^ ]/ { show = ($1 == "HEADLESS-1") } show'
}
initial=$(wlr-randr)
grep -q HEADLESS-2 <<< "$initial"
wlr-randr --dryrun --output HEADLESS-1 --scale 2
[[ $(wlr-randr) == "$initial" ]]
wlr-randr --output HEADLESS-1 --scale 2 --transform 90 --pos 100,50 --custom-mode 1024x768
changed=$(head_one)
grep -q '1024x768 px (current)' <<< "$changed"
grep -q 'Position: 100,50' <<< "$changed"
grep -q 'Transform: 90' <<< "$changed"
grep -q 'Scale: 2' <<< "$changed"
wlr-randr --output HEADLESS-1 --off
head_one | grep 'Enabled: no'
wlr-randr --output HEADLESS-1 --on --pos 0,0 --output HEADLESS-2 --off
head_one | grep 'Enabled: yes'
kill "$pid"
wait "$pid"
pid=
