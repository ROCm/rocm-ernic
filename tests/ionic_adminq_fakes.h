/*
 * Fakes for driving ionic_adminq_dispatch_wqe() in-process.
 *
 * Include it in a program that links ionic_adminq.c.  It backs the DMA entry
 * points with a plain buffer -- a "GPA" is an offset into g_mem -- records
 * every region handed out for writing, and stubs the admin queue's other
 * external symbols.  The stats counters come from knobs (g_dev_rc, g_qp_rc,
 * g_max) so a caller can make either snapshot fail or saturate.
 *
 * Shared by tests/test_ionic_stats.c and the fuzz harness
 * nix/analysis/fuzz/fuzz_ionic_stats.c, so the table and the fuzzer run
 * the handler against the same fake device, and by
 * tests/test_ionic_adminq_poll.c, tests/test_ionic_adminq_maps.c and
 * tests/test_ionic_adminq_cmb.c.  It defines functions, so include it once,
 * in one translation unit.
 *
 * Copyright (C) Advanced Micro Devices, Inc.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the LICENSE_GPL.md file in the top-level directory.
 */

#ifndef IONIC_ADMINQ_FAKES_H
#define IONIC_ADMINQ_FAKES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>

#include <vfio-user/libvfio-user.h>

#include "ernic_dma.h"
#include "ernic_rm.h"
#include "ernic_stats.h"
/* Defines vfu_pci_get_config_space(), which the code under test calls */
#include "fake_pci_config.h" // IWYU pragma: keep
#include "ionic/ionic_adminq_priv.h"
#include "ionic/ionic_datapath.h"
#include "rocm_ernic_compat.h"

/* ---- Fake guest memory ------------------------------------------------- */

/*
 * Addresses are offsets into this buffer, so a "GPA" is an index. Only the
 * DMA entry points are stubbed; the handler's own address arithmetic runs
 * unmodified.
 */
#define GUEST_MEM_SIZE 4096
static uint8_t g_mem[GUEST_MEM_SIZE];

struct fake_sg {
    uint64_t addr;
    size_t len;
};

size_t dma_sg_size(void)
{
    return sizeof(struct fake_sg);
}

int vfu_addr_to_sgl(vfu_ctx_t *vfu_ctx, vfu_dma_addr_t dma_addr, size_t len,
                    dma_sg_t *sgl, size_t max_nr_sgs, int prot)
{
    struct fake_sg *sg = (struct fake_sg *)sgl;
    uint64_t addr = (uint64_t)(uintptr_t)dma_addr;

    (void)vfu_ctx;
    (void)prot;
    /* Written so a huge addr cannot wrap the sum back into range. */
    if (max_nr_sgs < 1 || addr > GUEST_MEM_SIZE ||
        len > GUEST_MEM_SIZE - addr) {
        return -1;
    }
    sg->addr = addr;
    sg->len = len;
    return 1;
}

/*
 * Every region handed out for writing, in order, so a caller can check
 * where -- and how much -- the handler wrote, not just what the buffer
 * ended up holding.
 */
#define MAX_WRITES 8
static struct fake_sg g_writes[MAX_WRITES];
static size_t g_nwrites;

int vfu_sgl_get(vfu_ctx_t *vfu_ctx, dma_sg_t *sgl, struct iovec *iov,
                size_t cnt, int flags)
{
    const struct fake_sg *sg = (const struct fake_sg *)sgl;

    (void)vfu_ctx;
    (void)flags;
    if (cnt < 1) {
        return -1;
    }
    if (g_nwrites < MAX_WRITES) {
        g_writes[g_nwrites] = *sg;
    }
    g_nwrites++;
    iov->iov_base = g_mem + sg->addr;
    iov->iov_len = sg->len;
    return 0;
}

void vfu_sgl_put(vfu_ctx_t *vfu_ctx, dma_sg_t *sgl, struct iovec *iov,
                 size_t cnt)
{
    (void)vfu_ctx;
    (void)sgl;
    (void)iov;
    (void)cnt;
}

void vfu_sgl_mark_dirty(vfu_ctx_t *vfu_ctx, dma_sg_t *sgl, size_t cnt)
{
    (void)vfu_ctx;
    (void)sgl;
    (void)cnt;
}

/* All of this fake's guest memory can be mapped, so ernic_dma.c never sends
 * a store as a message. */
