MIT License

Copyright (c) Advanced Micro Devices, Inc. All rights reserved.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights to
use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of
the Software, and to permit persons to whom the Software is furnished to do so,
subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS
FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

---

## Files with different licenses

The MIT terms above cover everything in this repository except the files
listed below. The headers in `shared/` carry their own third-party
notices where they were derived from other projects.

These files are `GPL-2.0-or-later` (see `LICENSE_GPL.md`):

* The source files under `src/pvrdma/`, which were imported from the QEMU
  project (`https://gitlab.com/qemu-project/qemu`). The VMware/Linux uAPI
  header `src/pvrdma/vmw_pvrdma-abi.h` is instead dual `GPL-2.0` /
  `BSD-2-Clause`, as stated in its header comment.

* `tests/test_write_imm.c`.

The server is built from `src/pvrdma/`, so `LICENSE_GPL.md` is installed
with it, beside this file.

The `ernic_p4` kernel module in `drivers/ernic_p4/` is `GPL-2.0`: its
source, `ernic_p4.c`, and its `Makefile`. Its uAPI header,
`drivers/ernic_p4/uapi/ernic_p4.h`, is
`GPL-2.0 WITH Linux-syscall-note`, like the kernel's own uAPI headers.

`third-party/` holds code from other projects, each under its own license,
which is in its directory, along with a README giving its version and
source:

* `third-party/uthash/uthash.h` is uthash 2.4.0
  (`https://github.com/troydhanson/uthash`), which is `BSD-1-Clause`
  (`third-party/uthash/LICENSE`). It is compiled into the emulator.

The READMEs and the `.clang-format` in `third-party/` are ours, and MIT.

The patches under `ansible/files/patches/` modify code from other projects
and are licensed under the terms of the files they modify:

* `ansible/files/patches/srq/`, `ansible/files/patches/p4/`, and the patch
  at the top of `ansible/files/patches/` modify the Linux
  ionic drivers. The RDMA driver in `drivers/infiniband/hw/ionic/` is
  `GPL-2.0`, the uAPI header `include/uapi/rdma/ionic-abi.h` is
  `GPL-2.0 WITH Linux-syscall-note`, and the Ethernet driver's
  `drivers/net/ethernet/pensando/ionic/ionic_if.h` is
  `(GPL-2.0 OR Linux-OpenIB) OR BSD-2-Clause`.

* `ansible/files/patches/rdma-core/` modifies rdma-core's ionic provider in
  `providers/ionic/`, which is `GPL-2.0 OR Linux-OpenIB`, and rdma-core's
  copy of the uAPI header in `kernel-headers/rdma/ionic-abi.h`, which is
  `GPL-2.0 WITH Linux-syscall-note`.

The patches under `ansible/playbooks/files/rdma-tutorial/` modify the
examples of [RDMA-Tutorial](https://github.com/jcxue/RDMA-Tutorial), which
is `Apache-2.0`, and are `Apache-2.0` too. Each one says at its head which
upstream commit it applies to and what it changes.

`tests/data/p4/loopback.json` and `tests/data/p4/simple_router.json` are
verbatim copies of test data from
[p4lang/behavioral-model](https://github.com/p4lang/behavioral-model), which
is `Apache-2.0`; `tests/data/p4/README.md` gives the upstream commit.

`ansible/files/scripts/setup-ionic-dkms.sh` is MIT, but the `dkms.conf` it
writes for the patched ionic drivers is `GPL-2.0`, like the drivers it
builds. The
`GPL-2.0` tag inside the script belongs to that generated file.

The groupings above are a summary; the per-file notice is authoritative.
Every `.c` and `.h` file outside `third-party/` carries an
`SPDX-License-Identifier` tag. Some
other files -- build fragments, dotfiles, documentation, data -- carry no
notice at all and are MIT unless named above. The
patches under `ansible/files/patches/` carry no notice of their own; the
SPDX tag on each file they modify, in its own project, is authoritative
for them.
