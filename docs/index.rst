rocm-ernic: Emulated RDMA NIC for Virtual Machines
===================================================

Introduction
------------

rocm-ernic is a userspace RDMA device server built on the
`libvfio-user <https://github.com/nutanix/libvfio-user>`_
framework. It provides full RDMA (Remote Direct Memory Access)
functionality to virtual machines without requiring physical
RDMA hardware or an in-guest software stack such as
`Soft-RoCE <https://man7.org/linux/man-pages/man7/rxe.7.html>`_.

Key Features
^^^^^^^^^^^^

- Full PCIe device emulation in userspace
- An AMD Pensando ionic NIC, driven in the guest by the
  upstream Linux ``ionic`` and ``ionic_rdma`` drivers
  (see :doc:`ionic`)
- Memory BARs: registers, the MSI-X table, doorbells, and an
  optional Controller Memory Buffer
- MSI-X interrupts, PCI Express and Power Management
  capabilities, and function-level reset
- Multiple RDMA backends (loopback, TCP/IP)
- An in-process NVMe-oF target, so one VM and one server
  are a complete fabric (see :doc:`nvmeof`)
- An in-process S3-over-RDMA object store, with its own
  in-band HTTP endpoint on the emulated wire, so the same
  single VM is a complete object fabric (see :doc:`s3`)
- Working Ethernet and TCP/IP to the host via a TAP
  interface
- An optional P4 match-action stage on the emulated wire,
  matching the programmable datapath of the silicon the
  device models (see :doc:`p4`)
- Comprehensive statistics collection

Quick Start
^^^^^^^^^^^

.. code-block:: bash

   sudo apt install cmake meson ninja-build pkg-config \
     libibverbs-dev librdmacm-dev libjson-c-dev
   cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
   cmake --build build

   ./build/rocm-ernic \
     --socket /tmp/vfio-user-rocm-ernic.sock \
     --backend loopback --verbose

That presents the device to the guest as an upstream-driven
ionic NIC. Add ``--tap`` to attach its Ethernet interface to
a host TAP:

.. code-block:: bash

   ./build/rocm-ernic \
     --socket /tmp/vfio-user-rocm-ernic.sock \
     --backend loopback --tap ernic0

.. toctree::
   :maxdepth: 2
   :caption: User Guide

   building
   architecture
   usage
   ionic
   nvmeof
   s3
   p4
   service
   monitoring
   testing
   performance
   nvmeof-performance
   nvmeof-kv-performance
   perf-trends

.. toctree::
   :maxdepth: 2
   :caption: API Reference

   api

Acknowledgments
---------------

The RDMA device logic in ``src/pvrdma/`` is adapted from the
QEMU PVRDMA implementation. The original authors of that work:

- Yuval Shaia <yuval.shaia@oracle.com> (Oracle)
- Marcel Apfelbaum <marcel@redhat.com> (Red Hat)

License
-------

rocm-ernic is licensed under the :project-file:`MIT license <LICENSE.md>`,
apart from these files:

- The QEMU-derived code in ``src/pvrdma/``, which the server is built
  from, is ``GPL-2.0-or-later``, as is ``tests/test_write_imm.c``. The
  VMware/Linux uAPI header ``src/pvrdma/vmw_pvrdma-abi.h`` is instead
  dual ``GPL-2.0`` / ``BSD-2-Clause``.
- The guest kernel module in ``drivers/ernic_p4/`` is ``GPL-2.0``, and
  its uAPI header ``GPL-2.0 WITH Linux-syscall-note``.

The patches under ``ansible/files/patches/`` modify the Linux ionic drivers
and rdma-core's ionic provider, and are licensed under the terms of the files
they modify: mostly ``GPL-2.0`` for the kernel drivers and
``GPL-2.0 OR Linux-OpenIB`` for rdma-core. Two P4 test fixtures from
p4lang/behavioral-model, and the patches to the RDMA-Tutorial examples,
are ``Apache-2.0``.

The groupings above are a summary; the per-file ``SPDX-License-Identifier``
notice is authoritative. See :project-file:`LICENSE.md` for the full
statement.