bool vfu_sg_is_mappable(vfu_ctx_t *vfu_ctx, dma_sg_t *sg)
{
    (void)vfu_ctx;
    (void)sg;
    return true;
}

int vfu_sgl_write(vfu_ctx_t *vfu_ctx, dma_sg_t *sgl, size_t cnt, void *data,
                  int flags)
{
    (void)vfu_ctx;
    (void)sgl;
    (void)cnt;
    (void)data;
    (void)flags;
    return -1;
}

void vfu_log(vfu_ctx_t *vfu_ctx, int level, const char *fmt, ...)
{
    (void)vfu_ctx;
    (void)level;
    (void)fmt;
}

/* ---- Stubs for the admin queue's other external symbols --------------- */

#define QP_ID    7U
#define QP_QPN   42U
#define QP2_ID   9U
#define QP2_QPN  43U
#define BUF_GPA  1024U
#define PAGE_LEN 4096U
#define POISON   0xa5U

/* Not exercised here; a variable so QUERY_QP's error path stays live. */
static int g_query_rc;

/* The fake keeps the real function's signature, though it never
 * writes the outputs */
/* NOLINTBEGIN(readability-non-const-parameter) */
int ernic_rm_query_qp(pvrdma_handle_t handle, uint32_t qpn, uint8_t *state,
                      uint8_t *path_mtu, uint32_t *dest_qpn,
                      uint32_t *access_flags, uint32_t *rq_psn,
                      uint32_t *sq_psn)
{
    (void)handle;
    (void)qpn;
    (void)state;
    (void)path_mtu;
    (void)dest_qpn;
    (void)access_flags;
    (void)rq_psn;
    (void)sq_psn;
    return g_query_rc;
}
/* NOLINTEND(readability-non-const-parameter) */

int ernic_rm_modify_qp(pvrdma_handle_t handle, uint32_t qpn,
                       const struct ernic_rm_qp_attr *attr)
{
    (void)handle;
    (void)qpn;
    (void)attr;
    return 0;
}

int ernic_rm_alloc_pd(pvrdma_handle_t handle, uint32_t *pd_handle)
{
    (void)handle;
    *pd_handle = 1;
    return 0;
}
void ernic_rm_dealloc_pd(pvrdma_handle_t handle, uint32_t pd_handle)
{
    (void)handle;
    (void)pd_handle;
}
/* How many CQs and MRs were allocated, and how many freed. */
static unsigned g_alloc_cq_calls;
static unsigned g_alloc_mr_calls;
static unsigned g_dealloc_cq_calls;
static unsigned g_dealloc_mr_calls;

int ernic_rm_alloc_cq(pvrdma_handle_t handle, uint32_t cqe, uint32_t *cq_handle)
{
    (void)handle;
    (void)cqe;
    g_alloc_cq_calls++;
    *cq_handle = 1;
    return 0;
}
void ernic_rm_dealloc_cq(pvrdma_handle_t handle, uint32_t cq_handle)
{
    (void)handle;
    (void)cq_handle;
    g_dealloc_cq_calls++;
}
/* How many QPs were allocated, the IB type of the last one, and how many
 * were freed. */
static unsigned g_alloc_qp_calls;
static uint8_t g_alloc_qp_type;
static unsigned g_dealloc_qp_calls;

int ernic_rm_alloc_qp(pvrdma_handle_t handle,
                      const struct ernic_rm_qp_init_attr *attr, uint32_t *qpn)
{
    (void)handle;
    g_alloc_qp_calls++;
    g_alloc_qp_type = attr->qp_type;
    *qpn = QP_QPN;
    return 0;
}
void ernic_rm_dealloc_qp(pvrdma_handle_t handle, uint32_t qpn)
{
    (void)handle;
    (void)qpn;
    g_dealloc_qp_calls++;
}
int ernic_rm_alloc_mr(pvrdma_handle_t handle, uint32_t pd_handle,
                      uint32_t access_flags, uint32_t *mr_handle)
{
    (void)handle;
    (void)pd_handle;
    (void)access_flags;
    g_alloc_mr_calls++;
    *mr_handle = 1;
    return 0;
}
void ernic_rm_dealloc_mr(pvrdma_handle_t handle, uint32_t mr_handle)
{
    (void)handle;
    (void)mr_handle;
    g_dealloc_mr_calls++;
}

