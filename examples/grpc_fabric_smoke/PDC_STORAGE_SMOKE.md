# Disposable PDC storage smoke

This test exercises a real storage round trip at the receiver, not just the
relay's digest. It requires a dedicated Linux test host or isolated job,
Node 22+, and an installed PDC single-rank build with Mercury OFI/TCP
support. Do not run it next to another local PDC server. The harness
creates its own temporary state/data and binds its PDC endpoints to
loopback. Its independent Mercury connection is OFI over TCP; the
selectable gRPC relay is a separate hop.

With `PDC_PREFIX` set to the PDC installation (and the Mercury installation's
libraries and headers discoverable as needed):

```sh
cd examples/grpc_fabric_smoke
make pdc-store PDC_CFLAGS="-I$PDC_PREFIX/include" \
  PDC_LIBS="-L$PDC_PREFIX/lib -lpdc"
make ucx-relay
export PDC_PREFIX
./run-pdc-smoke.sh ucx
```

Use `memory` to isolate PDC, or build `ofi-relay` and select `ofi` to test
libfabric independently. An MPI-enabled install may need `CC=mpicc` and
matching install flags. The launcher waits for server readiness, runs
generated 4/8 MiB cases, and closes the server on either success or failure.
The adapter puts the serialized wire bytes and compares a fresh read-back
before the RPC can acknowledge. The public smoke runs the identity and
built-in hook controls; external codec commands are opt-in.

Verified the launcher, actual in-memory gRPC path, sink invocation,
failure propagation, and cleanup with stand-ins for the PDC executables.
A real PDC server is still required to verify storage. No claim is made
about PDC's internal RPC replacement, persistence across restart, or
cross-node RDMA.
