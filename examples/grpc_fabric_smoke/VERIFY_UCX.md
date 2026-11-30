# Standalone two-process UCX verification

Run on one Linux host with stock UCX shared-memory transports, permitted Unix-domain signaling, sufficient shared memory, Python 3.8+, and Node 22.5+:

```sh
cd examples/grpc_fabric_smoke
make ucx-relay
python3 verify-ucx.py
```

For each of 4 and 8 MiB the verifier runs two distinct tests:

1. Two UCX relays concurrently exchange different random bytes in both directions. Each side's output must equal the other side's input, both streams must reach EOF, and both processes must exit zero. Each direction's SHA-256 is logged.
2. The existing Handoff.Put unary gRPC/HTTP2 smoke runs against two fresh relays, verifying receipt digest, complete deserialized object equality, the separate TX/RX hooks and rejection of an unrecognized codec. Optional user-provided external codec commands are exercised locally when set. This test closes its harness after the RPC checks; the first test separately checks relay EOF and normal shutdown.

On each first completed receive, each relay queries **its actual UCP endpoint** for transport/device pairs. It requires a POSIX or SysV shared-memory lane and admits only those lanes or self; a missing lane, TCP or another transport is a failure. The verifier requires distinct reported PIDs for both sides. Protocol/size selection logs are additionally requested from UCX where available. The rendezvous directory carries endpoint addresses, not object data. These checks do not establish a multi-node RDMA path, TLS, a stock gRPC SDK integration, measured performance, or PDC's internal transport.

The branch-scoped hosted test definition uses the public control codecs only. Its independent PDC job first uses the memory control, then UCX, with a disposable local PDC server on a separate Mercury OFI+TCP loopback hop. No credentials for external services or private native codec are needed. A checked-in workflow is not a passing result: require completed green jobs and their lane/receipt output.

The development sandbox's UCX 1.18.1 build succeeded and the 4/8 MiB in-memory RPC controls passed. Its two-process UCX test exits nonzero during worker creation because the OS denies a Unix-domain signaling socket. The verifier deliberately does not substitute a different transport in that environment.