/* What the data path's CQ, QP and MR registrations return, how many MR
 * registrations and unregistrations there were, and the key of the last
 * unregistration. */
static int g_register_rc;
static unsigned g_register_mr_calls;
static unsigned g_unregister_mr_calls;
static uint32_t g_unregister_mr_key;

int ionic_datapath_register_cq(struct ionic_datapath *dp, uint32_t cq_id,
                               uint32_t eq_id,
                               const struct ionic_dp_ring_desc *ring)
{
    (void)dp;
    (void)cq_id;
    (void)eq_id;
    (void)ring;
    return g_register_rc;
}
void ionic_datapath_unregister_cq(struct ionic_datapath *dp, uint32_t cq_id)
{
    (void)dp;
    (void)cq_id;
}
void ionic_datapath_reset_rdma(struct ionic_datapath *dp)
{
    (void)dp;
}
int ionic_datapath_register_qp(struct ionic_datapath *dp, uint32_t qp_id,
                               uint8_t ib_qp_type, uint32_t sq_cq_id,
                               const struct ionic_dp_ring_desc *sq,
                               uint32_t rq_cq_id,
                               const struct ionic_dp_ring_desc *rq)
{
    (void)dp;
    (void)qp_id;
    (void)ib_qp_type;
    (void)sq_cq_id;
    (void)sq;
    (void)rq_cq_id;
    (void)rq;
    return g_register_rc;
}
void ionic_datapath_unregister_qp(struct ionic_datapath *dp, uint32_t qp_id)
{
    (void)dp;
    (void)qp_id;
}
void ionic_datapath_flush_qp(struct ionic_datapath *dp, uint32_t qp_id)
{
    (void)dp;
    (void)qp_id;
}
int ionic_datapath_register_mr(struct ionic_datapath *dp, uint32_t lkey,
                               uint64_t va, uint64_t length,
                               const struct ionic_dp_buf_desc *buf)
{
    (void)dp;
    (void)lkey;
    (void)va;
    (void)length;
    (void)buf;
    g_register_mr_calls++;
    return g_register_rc;
}
void ionic_datapath_unregister_mr(struct ionic_datapath *dp, uint32_t key)
{
    (void)dp;
    g_unregister_mr_calls++;
    g_unregister_mr_key = key;
}
void ionic_datapath_set_dest(struct ionic_datapath *dp, uint32_t qp_id,
                             uint32_t dest_qp_id, uint32_t dest_node_id)
{
    (void)dp;
    (void)qp_id;
    (void)dest_qp_id;
    (void)dest_node_id;
}
/* UINT32_MAX = no mesh backend attached, which is the loopback case. */
static uint32_t g_local_node = UINT32_MAX;
static uint32_t g_node_from_gid;

uint32_t ionic_dp_local_node(const struct ionic_datapath *dp)
{
    (void)dp;
    return g_local_node;
}
uint32_t ionic_dp_node_from_gid(const struct ionic_datapath *dp,
                                const uint8_t *dgid)
{
    (void)dp;
    (void)dgid;
    return g_node_from_gid;
}

void ernic_stats_command(struct ernic_stats *st)
{
    (void)st;
}
void ernic_stats_qp_forget(struct ernic_stats *st, uint32_t qp_id)
{
    (void)st;
    (void)qp_id;
}

/* SRQ and address-handle entry points: reached only by opcodes the
 * statistics tests never send, so they refuse or do nothing. */
/* The fake keeps the real function's signature, though it never
 * writes the outputs */
/* NOLINTBEGIN(readability-non-const-parameter) */
int ernic_rm_alloc_srq(pvrdma_handle_t handle,
                       const struct ernic_rm_srq_init_attr *attr,
                       uint32_t *srq_handle)
{
    (void)handle;
    (void)attr;
    (void)srq_handle;
    return -1;
}
/* NOLINTEND(readability-non-const-parameter) */
void ernic_rm_dealloc_srq(pvrdma_handle_t handle, uint32_t srq_handle)
{
    (void)handle;
    (void)srq_handle;
}
int ernic_rm_modify_srq(pvrdma_handle_t handle, uint32_t srq_handle,
                        uint32_t srq_limit)
{
    (void)handle;
    (void)srq_handle;
    (void)srq_limit;
    return -1;
}
/* The fake keeps the real function's signature, though it never
 * writes the outputs */
