/*
 * Unit tests for the ionic emulator's QUERY_QP admin command.
 *
 * QUERY_QP is not answered by its completion. The driver DMA-maps two
 * zeroed side buffers, and reads the QP's state out of them once the
 * command completes. A handler that returns success without writing them
 * therefore reports a QP in RESET no matter what state it is really in --
 * which is exactly what ibv_query_qp saw while this opcode was a stub, on
 * a queue pair that had been driven all the way to RTS.
 *
 * These tests drive ionic_adminq_dispatch_wqe() directly against a fake
 * guest memory, so they pin the encoding of the two buffers: the state and
 * MTU nibbles the driver unpacks from state_pmtu, and the access flags it
 * ORs across both. They also check that the destination is reported by the
 * driver's qpid, as MODIFY_QP gave it, never by a backend QPN, and that a
 * MODIFY_QP the resource manager fails changes nothing. The test links
 * ionic_adminq.c, reaches its context
 * through ionic_adminq_priv.h, and stubs its external symbols.
 *
 * Copyright (C) Advanced Micro Devices, Inc.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the LICENSE_GPL.md file in the top-level directory.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/uio.h>

#include <vfio-user/libvfio-user.h>

#include "byteorder.h"
#include "ernic_dma.h"
#include "ernic_rm.h"
#include "ernic_stats.h"
/* Defines vfu_pci_get_config_space(), which the code under test calls */
#include "fake_pci_config.h" // IWYU pragma: keep
#include "ionic/ionic_adminq_priv.h"
#include "ionic/ionic_datapath.h"
#include "ionic/ionic_status.h"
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
    if (max_nr_sgs < 1 || addr + len > GUEST_MEM_SIZE) {
        return -1;
    }
    sg->addr = addr;
    sg->len = len;
    return 1;
}

