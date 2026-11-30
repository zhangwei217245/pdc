#!/usr/bin/env bash
# Launch one disposable local PDC server for the relay smoke.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
backend=${1:-ucx}
case "$backend" in
    memory|ofi|ucx) ;;
    *) echo 'usage: PDC_PREFIX=/path/to/install run-pdc-smoke.sh [memory|ofi|ucx]' >&2; exit 2 ;;
esac
test "$#" -le 1
prefix=$(cd -- "${PDC_PREFIX:?set PDC_PREFIX to a single-rank PDC installation}" && pwd)
server="$prefix/bin/pdc_server"
closer="$prefix/bin/close_server"
sink="$here/pdc-store"
for executable in "$server" "$closer" "$sink"; do
    if [[ ! -x "$executable" ]]; then
        printf 'Missing executable: %s\n' "$executable" >&2
        exit 2
    fi
done

run=$(mktemp -d)
export PDC_TMPDIR="$run/state" PDC_DATA_LOC="$run/data" PDC_DISABLE_CHECKPOINT=1
mkdir -p -- "$PDC_TMPDIR" "$PDC_DATA_LOC"
export HG_HOST=127.0.0.1
# This hop is PDC's internal Mercury RPC, not the gRPC relay backend.
export HG_TRANSPORT=ofi+tcp
export LD_LIBRARY_PATH="$prefix/lib:$prefix/lib64${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
server_pid=
server_ready=no
cleanup() {
    local status=$?
    trap - EXIT
    set +e
    if [[ -n "$server_pid" ]] && kill -0 "$server_pid" 2>/dev/null; then
        if [[ "$server_ready" == yes ]]; then
            timeout 5s "$closer" >"$run/close.log" 2>&1
            for ((i=0; i<20; ++i)); do
                kill -0 "$server_pid" 2>/dev/null || break
                sleep 0.1
            done
        fi
        if kill -0 "$server_pid" 2>/dev/null; then
            kill -TERM "$server_pid" 2>/dev/null
            for ((i=0; i<20; ++i)); do
                kill -0 "$server_pid" 2>/dev/null || break
                sleep 0.1
            done
            kill -KILL "$server_pid" 2>/dev/null || true
            [[ "$status" != 0 ]] || status=1
        fi
    fi
    if [[ -n "$server_pid" ]]; then
        wait "$server_pid"
        local exited=$?
        [[ "$status" != 0 || "$exited" == 0 ]] || status=1
    fi
    if [[ "$status" != 0 ]]; then
        tail -n 60 "$run/server.log" "$run/close.log" 2>/dev/null
    fi
    rm -rf -- "$run"
    exit "$status"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
cd -- "$run"
stdbuf -oL -eL "$server" >"$run/server.log" 2>&1 &
server_pid=$!
for ((i=0; i<150; ++i)); do
    kill -0 "$server_pid" 2>/dev/null || break
    if grep -q 'Server ready' "$run/server.log"; then
        server_ready=yes
        break
    fi
    sleep 0.1
done
if [[ "$server_ready" != yes ]]; then
    echo 'Disposable single-rank PDC server did not become ready' >&2
    exit 1
fi
export PDC_STORE_COMMAND
PDC_STORE_COMMAND=$(node -e 'console.log(JSON.stringify([process.argv[1], "disposable-handoff"]))' "$sink")
for bytes in 4194304 8388608; do
    # Force the smoke's generated 4/8 MiB inputs, never arbitrary external files.
    unset PDC_TEST_PAYLOAD
    PDC_OBJECT_PREFIX="handoff-$bytes-" PDC_SMOKE_BYTES="$bytes" \
        timeout --kill-after=5s 40s bash "$here/run-smoke.sh" "$backend"
done
printf 'PDC put/read-back smoke passed using %s relay (Mercury hop: %s)\n' "$backend" "$HG_TRANSPORT"