/* NOLINTBEGIN(readability-non-const-parameter) */
int ernic_rm_query_srq(pvrdma_handle_t handle, uint32_t srq_handle,
                       uint32_t *max_wr, uint32_t *max_sge, uint32_t *srq_limit)
{
    (void)handle;
    (void)srq_handle;
    (void)max_wr;
    (void)max_sge;
    (void)srq_limit;
    return -1;
}
/* NOLINTEND(readability-non-const-parameter) */
int ionic_datapath_register_srq(struct ionic_datapath *dp, uint32_t srq_id,
                                const struct ionic_dp_ring_desc *rq)
{
    (void)dp;
    (void)srq_id;
    (void)rq;
    return -1;
}
void ionic_datapath_unregister_srq(struct ionic_datapath *dp, uint32_t srq_id)
{
    (void)dp;
    (void)srq_id;
}
void ionic_datapath_bind_qp_srq(struct ionic_datapath *dp, uint32_t qp_id,
                                uint32_t srq_id)
{
    (void)dp;
    (void)qp_id;
    (void)srq_id;
}
void ionic_datapath_set_qkey(struct ionic_datapath *dp, uint32_t qp_id,
                             uint32_t qkey)
{
    (void)dp;
    (void)qp_id;
    (void)qkey;
}
void ionic_datapath_register_ah(struct ionic_datapath *dp, uint32_t ah_id,
                                const uint8_t dgid[16], const uint8_t sgid[16],
                                const uint8_t dmac[6])
{
    (void)dp;
    (void)ah_id;
    (void)dgid;
    (void)sgid;
    (void)dmac;
}
void ionic_datapath_unregister_ah(struct ionic_datapath *dp, uint32_t ah_id)
{
    (void)dp;
    (void)ah_id;
}
/* Whether the device has a CMB; a row clears it for a device without */
static bool g_has_cmb = true;

bool ionic_datapath_has_cmb(const struct ionic_datapath *dp)
{
    (void)dp;
    return g_has_cmb;
}

/* How many times a QP's rings were placed in the CMB, and the last
 * placement */
static unsigned g_set_qp_cmb_calls;
static struct {
    uint32_t qp_id;
    bool sq_cmb;
    uint64_t sq_offset;
    bool rq_cmb;
    uint64_t rq_offset;
} g_qp_cmb;

void ionic_datapath_set_qp_cmb(struct ionic_datapath *dp, uint32_t qp_id,
                               bool sq_cmb, uint64_t sq_cmb_offset, bool rq_cmb,
                               uint64_t rq_cmb_offset)
{
    (void)dp;
    g_set_qp_cmb_calls++;
    g_qp_cmb.qp_id = qp_id;
    g_qp_cmb.sq_cmb = sq_cmb;
    g_qp_cmb.sq_offset = sq_cmb_offset;
    g_qp_cmb.rq_cmb = rq_cmb;
    g_qp_cmb.rq_offset = rq_cmb_offset;
}

/*
 * The counter snapshots the handler reads.  Every value is distinct and
 * free of POISON bytes, so a value landing in the wrong slot, or a slot
 * left unwritten, shows up as a mismatch.  QP counters also encode the
 * qp_id they were asked for, which is how a row proves the handler picked
 * the right QP.
 */
static int g_dev_rc;
static int g_qp_rc;
static bool g_max;
static uint32_t g_counters_qp_id;

static uint64_t dev_value(size_t i)
{
    return g_max ? UINT64_MAX : 0x1000U + i + 1;
}

static uint64_t qp_value(uint32_t qp_id, size_t i)
{
    return g_max ? UINT64_MAX : ((uint64_t)qp_id << 8) + i + 1;
}

/*
 * Build the values in a local array and copy them in once.  Writing each
 * value at a byte offset into the caller's struct makes gcc 13's -O3
 * stringop-overflow analysis lose track of the destination size.
 */
#define FAKE_COUNTERS_MAX 64

static void fill_counters(void *out, size_t size, uint64_t (*value)(size_t))
{
    uint64_t vals[FAKE_COUNTERS_MAX] = {0};
    size_t n = size / sizeof(vals[0]);

    if (n > FAKE_COUNTERS_MAX) {
        abort();
    }
    for (size_t i = 0; i < n; i++) {
        vals[i] = value(i);
    }
    memcpy(out, vals, n * sizeof(vals[0]));
}

