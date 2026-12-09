/*
 * ernic_dma.c - copying between host buffers and guest memory
 *
 * See ernic_dma.h.
 *
 * Copyright (C) Advanced Micro Devices, Inc.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the LICENSE_GPL.md file in the top-level directory.
 */

#include "ernic_dma.h"

#include <errno.h>
#include <limits.h> /* CHAR_BIT */
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h> /* PROT_READ, PROT_WRITE */
#include <sys/uio.h>

#include <linux/pci_regs.h>

#include "byteorder.h"
#include "dma_range.h"

struct ernic_dma {
    /* ERNIC_DMA_SGL_MAX entries; dma_sg_t's size is known only at run
     * time, from dma_sg_size(). */
    dma_sg_t *sg;
    struct iovec iov[ERNIC_DMA_SGL_MAX];
};

struct ernic_dma *ernic_dma_create(void)
{
    struct ernic_dma *dma = calloc(1, sizeof(*dma));
    if (!dma) {
        return NULL;
    }

    dma->sg = calloc(ERNIC_DMA_SGL_MAX, dma_sg_size());
    if (!dma->sg) {
        free(dma);
        return NULL;
    }
    return dma;
}

void ernic_dma_destroy(struct ernic_dma *dma)
{
    if (!dma) {
        return;
    }
    free(dma->sg);
    free(dma);
}

/* dma_xfer_piece()'s answer for a piece that needs too many entries */
#define DMA_PIECE_TOO_BIG 1

/* The widest register a store is sent to the client for */
#define DMA_REGISTER_MAX sizeof(uint64_t)

/* Whether a write of @len bytes at @gpa has the shape of a register store:
 * one, two, four or eight bytes, naturally aligned. */
static bool dma_is_register_store(uint64_t gpa, size_t len)
{
    return len && len <= DMA_REGISTER_MAX && !(len & (len - 1)) &&
           !(gpa & (len - 1));
}

/*
 * Copy one piece of a transfer, of a non-zero @len, through one list: @len
 * bytes at @off in the transfer's buffer, to or from @gpa. Returns 0,
 * DMA_PIECE_TOO_BIG if the piece needs more entries than the list holds
 * (and is more than one byte, so it can be halved), or a negative errno.
 * @write says which way: from @wbuf into the guest, or from the guest into
 * @rbuf; the other is NULL. Both point to the start of the transfer, so a
 * NULL one is never offset. The direction is a parameter, not which buffer
 * is NULL, so the static analyzer doesn't think both could be.
 */
static int dma_xfer_piece(struct ernic_dma *dma, vfu_ctx_t *vfu_ctx,
                          uint64_t gpa, bool write, uint8_t *rbuf,
                          const uint8_t *wbuf, size_t off, size_t len)
{
    size_t done = 0;
    int cnt;

    /* libvfio-user takes a guest address as a pointer (vfu_dma_addr_t).
     * NOLINTNEXTLINE(performance-no-int-to-ptr) */
    cnt = vfu_addr_to_sgl(vfu_ctx, (vfu_dma_addr_t)(uintptr_t)gpa, len, dma->sg,
                          ERNIC_DMA_SGL_MAX, write ? PROT_WRITE : PROT_READ);
    /* -(entries needed) - 1, with errno 0: more host mappings than there's
     * room for. */
    if (cnt < -1 && len > 1) {
        return DMA_PIECE_TOO_BIG;
    }
    if (cnt <= 0) {
        return -EIO;
    }

    size_t nsg = (size_t)cnt;

    /*
     * A window the client announced without a file descriptor can't be
     * mapped. With QEMU's x-peer-mmio that is another device's BAR, and a
     * register store to it, a doorbell, goes to the client as a message,
     * which the client performs as an MMIO write. Nothing else does: a
     * longer or unaligned write isn't a register access, and a read of a
     * register may have side effects.
     */
    if (write && nsg == 1 && dma_is_register_store(gpa, len) &&
        !vfu_sg_is_mappable(vfu_ctx, dma->sg)) {
        uint8_t reg[DMA_REGISTER_MAX];

        memcpy(reg, wbuf + off, len);
        return vfu_sgl_write(vfu_ctx, dma->sg, 1, reg, 0) == 0 ? 0 : -EIO;
    }

    if (vfu_sgl_get(vfu_ctx, dma->sg, dma->iov, nsg, 0) < 0) {
        return -EIO;
    }

    for (size_t i = 0; i < nsg && done < len; i++) {
        size_t n = dma->iov[i].iov_len;

        if (n > len - done) {
            n = len - done;
        }
        if (write) {
            memcpy(dma->iov[i].iov_base, wbuf + off + done, n);
        } else {
            memcpy(rbuf + off + done, dma->iov[i].iov_base, n);
        }
        done += n;
    }

    if (write) {
        vfu_sgl_mark_dirty(vfu_ctx, dma->sg, nsg);
    }
    vfu_sgl_put(vfu_ctx, dma->sg, dma->iov, nsg);
    return done == len ? 0 : -EIO;
}

