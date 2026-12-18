# Third-party dependencies and design lineage

This file records runtime/build dependencies and important design lineage. It is not
a replacement for the license files shipped by the corresponding third parties.

## OpenSSL

InferGate uses OpenSSL `libcrypto` for HS256/HMAC/SHA operations and constant-time
comparison. OpenSSL is resolved by CMake with `find_package(OpenSSL REQUIRED)` and is
not vendored in this repository.


## pthread / Linux system interfaces

The projects use the C++20 standard library, POSIX threads through CMake
`Threads::Threads`, and Linux interfaces including epoll/eventfd/timerfd.

## muduo

NebulaRPC's low-level Reactor/networking design was implemented while studying and
referencing muduo, a Reactor-based C++ network library by Shuo Chen. The source tree
explicitly documents this lineage in `NebulaRPC/README.md` and
`docs/PROJECT_PROVENANCE.md` instead of presenting the Reactor architecture as a
novel design.

muduo is distributed under a BSD-style three-clause license. If any copied or
modified muduo source is redistributed, the upstream copyright notice, conditions
and disclaimer must be retained as required by that license. Upstream project:
https://github.com/chenshuo/muduo

## Optional external experiment dependencies

Real-serving experiments connect to an externally supplied OpenAI-compatible endpoint
such as llama.cpp or vLLM. Those external programs are not vendored into the core
source tree and keep their own licenses.
