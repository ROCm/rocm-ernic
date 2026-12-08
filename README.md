# rocm-ernic

[![License](https://img.shields.io/badge/License-MIT%20%7C%20GPL--2.0--or--later-blue.svg)][license]
[![Build](https://img.shields.io/github/actions/workflow/status/ROCm/rocm-ernic/ernic-build-and-test.yml?label=Build)][ci-build]
[![Coverage](https://img.shields.io/endpoint?url=https%3A%2F%2Fraw.githubusercontent.com%2FROCm%2Frocm-ernic%2Fernic-badges%2Fcoverage.json)][ci-build]
[![Docs](https://img.shields.io/github/actions/workflow/status/ROCm/rocm-ernic/ernic-docs-check.yml?label=Docs)][ci-docs]
[![clang-format](https://img.shields.io/github/actions/workflow/status/ROCm/rocm-ernic/ernic-clang-format.yml?label=clang-format)][ci-clang-format]
[![ShellCheck](https://img.shields.io/github/actions/workflow/status/ROCm/rocm-ernic/ernic-shellcheck.yml?label=ShellCheck)][ci-shellcheck]
[![pylint](https://img.shields.io/github/actions/workflow/status/ROCm/rocm-ernic/ernic-pylint.yml?label=pylint)][ci-pylint]
[![cmakelint](https://img.shields.io/github/actions/workflow/status/ROCm/rocm-ernic/ernic-cmakelint.yml?label=cmakelint)][ci-cmakelint]
[![CodeQL](https://img.shields.io/github/actions/workflow/status/ROCm/rocm-ernic/ernic-codeql.yml?label=CodeQL)][ci-codeql]
[![System Tests](https://img.shields.io/github/actions/workflow/status/ROCm/rocm-ernic/ernic-system-tests.yml?label=System%20Tests)][ci-system-tests]
[![Platform](https://img.shields.io/badge/platform-linux-lightgrey.svg)](INSTALL.md)
[![CI guest kernel](https://img.shields.io/badge/CI%20guest%20kernel-7.2.6-blue.svg)][guest-kernel]
[![RDMA bandwidth](https://img.shields.io/endpoint?url=https%3A%2F%2Frocm.github.io%2Frocm-ernic%2Fperf%2Fbadge-rdma.json)][perf-trends]
[![TCP/IP bandwidth](https://img.shields.io/endpoint?url=https%3A%2F%2Frocm.github.io%2Frocm-ernic%2Fperf%2Fbadge-tcp.json)][perf-trends]
[![NVMe-oF 4K read](https://img.shields.io/endpoint?url=https%3A%2F%2Frocm.github.io%2Frocm-ernic%2Fperf%2Fbadge-nvmeof.json)][perf-trends]
[![S3 1M GET](https://img.shields.io/endpoint?url=https%3A%2F%2Frocm.github.io%2Frocm-ernic%2Fperf%2Fbadge-s3.json)][perf-trends]
[![NVMe KV 64K retrieve](https://img.shields.io/endpoint?url=https%3A%2F%2Frocm.github.io%2Frocm-ernic%2Fperf%2Fbadge-nvmekv.json)][perf-trends]

> [!CAUTION]
> This release is an *early-access* software technology preview. Running
> production workloads is *not* recommended.

Userspace emulated RDMA NIC for virtual machines, built on
[libvfio-user][libvfio]. Provides full RDMA functionality to guest VMs without
requiring physical RDMA hardware or an in-guest software stack such as
[Soft-RoCE][softroce]. Backends include loopback (for testing and CI), TCP/IP
(multi-node without hardware), nvmeof (an in-process NVMe over Fabrics
target, so a single VM and a single server instance are a complete fabric — see
[`docs/nvmeof.rst`](docs/nvmeof.rst)), and s3 (an in-process S3-over-RDMA
object store with its own in-band HTTP endpoint, so the same single VM is a
complete object fabric — see [`docs/s3.rst`](docs/s3.rst)).

The server emulates an AMD Pensando ionic NIC (`1dd8:1002`, subsystem
`1dd8:5400`), so the guest runs the upstream Linux `ionic` and
`ionic_rdma` drivers with only the small UC address-handle patch in
[`ansible/files/patches/`](ansible/files/patches/) applied, and the upstream
`providers/ionic` in rdma-core. `--tap IFNAME` attaches the emulated Ethernet
interface to a host TAP, giving the guest a real routable segment with working
ARP, ICMP, and TCP/IP. See
[`docs/ionic.rst`](docs/ionic.rst) for details.

## Installing and Using rocm-ernic

See [INSTALL.md](INSTALL.md) for dependencies, supported platforms, and build
instructions.

## Releases

Project releases are published from `vX.Y.Z` tags and attach GitHub release
assets for the `rocm-ernic` server and `ernicctl`; see the
[Releases page](https://github.com/ROCm/rocm-ernic/releases).

The Ansible collection under [`ansible/`](ansible/) is not published to
Galaxy; install it from a pinned commit of this repo (see
[`ansible/README.md`](ansible/README.md)).

## Documentation

Full documentation lives in the [`docs/`](docs/) directory and covers building,
architecture, usage, the emulated ionic device and its guest driver, the
systemd service, monitoring, testing, performance, the NVMe-oF, S3, and P4
features, and the API reference.

## License

[MIT](LICENSE.md), apart from a few files: the QEMU-derived code in
`src/pvrdma/`, which the server is built from, is `GPL-2.0-or-later`, as is
`tests/test_write_imm.c`; the guest kernel module in `drivers/ernic_p4/` is
`GPL-2.0`; the patches under `ansible/files/patches/` take the licenses of the
Linux and rdma-core files they modify; and some test data and tutorial patches
from other projects are `Apache-2.0`. The per-file SPDX header is
authoritative; see [LICENSE.md](LICENSE.md) for the full list.

<!-- References -->

[license]: https://github.com/ROCm/rocm-ernic/blob/develop/LICENSE.md
[ci-build]: https://github.com/ROCm/rocm-ernic/actions/workflows/ernic-build-and-test.yml
[ci-docs]: https://github.com/ROCm/rocm-ernic/actions/workflows/ernic-docs-check.yml
[ci-clang-format]: https://github.com/ROCm/rocm-ernic/actions/workflows/ernic-clang-format.yml
[ci-shellcheck]: https://github.com/ROCm/rocm-ernic/actions/workflows/ernic-shellcheck.yml
[ci-pylint]: https://github.com/ROCm/rocm-ernic/actions/workflows/ernic-pylint.yml
[ci-cmakelint]: https://github.com/ROCm/rocm-ernic/actions/workflows/ernic-cmakelint.yml
[ci-codeql]: https://github.com/ROCm/rocm-ernic/actions/workflows/ernic-codeql.yml
[ci-system-tests]: https://github.com/ROCm/rocm-ernic/actions/workflows/ernic-system-tests.yml
[guest-kernel]: https://github.com/ROCm/rocm-ernic/blob/develop/docs/performance.rst
[perf-trends]: https://rocm.github.io/rocm-ernic/perf-trends.html
[libvfio]: https://github.com/nutanix/libvfio-user
[softroce]: https://man7.org/linux/man-pages/man7/rxe.7.html