int vfu_sgl_get(vfu_ctx_t *vfu_ctx, dma_sg_t *sgl, struct iovec *iov,
                size_t cnt, int flags)
{
    struct fake_sg *sg = (struct fake_sg *)sgl;

    (void)vfu_ctx;
    (void)flags;
    if (cnt < 1) {
        return -1;
    }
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

void vfu_log(vfu_ctx_t *vfu_ctx, int level, const char *fmt, ...)
{
    (void)vfu_ctx;
    (void)level;
    (void)fmt;
}

/* ---- Stubs for the TU's other external symbols ------------------------- */

#define QP_ID  7U
#define QP_QPN 42U
#define SQ_GPA 256U
#define RQ_GPA 512U

/* What the resource manager will claim about the queried QP. */
static uint8_t g_state;
static uint8_t g_path_mtu;
static uint32_t g_dest_qpn;
static uint32_t g_access;
static uint32_t g_rq_psn;
static uint32_t g_sq_psn;
static int g_query_rc;
static uint32_t g_queried_qpn;

int ernic_rm_query_qp(pvrdma_handle_t handle, uint32_t qpn, uint8_t *state,
                      uint8_t *path_mtu, uint32_t *dest_qpn,
                      uint32_t *access_flags, uint32_t *rq_psn,
                      uint32_t *sq_psn)
{
    (void)handle;
    g_queried_qpn = qpn;
    if (g_query_rc) {
        return g_query_rc;
    }
    if (state) {
        *state = g_state;
    }
    if (path_mtu) {
        *path_mtu = g_path_mtu;
    }
    if (dest_qpn) {
        *dest_qpn = g_dest_qpn;
    }
    if (access_flags) {
        *access_flags = g_access;
    }
    if (rq_psn) {
        *rq_psn = g_rq_psn;
    }
    if (sq_psn) {
        *sq_psn = g_sq_psn;
    }
    return 0;
}

/* What the resource manager's MODIFY_QP returns, was given, and how often
 * it was called. */
static int g_modify_rc;
static uint32_t g_modified_qkey_dest_qpn;
static uint32_t g_modify_calls;

int ernic_rm_modify_qp(pvrdma_handle_t handle, uint32_t qpn,
                       const struct ernic_rm_qp_attr *attr)
{
    (void)handle;
    (void)qpn;
    g_modified_qkey_dest_qpn = attr->qkey_dest_qpn;
    g_modify_calls++;
    return g_modify_rc;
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
int ernic_rm_alloc_cq(pvrdma_handle_t handle, uint32_t cqe, uint32_t *cq_handle)
{
    (void)handle;
    (void)cqe;
    *cq_handle = 1;
    return 0;
}
void ernic_rm_dealloc_cq(pvrdma_handle_t handle, uint32_t cq_handle)
{
    (void)handle;
    (void)cq_handle;
}
int ernic_rm_alloc_srq(pvrdma_handle_t handle,
                       const struct ernic_rm_srq_init_attr *attr,
                       uint32_t *srq_handle)
{
    (void)handle;
    (void)attr;
    *srq_handle = 1;
    return 0;
}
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
    return 0;
}
int ernic_rm_query_srq(pvrdma_handle_t handle, uint32_t srq_handle,
                       uint32_t *max_wr, uint32_t *max_sge, uint32_t *srq_limit)
{
    (void)handle;
    (void)srq_handle;
    if (max_wr) {
        *max_wr = 16;
    }
    if (max_sge) {
        *max_sge = 2;
    }
    if (srq_limit) {
        *srq_limit = 0;
    }
    return 0;
}
int ernic_rm_alloc_qp(pvrdma_handle_t handle,
                      const struct ernic_rm_qp_init_attr *attr, uint32_t *qpn)
{
    (void)handle;
    (void)attr;
    *qpn = QP_QPN;
    return 0;
}
void ernic_rm_dealloc_qp(pvrdma_handle_t handle, uint32_t qpn)
{
    (void)handle;
    (void)qpn;
}
int ernic_rm_alloc_mr(pvrdma_handle_t handle, uint32_t pd_handle,
                      uint32_t access_flags, uint32_t *mr_handle)
{
    (void)handle;
    (void)pd_handle;
    (void)access_flags;
    *mr_handle = 1;
    return 0;
}
void ernic_rm_dealloc_mr(pvrdma_handle_t handle, uint32_t mr_handle)
{
    (void)handle;
    (void)mr_handle;
}

int ionic_datapath_register_cq(struct ionic_datapath *dp, uint32_t cq_id,
                               uint32_t eq_id,
                               const struct ionic_dp_ring_desc *ring)
{
    (void)dp;
    (void)cq_id;
    (void)eq_id;
    (void)ring;
    return 0;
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
    return 0;
}
void ionic_datapath_unregister_qp(struct ionic_datapath *dp, uint32_t qp_id)
{
    (void)dp;
    (void)qp_id;
}
int ionic_datapath_register_srq(struct ionic_datapath *dp, uint32_t srq_id,
                                const struct ionic_dp_ring_desc *rq)
{
    (void)dp;
    (void)srq_id;
    (void)rq;
    return 0;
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
int ionic_datapath_register_mr(struct ionic_datapath *dp, uint32_t lkey,
                               uint64_t va, uint64_t length,
                               const struct ionic_dp_buf_desc *buf)
{
    (void)dp;
    (void)lkey;
    (void)va;
    (void)length;
    (void)buf;
    return 0;
}
void ionic_datapath_rdma_counters(const struct ionic_datapath *dp,
                                  uint32_t qp_id,
                                  uint64_t out[IONIC_DP_RDMA_COUNT])
{
    (void)dp;
    (void)qp_id;
    memset(out, 0, IONIC_DP_RDMA_COUNT * sizeof(out[0]));
}
void ionic_datapath_unregister_mr(struct ionic_datapath *dp, uint32_t lkey)
{
    (void)dp;
    (void)lkey;
}
/* Calls to the datapath's MODIFY_QP setters. */
static uint32_t g_set_qkey_calls;
static uint32_t g_set_dest_calls;
static uint32_t g_set_dest_qp_id;
static uint32_t g_set_rnr_retry_calls;
static uint8_t g_set_rnr_retry;

void ionic_datapath_set_rnr_retry(struct ionic_datapath *dp, uint32_t qp_id,
                                  uint8_t rnr_retry)
{
    (void)dp;
    (void)qp_id;
    g_set_rnr_retry_calls++;
    g_set_rnr_retry = rnr_retry;
}

void ionic_datapath_set_qkey(struct ionic_datapath *dp, uint32_t qp_id,
                             uint32_t qkey)
{
    (void)dp;
    (void)qp_id;
    (void)qkey;
    g_set_qkey_calls++;
}

void ionic_datapath_flush_qp(struct ionic_datapath *dp, uint32_t qp_id)
{
    (void)dp;
    (void)qp_id;
}
bool ionic_datapath_has_cmb(const struct ionic_datapath *dp)
{
    (void)dp;
    return false;
}
void ionic_datapath_set_qp_cmb(struct ionic_datapath *dp, uint32_t qp_id,
                               bool sq_cmb, uint64_t sq_cmb_offset, bool rq_cmb,
                               uint64_t rq_cmb_offset)
{
    (void)dp;
    (void)qp_id;
    (void)sq_cmb;
    (void)sq_cmb_offset;
    (void)rq_cmb;
    (void)rq_cmb_offset;
}

void ionic_datapath_set_dest(struct ionic_datapath *dp, uint32_t qp_id,
                             uint32_t dest_qp_id, uint32_t dest_node_id)
{
    (void)dp;
    (void)qp_id;
    (void)dest_node_id;
    g_set_dest_calls++;
    g_set_dest_qp_id = dest_qp_id;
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
/* Not exercised here; a variable so the handler's error paths stay live. */
static int g_counters_rc;

int ernic_stats_dev_counters(const struct ernic_stats *st,
                             struct ernic_dev_counters *out)
{
    (void)st;
    memset(out, 0, sizeof(*out));
    return g_counters_rc;
}
int ernic_stats_qp_counters(const struct ernic_stats *st, uint32_t qp_id,
                            struct ernic_qp_counters *out)
{
    (void)st;
    (void)qp_id;
    memset(out, 0, sizeof(*out));
    return g_counters_rc;
}

/* ---- Test helpers ------------------------------------------------------ */

static int failures;

static void check(const char *name, bool ok)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", name);
    if (!ok) {
        failures++;
    }
}

/*
 * The fakes stand in for the bridge, so they also supply the device it would
 * hand out. The code under test only compares the handle with NULL.
 */
struct PVRDMADev {
    int unused;
};
static struct PVRDMADev g_fake_pvrdma;

static struct ionic_adminq_ctx g_ctx;
/* Made in main(); outlives every ctx_reset(). The code under test
 * changes it, so it can't point to const.
 * NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) */
static struct ernic_dma *g_dma;

/*
 * A context holding one qp_id -> qpn mapping, the fake guest memory wiped,
 * and the resource manager reporting an RTS QP with 1024-byte MTU and both
 * remote access flags -- which is where the S3 client's QP ends up.
 */
static void ctx_reset(void)
{
    memset(&g_ctx, 0, sizeof(g_ctx));
    g_ctx.dma = g_dma;
    g_ctx.pvrdma_handle = &g_fake_pvrdma;
    g_ctx.qp_map[0].valid = true;
    g_ctx.qp_map[0].qp_id = QP_ID;
    g_ctx.qp_map[0].qpn = QP_QPN;

    memset(g_mem, 0, sizeof(g_mem));
    g_state = 3;    /* IBV_QPS_RTS */
    g_path_mtu = 3; /* IBV_MTU_1024 */
    g_dest_qpn = 0xd00001;
    g_access = (1U << 1) | (1U << 2); /* REMOTE_WRITE | REMOTE_READ */
    g_rq_psn = 0x0abcde;
    g_sq_psn = 0x123456;
    g_query_rc = 0;
    g_queried_qpn = 0;
    g_local_node = UINT32_MAX;
    g_node_from_gid = 0;
    g_modify_rc = 0;
    g_modified_qkey_dest_qpn = 0;
    g_modify_calls = 0;
    g_set_qkey_calls = 0;
    g_set_dest_calls = 0;
    g_set_dest_qp_id = 0;
    g_set_rnr_retry_calls = 0;
    g_set_rnr_retry = 0;
}

/* The 34-byte ionic_admin_query_qp body the driver posts. */
static void build_body(uint8_t *body, uint32_t qp_id, uint64_t sq_gpa,
                       uint64_t rq_gpa)
{
    memset(body, 0, 34);
    ernic_put_le64(body + 8, sq_gpa);
    ernic_put_le64(body + 16, rq_gpa);
    ernic_put_le32(body + 28, qp_id | (1U << 24));
}

static uint16_t rq_flags(void)
{
    return ernic_get_be16(g_mem + RQ_GPA + 8);
}

/* ---- Tests ------------------------------------------------------------- */

/*
 * The regression the stub caused: the driver recovers the state from the
 * high nibble of rq->state_pmtu, so leaving the buffer zeroed reads back as
 * RESET on a QP that is in RTS.
 */
static void test_state_reaches_the_side_buffer(void)
{
    uint8_t body[34];

    ctx_reset();
    build_body(body, QP_ID, SQ_GPA, RQ_GPA);

    check("query-accepted",
          ionic_adminq_dispatch_wqe(&g_ctx, IONIC_V1_ADMIN_QUERY_QP, body,
                                    sizeof(body)) == 0);
    check("query-used-backend-qpn", g_queried_qpn == QP_QPN);
    check("state-nibble-is-rts", (g_mem[RQ_GPA] >> 4) == 3);
    /* The driver computes path_mtu as (state_pmtu & 0xf) - 7. */
    check("mtu-nibble-decodes-to-1024",
          (g_mem[RQ_GPA] & 0x0f) - 7 == g_path_mtu);
}

/* Each state has to survive the round trip, not just the one RTS case. */
static void test_every_state_round_trips(void)
{
    bool ok = true;

    for (uint8_t s = 0; s <= 6; s++) {
        uint8_t body[34];

        ctx_reset();
        g_state = s;
        build_body(body, QP_ID, SQ_GPA, RQ_GPA);
        if (ionic_adminq_dispatch_wqe(&g_ctx, IONIC_V1_ADMIN_QUERY_QP, body,
                                      sizeof(body)) != 0 ||
            (g_mem[RQ_GPA] >> 4) != s) {
            ok = false;
        }
    }
    check("all-states-round-trip", ok);
}

/*
 * The driver ORs the two access_perms_flags fields together, so it does not
 * matter which buffer carries them -- but they have to be big-endian, and
 * they have to be in the ionic bit order rather than the IB one.
 */
static void test_access_flags_are_translated(void)
{
    uint8_t body[34];
    uint16_t sq_flags;

    ctx_reset();
    build_body(body, QP_ID, SQ_GPA, RQ_GPA);
    (void)ionic_adminq_dispatch_wqe(&g_ctx, IONIC_V1_ADMIN_QUERY_QP, body,
                                    sizeof(body));

    sq_flags = ernic_get_be16(g_mem + SQ_GPA + 2);
    /* IONIC_QPF_REMOTE_WRITE | IONIC_QPF_REMOTE_READ */
    check("access-flags-in-ionic-order", sq_flags == 0x3);
    check("access-flags-in-both-buffers", rq_flags() == sq_flags);

    ctx_reset();
    g_access = 1U << 3; /* REMOTE_ATOMIC alone */
    build_body(body, QP_ID, SQ_GPA, RQ_GPA);
    (void)ionic_adminq_dispatch_wqe(&g_ctx, IONIC_V1_ADMIN_QUERY_QP, body,
                                    sizeof(body));
    check("atomic-flag-translated", rq_flags() == 0x4);
}

/* A second QP of the device, which a destination can name */
#define PEER_ID  9U
#define PEER_QPN 0xd00001U

static void map_peer(uint32_t qpn)
{
    g_ctx.qp_map[1].valid = true;
    g_ctx.qp_map[1].qp_id = PEER_ID;
    g_ctx.qp_map[1].qpn = qpn;
}

/* The destination QUERY_QP reports, from the sq buffer's qkey_dest_qpn */
static uint32_t queried_dest(void)
{
    uint8_t body[34];

    build_body(body, QP_ID, SQ_GPA, RQ_GPA);
    if (ionic_adminq_dispatch_wqe(&g_ctx, IONIC_V1_ADMIN_QUERY_QP, body,
                                  sizeof(body)) != 0) {
        return UINT32_MAX;
    }
    return ernic_get_be32(g_mem + SQ_GPA + 8);
}

/* The MODIFY_QP body moving QP_ID to RTR with @attr_mask, naming @dest */
static void build_rtr_body(uint8_t *body, uint32_t attr_mask, uint32_t dest)
{
    memset(body, 0, 60);
    ernic_put_be32(body + 0, attr_mask);
    ernic_put_le32(body + 16, dest);
    body[39] = 2; /* RTR */
    ernic_put_le32(body + 56, QP_ID | (1U << 24));
}

/*
 * dest_qp_num is reported as the driver named it, by its qpid: the
 * backend's QPNs are its own and mean nothing to the guest, which once saw
 * them here. The backend's answer counts only for a QP MODIFY_QP gave no
 * destination, and only when it names a QP of this device.
 */
static void test_dest_is_the_drivers(void)
{
    uint8_t body[60];

    /* A backend QPN that names no QP of the device isn't passed on */
    ctx_reset();
    check("backend-dest-unknown-not-reported", queried_dest() == 0);

    /* One that names a QP of the device is reported as its qpid */
    ctx_reset();
    map_peer(PEER_QPN);
    check("backend-dest-reported-as-qpid", queried_dest() == PEER_ID);

    /* 0 is "no destination", even with a QP numbered 0 */
    ctx_reset();
    map_peer(0);
    g_dest_qpn = 0;
    check("backend-dest-0-is-none", queried_dest() == 0);

    /* MODIFY_QP's destination goes to the backend translated, and comes
     * back as the driver gave it, whatever the backend says */
    ctx_reset();
    map_peer(PEER_QPN);
    build_rtr_body(body, (1U << 0) | (1U << 20), PEER_ID);
    check("modify-dest-accepted",
          ionic_adminq_dispatch_wqe(&g_ctx, IONIC_V1_ADMIN_MODIFY_QP, body,
                                    sizeof(body)) == 0);
    check("modify-dest-translated", g_modified_qkey_dest_qpn == PEER_QPN);
    check("modify-dest-to-datapath",
          g_set_dest_calls == 1 && g_set_dest_qp_id == PEER_ID);
    g_dest_qpn = 0xbeef;
    check("modify-dest-reported", queried_dest() == PEER_ID);

    /* So does one naming a QP on another node, untranslated */
    ctx_reset();
    build_rtr_body(body, (1U << 0) | (1U << 20), 0x123);
    check("remote-dest-accepted",
          ionic_adminq_dispatch_wqe(&g_ctx, IONIC_V1_ADMIN_MODIFY_QP, body,
                                    sizeof(body)) == 0);
    check("remote-dest-reported", queried_dest() == 0x123);
}

/*
 * A MODIFY_QP the resource manager fails changes nothing: not the
 * datapath's destination or Q_Key, nor the destination QUERY_QP reports.
 */
static void test_failed_modify_changes_nothing(void)
{
    uint8_t body[60];

    ctx_reset();
    map_peer(PEER_QPN);
    g_modify_rc = -5;
    build_rtr_body(body, (1U << 0) | (1U << 20), PEER_ID);
    check("failed-modify-fails",
          ionic_adminq_dispatch_wqe(&g_ctx, IONIC_V1_ADMIN_MODIFY_QP, body,
                                    sizeof(body)) != 0);
    check("failed-modify-no-datapath-dest", g_set_dest_calls == 0);
    g_dest_qpn = 0; /* so only a recorded destination could be reported */
    check("failed-modify-dest-not-recorded", queried_dest() == 0);

    ctx_reset();
    g_modify_rc = -5;
    build_rtr_body(body, (1U << 0) | (1U << 6), 0x11111111U);
    check("failed-qkey-modify-fails",
          ionic_adminq_dispatch_wqe(&g_ctx, IONIC_V1_ADMIN_MODIFY_QP, body,
                                    sizeof(body)) != 0);
    check("failed-modify-no-datapath-qkey", g_set_qkey_calls == 0);

    /* And one that succeeds sets the Q_Key */
    ctx_reset();
    build_rtr_body(body, (1U << 0) | (1U << 6), 0x11111111U);
    check("qkey-modify-accepted",
          ionic_adminq_dispatch_wqe(&g_ctx, IONIC_V1_ADMIN_MODIFY_QP, body,
                                    sizeof(body)) == 0);
    check("qkey-modify-to-datapath", g_set_qkey_calls == 1);
}

/* MODIFY_QP's attr_mask bits for the four retry attributes */
#define MASK_TIMEOUT       (1U << 9)
#define MASK_RETRY_CNT     (1U << 10)
#define MASK_RNR_RETRY     (1U << 11)
#define MASK_MIN_RNR_TIMER (1U << 15)
#define MASK_RETRIES \
    (MASK_TIMEOUT | MASK_RETRY_CNT | MASK_RNR_RETRY | MASK_MIN_RNR_TIMER)

/* The four as QUERY_QP reports them */
struct retries {
    uint8_t retry_cnt;
    uint8_t rnr_retry;
    uint8_t rnr_timer;
    uint8_t timeout;
};

/*
 * QUERY_QP's retry attributes for QP_ID: the counts from the rq buffer's
 * retry_rnrtry, the retry count in the low nibble and the RNR retry count in
 * the high, as the driver unpacks them, and the RNR timer and retry timeout
 * from the first two bytes of the sq buffer.
 */
static bool queried_retries(struct retries *r)
{
    uint8_t body[34];

    build_body(body, QP_ID, SQ_GPA, RQ_GPA);
    if (ionic_adminq_dispatch_wqe(&g_ctx, IONIC_V1_ADMIN_QUERY_QP, body,
                                  sizeof(body)) != 0) {
        return false;
    }
    r->retry_cnt = g_mem[RQ_GPA + 1] & 0x0fU;
    r->rnr_retry = (uint8_t)(g_mem[RQ_GPA + 1] >> 4);
    r->rnr_timer = g_mem[SQ_GPA];
    r->timeout = g_mem[SQ_GPA + 1];
    return true;
}

static bool retries_are(uint8_t retry_cnt, uint8_t rnr_retry, uint8_t rnr_timer,
                        uint8_t timeout)
{
    struct retries r;

    return queried_retries(&r) && r.retry_cnt == retry_cnt &&
           r.rnr_retry == rnr_retry && r.rnr_timer == rnr_timer &&
           r.timeout == timeout;
}

/*
 * A MODIFY_QP for QP_ID with @attr_mask and the driver's encoding of the
 * retries: the retry count in the low nibble of byte 25 and the RNR retry
 * count in the high, the RNR timer in byte 26 and the timeout in 27.
 */
static uint8_t modify_retries(uint32_t attr_mask, uint8_t retry_cnt,
                              uint8_t rnr_retry, uint8_t rnr_timer,
                              uint8_t timeout)
{
    uint8_t body[60];

    memset(body, 0, sizeof(body));
    ernic_put_be32(body + 0, attr_mask);
    body[25] = (uint8_t)(retry_cnt | rnr_retry << 4);
    body[26] = rnr_timer;
    body[27] = timeout;
    body[39] = 3; /* RTS */
    ernic_put_le32(body + 56, QP_ID | (1U << 24));
    return ionic_adminq_dispatch_wqe(&g_ctx, IONIC_V1_ADMIN_MODIFY_QP, body,
                                     sizeof(body));
}

/*
 * The retry and RNR retry counts, the RNR timer and the retry timeout
 * MODIFY_QP sets are what QUERY_QP reports, each only once its mask bit has
 * set it, and the RNR retry count reaches the data path, which waits for a
 * receive without limit at 7.  QUERY_QP used to report 7 for both counts,
 * whatever was set.  A value out of range fails the command and changes
 * nothing, but only under its mask bit: the driver fills the fields in
 * whatever the mask says.
 */
static void test_retries_round_trip(void)
{
    ctx_reset();
    check("retries-unset-are-0", retries_are(0, 0, 0, 0));

    ctx_reset();
    check("retries-modify-accepted",
          modify_retries(MASK_RETRIES, 6, 7, 12, 14) == 0);
    check("retries-reported", retries_are(6, 7, 12, 14));
    check("rnr-retry-to-datapath",
          g_set_rnr_retry_calls == 1 && g_set_rnr_retry == 7);

    /* Each only under its own bit */
    ctx_reset();
    check("rnr-retry-alone-accepted",
          modify_retries(MASK_RNR_RETRY, 5, 3, 9, 10) == 0);
    check("rnr-retry-alone-reported", retries_are(0, 3, 0, 0));
    ctx_reset();
    check("no-retry-bits-accepted", modify_retries(0, 6, 7, 12, 14) == 0);
    check("no-retry-bits-nothing-set",
          retries_are(0, 0, 0, 0) && g_set_rnr_retry_calls == 0);

    /* A later MODIFY_QP without the bits leaves them alone */
    ctx_reset();
    (void)modify_retries(MASK_RETRIES, 6, 7, 12, 14);
    (void)modify_retries(0, 1, 1, 1, 1);
    check("retries-kept", retries_are(6, 7, 12, 14));

    /* Out of range: a count past 7, a timer or timeout past 31 */
    static const struct {
        const char *name;
        uint32_t mask;
        struct retries r;
    } bad[] = {
        {"retry-cnt-8-rejected", MASK_RETRY_CNT, {8, 0, 0, 0}},
        {"rnr-retry-8-rejected", MASK_RNR_RETRY, {0, 8, 0, 0}},
        {"rnr-timer-32-rejected", MASK_MIN_RNR_TIMER, {0, 0, 32, 0}},
        {"timeout-32-rejected", MASK_TIMEOUT, {0, 0, 0, 32}},
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        ctx_reset();
        check(bad[i].name,
              modify_retries(bad[i].mask | MASK_RNR_RETRY, bad[i].r.retry_cnt,
                             bad[i].r.rnr_retry == 0 ? 7 : bad[i].r.rnr_retry,
                             bad[i].r.rnr_timer,
                             bad[i].r.timeout) == IONIC_RC_EINVAL &&
                  g_modify_calls == 0 && g_set_rnr_retry_calls == 0 &&
                  retries_are(0, 0, 0, 0));
    }
    ctx_reset();
    check("out-of-range-without-bit-accepted",
          modify_retries(MASK_RNR_RETRY, 0, 7, 32, 32) == 0 &&
              retries_are(0, 7, 0, 0));
    ctx_reset();
    check("timer-and-timeout-31-accepted",
          modify_retries(MASK_RETRIES, 7, 7, 31, 31) == 0 &&
              retries_are(7, 7, 31, 31));

    /* One the resource manager fails changes none of them */
    ctx_reset();
    g_modify_rc = -5;
    check("failed-retries-modify-fails",
          modify_retries(MASK_RETRIES, 6, 7, 12, 14) != 0);
    g_modify_rc = 0;
    check("failed-retries-modify-nothing-set",
          retries_are(0, 0, 0, 0) && g_set_rnr_retry_calls == 0);
}

/*
 * The two PSNs land in different buffers and in the opposite one to the
 * name a reader expects: the receive PSN is the last field of the sq
 * buffer, the send PSN the second field of the rq buffer.  Both are 24-bit
 * on the wire, so a resource manager that hands back more has to be
 * truncated rather than allowed to spill into the neighbouring field.
 */
static void test_psns_are_reported(void)
{
    uint8_t body[34];
    uint32_t rq_psn;
    uint32_t sq_psn;

    ctx_reset();
    build_body(body, QP_ID, SQ_GPA, RQ_GPA);
    (void)ionic_adminq_dispatch_wqe(&g_ctx, IONIC_V1_ADMIN_QUERY_QP, body,
                                    sizeof(body));

    rq_psn = ernic_get_be32(g_mem + SQ_GPA + 16);
    sq_psn = ernic_get_be32(g_mem + RQ_GPA + 4);
    check("rq-psn-in-sq-buffer", rq_psn == g_rq_psn);
    check("sq-psn-in-rq-buffer", sq_psn == g_sq_psn);

    ctx_reset();
    g_rq_psn = 0xff000001;
    g_sq_psn = 0xff000002;
    build_body(body, QP_ID, SQ_GPA, RQ_GPA);
    (void)ionic_adminq_dispatch_wqe(&g_ctx, IONIC_V1_ADMIN_QUERY_QP, body,
                                    sizeof(body));

    rq_psn = ernic_get_be32(g_mem + SQ_GPA + 16);
    sq_psn = ernic_get_be32(g_mem + RQ_GPA + 4);
    check("psns-masked-to-24-bits", rq_psn == 1 && sq_psn == 2);
}

/*
 * A qp_id with no mapping must fail the command rather than answer with a
 * zeroed buffer, which the driver would read as a perfectly good QP in
 * RESET.
 */
static void test_unknown_qp_fails(void)
{
    uint8_t body[34];

    ctx_reset();
    build_body(body, QP_ID + 1, SQ_GPA, RQ_GPA);
    check("unknown-qp-rejected",
          ionic_adminq_dispatch_wqe(&g_ctx, IONIC_V1_ADMIN_QUERY_QP, body,
                                    sizeof(body)) == IONIC_RC_ENOENT);
    check("unknown-qp-wrote-nothing", g_mem[RQ_GPA] == 0);
}

/* Same for a resource manager that refuses the query. */
static void test_query_failure_fails_the_command(void)
{
    uint8_t body[34];

    ctx_reset();
    g_query_rc = -22;
    build_body(body, QP_ID, SQ_GPA, RQ_GPA);
    check("query-failure-rejected",
          ionic_adminq_dispatch_wqe(&g_ctx, IONIC_V1_ADMIN_QUERY_QP, body,
                                    sizeof(body)) == IONIC_RC_ERDMA);
}

/* A short body has no addresses in it to trust, and is refused: it used to
 * succeed, leaving the driver to read the zeroed buffers as a QP in RESET. */
static void test_short_body_writes_nothing(void)
{
    uint8_t body[34];

    ctx_reset();
    build_body(body, QP_ID, SQ_GPA, RQ_GPA);
    check("short-body-rejected",
          ionic_adminq_dispatch_wqe(&g_ctx, IONIC_V1_ADMIN_QUERY_QP, body,
                                    33) == IONIC_RC_EINVAL);
    check("short-body-wrote-nothing", g_mem[RQ_GPA] == 0 && g_mem[SQ_GPA] == 0);
}

/*
 * MODIFY_QP must only reject an unresolved destination GID when a mesh
 * backend is actually attached.
 *
 * ionic_dp_node_from_gid() returns UINT32_MAX for two unrelated reasons:
 * no mesh is attached (loopback, nvmeof, s3 -- every peer is local and the
 * node id is never consulted), or the mesh is attached and no node owns
 * the GID. Treating the first as an error fails every MODIFY_QP on the
 * non-mesh backends, which is a regression this pins.
 */
static void build_modify_body(uint8_t *body, uint32_t qp_id)
{
    memset(body, 0, 60);
    ernic_put_be32(body + 0, 1U << 20); /* IB_QP_DEST_QPN */
    ernic_put_le32(body + 56, qp_id | (1U << 24));
}

static void test_modify_qp_unresolved_gid_only_fails_on_a_mesh(void)
{
    uint8_t body[60];

    /* No mesh: UINT32_MAX is the "everything is local" sentinel. */
    ctx_reset();
    build_modify_body(body, QP_ID);
    g_local_node = UINT32_MAX;
    g_node_from_gid = UINT32_MAX;
    check("loopback-modify-accepted",
          ionic_adminq_dispatch_wqe(&g_ctx, IONIC_V1_ADMIN_MODIFY_QP, body,
                                    sizeof(body)) == 0);

    /* Mesh attached and no node owns the GID: must fail, not guess. */
    ctx_reset();
    build_modify_body(body, QP_ID);
    g_local_node = 0;
    g_node_from_gid = UINT32_MAX;
    check("mesh-modify-unresolved-rejected",
          ionic_adminq_dispatch_wqe(&g_ctx, IONIC_V1_ADMIN_MODIFY_QP, body,
                                    sizeof(body)) == IONIC_RC_ENOENT);

    /* Mesh attached and the GID resolves: must proceed. */
    ctx_reset();
    build_modify_body(body, QP_ID);
    g_local_node = 0;
    g_node_from_gid = 2;
    check("mesh-modify-resolved-accepted",
          ionic_adminq_dispatch_wqe(&g_ctx, IONIC_V1_ADMIN_MODIFY_QP, body,
                                    sizeof(body)) == 0);
}

int main(void)
{
    g_dma = ernic_dma_create();
    if (!g_dma) {
        fprintf(stderr, "ernic_dma_create failed\n");
        return 1;
    }

    test_state_reaches_the_side_buffer();
    test_modify_qp_unresolved_gid_only_fails_on_a_mesh();
    test_every_state_round_trips();
    test_access_flags_are_translated();
    test_dest_is_the_drivers();
    test_failed_modify_changes_nothing();
    test_psns_are_reported();
    test_retries_round_trip();
    test_unknown_qp_fails();
    test_query_failure_fails_the_command();
    test_short_body_writes_nothing();

    ernic_dma_destroy(g_dma);
    if (failures) {
        printf("\n%d check(s) failed\n", failures);
        return 1;
    }
    printf("\nall checks passed\n");
    return 0;
}