static uint64_t qp_value_for_counters(size_t i)
{
    return qp_value(g_counters_qp_id, i);
}

int ernic_stats_dev_counters(const struct ernic_stats *st,
                             struct ernic_dev_counters *out)
{
    (void)st;
    memset(out, 0, sizeof(*out));
    if (g_dev_rc) {
        return g_dev_rc;
    }
    fill_counters(out, sizeof(*out), dev_value);
    return 0;
}

int ernic_stats_qp_counters(const struct ernic_stats *st, uint32_t qp_id,
                            struct ernic_qp_counters *out)
{
    (void)st;
    memset(out, 0, sizeof(*out));
    if (g_qp_rc) {
        return g_qp_rc;
    }
    g_counters_qp_id = qp_id;
    fill_counters(out, sizeof(*out), qp_value_for_counters);
    return 0;
}

/*
 * The data path's RDMA counters follow the ernic_stats ones in each table,
 * so they continue the same value sequence: entry i of a table always holds
 * value(i), whichever snapshot it came from.  The qp_id the handler asked
 * for is recorded, as for the ernic_stats snapshot.
 */
static uint32_t g_rdma_qp_id;

void ionic_datapath_rdma_counters(const struct ionic_datapath *dp,
                                  uint32_t qp_id,
                                  uint64_t out[IONIC_DP_RDMA_COUNT])
{
    const size_t dev_first = sizeof(struct ernic_dev_counters) / 8;
    const size_t qp_first = sizeof(struct ernic_qp_counters) / 8;

    (void)dp;
    g_rdma_qp_id = qp_id;
    for (size_t i = 0; i < IONIC_DP_RDMA_COUNT; i++) {
        out[i] = qp_id == IONIC_DP_DEVICE ? dev_value(dev_first + i)
                                          : qp_value(qp_id, qp_first + i);
    }
}

/* ---- Fixture ----------------------------------------------------------- */

/*
 * The fakes stand in for the bridge, so they also supply the device it would
 * hand out. The code under test only compares the handle with NULL.
 */
struct PVRDMADev {
    int unused;
};
static struct PVRDMADev g_fake_pvrdma;

static struct ionic_adminq_ctx g_ctx;
/* Made by the first ctx_reset() and kept for the whole run: the fuzz
 * harness that shares this file has no main() of its own to make it.
 * The code under test changes it, so it can't point to const.
 * NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) */
static struct ernic_dma *g_dma;

/* Two mapped QPs, a poisoned guest memory, and counters that succeed. */
static void ctx_reset(void)
{
    if (!g_dma) {
        g_dma = ernic_dma_create();
        if (!g_dma) {
            abort();
        }
    }
    memset(&g_ctx, 0, sizeof(g_ctx));
    g_ctx.dma = g_dma;
    g_ctx.pvrdma_handle = &g_fake_pvrdma;
    g_ctx.qp_map[0].valid = true;
    g_ctx.qp_map[0].qp_id = QP_ID;
    g_ctx.qp_map[0].qpn = QP_QPN;
    g_ctx.qp_map[1].valid = true;
    g_ctx.qp_map[1].qp_id = QP2_ID;
    g_ctx.qp_map[1].qpn = QP2_QPN;

    memset(g_mem, POISON, sizeof(g_mem));
    g_dev_rc = 0;
    g_qp_rc = 0;
    g_max = false;
    g_counters_qp_id = UINT32_MAX;
    g_rdma_qp_id = 0;
    g_nwrites = 0;
    g_alloc_qp_calls = 0;
    g_alloc_qp_type = 0;
    g_alloc_cq_calls = 0;
    g_alloc_mr_calls = 0;
    g_dealloc_qp_calls = 0;
    g_dealloc_cq_calls = 0;
    g_dealloc_mr_calls = 0;
    g_register_rc = 0;
    g_register_mr_calls = 0;
    g_unregister_mr_calls = 0;
    g_unregister_mr_key = 0;
    g_has_cmb = true;
    g_set_qp_cmb_calls = 0;
    memset(&g_qp_cmb, 0, sizeof(g_qp_cmb));
}

#endif /* IONIC_ADMINQ_FAKES_H */
