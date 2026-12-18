# Project provenance and attribution policy

This repository carries its development history; commits are the real sequence of changes, not back-dated or synthetic snapshots.

## NebulaRPC networking lineage

NebulaRPC's low-level Reactor/networking layer was implemented while studying the
architecture and public interfaces of **muduo**, Shuo Chen's Linux C++ Reactor
library. Concepts with clear muduo lineage include the `EventLoop`/`Channel` split,
channel lifetime tying, epoll bookkeeping, buffer layout/readv strategy and the
EMFILE idle-file-descriptor pattern.

The networking layer is therefore a reimplementation informed by muduo, not a
novel Reactor design. The RPC wire format, request lifecycle, deadline/cancellation
handling, connection-pool behavior, service discovery and the InferGate components
are separate project work.

When code copied or modified from a third-party project is distributed, preserve the
applicable upstream copyright and license notices. See `THIRD_PARTY_NOTICES.md`.
