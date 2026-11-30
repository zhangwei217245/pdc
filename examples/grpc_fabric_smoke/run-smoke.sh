#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
case "${1:-memory}" in
    memory)
        unset PDC_TRANSPORT_HELPER PDC_TRANSPORT_ARGS
        exec node smoke.mjs
        ;;
    ofi)
        helper="$PWD/ofi-relay"
        provider=shm
        ;;
    ucx)
        helper="$PWD/ucx-relay"
        provider=ucx
        export UCX_VFS_ENABLE=n UCX_LOG_FILE=/dev/stderr
        ;;
    *)
        echo "usage: $0 {memory|ofi|ucx}" >&2
        exit 2
        ;;
esac
test -x "$helper"
run=$(mktemp -d)
trap 'rm -rf "$run"' EXIT
export PDC_TRANSPORT_HELPER="$helper"
export PDC_TRANSPORT_ARGS
PDC_TRANSPORT_ARGS=$(node -e '
const [p, d] = process.argv.slice(1);
console.log(JSON.stringify({ server: [p, d, "0"], client: [p, d, "1"] }));
' "$provider" "$run")
node smoke.mjs
