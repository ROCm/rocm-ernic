/* Copyright (c) Advanced Micro Devices, Inc. All rights reserved.
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * ionic_rdma_devcmd.h — ionic RDMA devcmd handler (opcodes 50-53)
 */

#ifndef IONIC_RDMA_DEVCMD_H
#define IONIC_RDMA_DEVCMD_H

#include <stdint.h>
#include <vfio-user/libvfio-user.h>

#include "rocm_ernic_compat.h"

/*
 * The opcodes (enum ionic_cmd_opcode in ionic_if.h).  They arrive through
 * both the BAR0 devcmd window and the Ethernet admin queue, which forward
 * them to ionic_rdma_devcmd_dispatch().
 */
#define IONIC_CMD_RDMA_RESET_LIF     50
#define IONIC_CMD_RDMA_CREATE_EQ     51
#define IONIC_CMD_RDMA_CREATE_CQ     52
#define IONIC_CMD_RDMA_CREATE_ADMINQ 53

struct ionic_rdma_devcmd_state;
struct ionic_eth_emu;

/* Callback type for triggering a numbered MSI-X interrupt. */
typedef int (*ionic_irq_trigger_fn_t)(void *opaque, int vec);

struct ionic_rdma_devcmd_state *ionic_rdma_devcmd_create(vfu_ctx_t *vfu_ctx);

void ionic_rdma_devcmd_destroy(struct ionic_rdma_devcmd_state *s);

/* Main dispatch — registered with ionic_eth_emu as the RDMA handler. */
void ionic_rdma_devcmd_dispatch(void *opaque, const uint8_t *cmd,
                                uint8_t *comp);

/*
 * What RDMA_RESET_LIF does, for it and for a device reset: forget the EQs
 * and admin queues, free everything the guest created through them, and
 * free the admin queue context.  Nothing is written to guest memory.  @s
 * may be NULL.
 */
void ionic_rdma_devcmd_reset(struct ionic_rdma_devcmd_state *s);

/*
 * Supply the emulator used to raise EQ MSI-X vectors.  It is also handed
 * the admin queue context for AQ doorbells, and told when that goes, so it
 * has to outlive @s: ionic_rdma_devcmd_destroy() clears its pointer.
 */
void ionic_rdma_devcmd_set_eth_emu(struct ionic_rdma_devcmd_state *s,
                                   struct ionic_eth_emu *eth_emu);

/*
 * What the admin queue context needs: the RDMA core (@handle, from
 * pvrdma_device_create()), the statistics it counts into (ernic_stats.h, or
 * NULL for none), the faults to inject (ionic_fault.h, or NULL for none),
 * and the datapath to register rings with.  The context is created
 * at CREATE_ADMINQ and freed at RDMA_RESET_LIF, so @s keeps these and hands
 * them to each new one, as well as to the one it has now.  Each must stay
 * valid while the guest can reach @s; ionic_rdma_devcmd_destroy() uses none
 * of them.
 *
 * ionic_rdma_devcmd_set_datapath() also routes the datapath's CQ
 * notifications through the same EQ machinery.
 */
void ionic_rdma_devcmd_set_pvrdma(struct ionic_rdma_devcmd_state *s,
                                  pvrdma_handle_t handle);
struct ernic_stats;
void ionic_rdma_devcmd_set_stats(struct ionic_rdma_devcmd_state *s,
                                 struct ernic_stats *stats);
struct ionic_fault_set;
void ionic_rdma_devcmd_set_faults(struct ionic_rdma_devcmd_state *s,
                                  struct ionic_fault_set *faults);
struct ionic_datapath;
void ionic_rdma_devcmd_set_datapath(struct ionic_rdma_devcmd_state *s,
                                    struct ionic_datapath *dp);

/*
 * Post an ionic_v1_eqe announcing that @cq_id has completions, then raise the
 * MSI-X vector behind @eq_id.  Without this the driver never runs
 * ionic_poll_eq() and every admin command it posts times out.
 */
int ionic_rdma_devcmd_post_cq_event(struct ionic_rdma_devcmd_state *s,
                                    uint32_t eq_id, uint32_t cq_id);

/* Return the admin queue context (may be NULL until CREATE_ADMINQ). */
struct ionic_adminq_ctx *ionic_rdma_devcmd_get_adminq_ctx(
    struct ionic_rdma_devcmd_state *s);

#endif /* IONIC_RDMA_DEVCMD_H */
