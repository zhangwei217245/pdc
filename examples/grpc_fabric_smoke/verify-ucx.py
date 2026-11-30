#!/usr/bin/env python3
"""Prove a full-duplex local transfer, then exercise the real unary RPC entry point."""
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import re
import secrets
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
MIB = 1024 * 1024
LANE = re.compile(r"^UCX_ENDPOINT side=([01]) pid=(\d+) transport=(\S+) device=(\S+)$", re.M)


def check_lanes(output, pids=None):
    seen = {0: set(), 1: set()}
    processes = {0: set(), 1: set()}
    for side, pid, tl, _ in LANE.findall(output):
        i = int(side)
        if tl not in {"posix", "sysv", "self"}:
            raise RuntimeError(f"unexpected transport on side {i}: {tl}")
        seen[i].add(tl)
        processes[i].add(int(pid))
    if any(not (tls & {"posix", "sysv"}) for tls in seen.values()):
        raise RuntimeError("missing a shared-memory endpoint report")
    if any(len(ids) != 1 for ids in processes.values()) or processes[0] == processes[1]:
        raise RuntimeError("expected two distinct relay processes")
    if pids is not None and [next(iter(processes[i])) for i in (0, 1)] != pids:
        raise RuntimeError("reported PID does not match child")


def raw(n, env):
    # Different contents in each direction rule out successful local echoes.
    source = [secrets.token_bytes(n), secrets.token_bytes(n)]
    with tempfile.TemporaryDirectory() as d:
        procs = []
        try:
            for i in (0, 1):
                procs.append(subprocess.Popen(
                    [str(HERE / "ucx-relay"), "ucx", d, str(i)],
                    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env))
            with concurrent.futures.ThreadPoolExecutor(max_workers=2) as executor:
                futures = [executor.submit(p.communicate, source[i], timeout=45)
                           for i, p in enumerate(procs)]
                outputs = [future.result() for future in futures]
        finally:
            for p in procs:
                if p.poll() is None:
                    p.kill()
                p.wait()
        logs = [err.decode(errors="replace") for _, err in outputs]
        for log in logs:
            sys.stderr.write(log)
        if any(p.returncode != 0 for p in procs):
            raise RuntimeError(f"UCX relay failed; exits {[p.returncode for p in procs]}")
        check_lanes("\n".join(logs), [p.pid for p in procs])
        for i, (out, _) in enumerate(outputs):
            if out != source[1-i]:
                raise RuntimeError(f"UCX raw byte mismatch on side {i}")
        print(json.dumps({"check": "raw-duplex-ucx", "bytes_per_direction": n,
                          "peer_sha256": [hashlib.sha256(x[0]).hexdigest() for x in outputs],
                          "both_clean_exit": True}), flush=True)


def rpc(n, env):
    # No fixture path override: each reported size is actually tested.
    rpc_env = dict(env, PDC_SMOKE_BYTES=str(n))
    rpc_env.pop("PDC_TEST_PAYLOAD", None)
    r = subprocess.run(["bash", str(HERE / "run-smoke.sh"), "ucx"], env=rpc_env,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=50)
    diagnostic = r.stderr.decode(errors="replace")
    sys.stderr.write(diagnostic)
    r.check_returncode()
    check_lanes(diagnostic)
    report = json.loads(r.stdout)
    expected = 3 if rpc_env.get("PDC_TX_CODEC_COMMAND") else 2
    if (report.get("transport") != "external-helper" or report.get("payload_bytes") != n
            or report.get("successful_calls") != expected
            or report.get("rejected_unknown_codec") != 1
            or not re.fullmatch(r"[0-9a-f]{64}", report.get("sha256", ""))):
        raise RuntimeError(f"unexpected smoke result: {report}")
    print(json.dumps(dict(report, check="grpc-ucx")), flush=True)


def main():
    env = dict(os.environ, UCX_VFS_ENABLE="n", UCX_LOG_LEVEL="info", UCX_PROTO_INFO="y",
               UCX_LOG_FILE="/dev/stderr")
    for n in (4 * MIB, 8 * MIB):
        raw(n, env)
        rpc(n, env)


if __name__ == "__main__":
    main()
