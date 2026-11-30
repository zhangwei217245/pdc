# Local gRPC/HTTP2 over a selectable fabric byte stream

This is an opt-in smoke experiment. It does not modify PDC core or replace
its existing Mercury transport. Two Node HTTP/2 endpoints use the same unary
[gRPC wire protocol](https://grpc.github.io/grpc/core/md_doc__p_r_o_t_o_c_o_l-_h_t_t_p2.html)
and protobuf schema over a pair of local relay processes. This is a bounded
implementation of the wire protocol, not a drop-in gRPC SDK transport plugin.
No stock SDK peer has been tested. No TCP listener is opened for the fabric
paths; client and server HTTP/2 sessions receive custom duplex streams.
The provider helpers are intentionally same-host only. Neither includes a
cross-host rendezvous, authentication, TLS, RDMA registration, or reconnect
policy. Do not expose this smoke service to untrusted peers.

## One large object and two hooks

`Handoff.Put` sends one request with a codec identifier, an object ID, and a
single binary data field. A successful call returns only a 32-byte SHA-256
digest of the wire data inside a small receipt. The HTTP/2 implementation
can still segment the gRPC message internally; this is not one fabric packet.
Input and output are limited to 16 MiB; no base64 or encoding of the payload
as JSON. The prototype buffers the message and makes copies. This is not a
zero-copy or a throughput claim.

Configure the TX serializer and RX deserializer independently as direct
argument vectors. No shell is run by the plugin bridge. The selected codec
must appear in the server's configured allowlist. The caller must separately
provide a compatible codec executable; no serializer or private source is
included in this fork.

```sh
export PDC_TX_CODEC_COMMAND='["/path/to/codec","encode"]'
export PDC_RX_CODEC_COMMAND='["/path/to/codec","decode"]'
# Each process reads one binary object from stdin and writes one result to stdout.
# Use PDC_TEST_PAYLOAD or PDC_SMOKE_BYTES for the fixture.
```

## Select the lower transport

Requirements: Node 22+ and a C compiler. Build each helper using the
development package matching its runtime:

```sh
make ofi-relay       # libfabric 2.1 headers/runtime
./run-smoke.sh ofi   # tested explicitly with provider 'shm', not libfabric TCP
make ucx-relay       # UCX 1.18 headers/runtime
./run-smoke.sh ucx   # requested TLS 'posix,sysv,self'; no TCP fallback
./run-smoke.sh memory  # control
```

Each relay implements the same contract (stdin and stdout are an ordered
byte stream). Local file exchange in a fresh private directory only passes
provider addresses; object payload goes through the selected transport.
A non-zero helper exit fails the run. The same executable override also
allows replacing the test-only relay with an independently implemented
byte transport without changing the codecs or HTTP/2 layer.

**Verified:** in-memory control. Two-process libfabric `shm` runs at 4 and
8 MiB with independent external native serializer/deserializer commands;
each run checked recovered bytes and the digest, and rejected an unknown
codec. UCX relay compiles. Its NBX send/receive primitives passed an
independent in-process UCX `self` probe, but the two-process shared-memory
gRPC run did not pass in the managed cloud sandbox: the UCX provider could
not create its Unix-domain signaling socket. Do not turn on TCP as a fallback
to make that test appear to pass.

## Optional PDC sink (not run in this cloud)

For a build with PDC and Mercury already installed, start a disposable PDC
server using the repository's test setup. Build the single-rank adapter
with the matching installed headers/linker flags, and use a fresh object
prefix and disposable container. The adapter writes the exact received
wire bytes, reads the object back, and compares before sending a receipt.

```sh
make pdc-store PDC_CFLAGS="-I$PDC_PREFIX/include" PDC_LIBS="-L$PDC_PREFIX/lib -lpdc"
export PDC_STORE_COMMAND='["/absolute/path/to/pdc-store","disposable-handoff"]'
export PDC_OBJECT_PREFIX="smoke-$(date +%s)-"
./run-smoke.sh ofi
```

Use `CC=mpicc` and your installation flags if required by the PDC build.
The PDC sink is not linked or started by the default smoke, and was not
verified against a running PDC server in the managed cloud (missing build
dependencies). This would exercise a PDC storage boundary, not replace
PDC's internal Mercury RPC and bulk operations. Those have a separate
`HG_TRANSPORT` setting and can still default to OFI over TCP.