/*
 * The transfer behind ernic_dma_read() and ernic_dma_write(), with @write,
 * @rbuf, and @wbuf as for dma_xfer_piece().
 */
static int dma_xfer(struct ernic_dma *dma, vfu_ctx_t *vfu_ctx, uint64_t gpa,
                    bool write, uint8_t *rbuf, const uint8_t *wbuf, size_t len)
{
    /*
     * The second halves of split pieces, still to be done, the last split's
     * on top. A piece at depth d of the splitting is at most len / 2^d
     * bytes, rounded up, and only a piece of two bytes or more is split, so
     * no more than one per bit of size_t is ever waiting.
     */
    size_t pending[sizeof(size_t) * CHAR_BIT];
    size_t npending = 0;
    size_t done = 0;
    size_t piece = len;

    if (!ernic_dma_range_ok(gpa, len)) {
        return -EINVAL;
    }
    /* libvfio-user maps a zero length to no entries, and vfu_sgl_get()
     * can't take none. Nor does it make a memory request, so it needs no
     * Bus Master Enable. */
    if (!len) {
        return 0;
    }
    if (!ernic_dma_bus_master(vfu_ctx)) {
        return -EPERM;
    }

    /*
     * A piece that needs more entries than one list holds is split in two,
     * and the halves are done in order, each split again if it still
     * doesn't fit. Each half is tried once, rather than the whole rest of
     * the transfer after every piece, which on fragmented memory maps
     * several times as often. A span of n bytes needs at most n entries,
     * so splitting ends by the time a piece is ERNIC_DMA_SGL_MAX bytes
     * long, and the list is free again before each piece is mapped.
     */
    for (;;) {
        int rc = dma_xfer_piece(dma, vfu_ctx, gpa + done, write, rbuf, wbuf,
                                done, piece);

        if (rc < 0) {
            return rc;
        }
        if (rc == DMA_PIECE_TOO_BIG) {
            pending[npending++] = piece - (piece / 2);
            piece /= 2;
            continue;
        }
        done += piece;
        if (npending == 0) {
            return 0;
        }
        piece = pending[--npending];
    }
}

int ernic_dma_read(struct ernic_dma *dma, vfu_ctx_t *vfu_ctx, uint64_t gpa,
                   void *buf, size_t len)
{
    return dma_xfer(dma, vfu_ctx, gpa, false, buf, NULL, len);
}

int ernic_dma_write(struct ernic_dma *dma, vfu_ctx_t *vfu_ctx, uint64_t gpa,
                    const void *buf, size_t len)
{
    return dma_xfer(dma, vfu_ctx, gpa, true, NULL, buf, len);
}

/* The most capabilities the list in the standard config space can hold,
 * at 4 bytes each after the header, so a walk going further has looped */
#define DMA_CAP_MAX ((PCI_CFG_SPACE_SIZE - PCI_STD_HEADER_SIZEOF) / 4)

/*
 * Whether the function is in D0, by the PowerState field of the Power
 * Management capability in config space @cfg. The capability list is walked
 * as a guest walks it. A function without the capability is always in D0,
 * as the unit tests' config spaces are. A list that leaves the space after
 * the header, or loops, says nothing, so the answer is no.
 */
static bool dma_in_d0(const uint8_t *cfg)
{
    /* The low two bits of a pointer are reserved */
    unsigned off = cfg[PCI_CAPABILITY_LIST] & ~3U;

    for (unsigned i = 0; i < DMA_CAP_MAX && off != 0; i++) {
        /* Masked, off is at most PCI_CFG_SPACE_SIZE - 4, so its ID and
         * next pointer are in the space */
        if (off < PCI_STD_HEADER_SIZEOF) {
            return false;
        }
        if (cfg[off + PCI_CAP_LIST_ID] == PCI_CAP_ID_PM) {
            /* D0 is 0 */
            return off <= PCI_CFG_SPACE_SIZE - PCI_PM_SIZEOF &&
                   (ernic_get_le16(cfg + off + PCI_PM_CTRL) &
                    PCI_PM_CTRL_STATE_MASK) == 0;
        }
        off = cfg[off + PCI_CAP_LIST_NEXT] & ~3U;
    }
    return off == 0;
}

bool ernic_dma_bus_master(vfu_ctx_t *vfu_ctx)
{
    const uint8_t *cfg = (const uint8_t *)vfu_pci_get_config_space(vfu_ctx);

    return cfg && (ernic_get_le16(cfg + PCI_COMMAND) & PCI_COMMAND_MASTER) &&
           dma_in_d0(cfg);
}
