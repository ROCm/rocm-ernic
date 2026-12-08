/* Copyright (c) Advanced Micro Devices, Inc. All rights reserved.
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * p4_engine.c — match-action pipeline execution
 *
 * The façade over the loader, the table store and the executor: the port
 * model, the frame bounds, the statistics, chunked program loading, and
 * the one entry point for table updates.  With no program loaded, every
 * frame is forwarded unchanged to the other port, byte-for-byte what the
 * emulator does without the engine, so turning the engine on changes
 * nothing until a program is loaded.
 */

#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ernic_attributes.h"
#include "p4/p4_engine.h"
#include "p4/p4_exec.h"
#include "p4/p4_json.h"
#include "p4/p4_table.h"

struct p4_engine {
    /*
     * The loaded bmv2 program, or NULL.  Everything downstream of this
     * pointer arrives from a file and from control-plane messages, so it is
     * untrusted; the loader validates it once here rather than leaving each
     * use to re-check.
     */
    struct p4_program *prog;
    /* Entries for @prog's tables; replaced whenever @prog is. */
    struct p4_entries *entries;

    /*
     * The program being loaded, if one is.  @load_got is both how much has
     * arrived and the only offset the next chunk may name, which is what
     * keeps the buffer free of holes without a range map.
     */
    uint8_t *load_buf;
    size_t load_total;
    size_t load_got;
    /*
     * Why the last load was refused, for a caller to report onwards.  A
     * begin clears it and every failed step sets it, so it never carries
     * an earlier load's reason.
     */
    char load_err[P4_ERR_MAX];

    /*
     * The program p4_engine_load_commit_baseline() committed, as it arrived,
     * for p4_engine_reset() to go back to, or NULL.
     */
    uint8_t *base_buf;
    size_t base_len;
    /* Whether the program or its tables have changed since the baseline was
     * committed, or since the engine was created if there is none */
    bool changed;
    /*
     * A reset failed to restore the baseline, so every frame is dropped and
     * every RDMA operation refused until a program is committed.
     */
    bool blocked;

    struct p4_stats stats;
};

struct p4_engine *p4_engine_create(void)
{
    struct p4_engine *eng = calloc(1, sizeof(*eng));
    return eng;
}

void p4_engine_destroy(struct p4_engine *eng)
{
    if (!eng) {
        return;
    }
    p4_engine_load_abort(eng);
    p4_entries_destroy(eng->entries);
    p4_json_free(eng->prog);
    free(eng->base_buf);
    free(eng);
}

int p4_engine_process_rdma(const struct p4_engine *eng,
                           const struct p4_extern_ops *ops,
                           const struct p4_rdma_meta *meta, bool *suppress)
{
    struct p4_exec_result er;
    int rc;

    if (!eng || !meta || !suppress) {
        return -EINVAL;
    }
    *suppress = false;
    if (eng->blocked) {
        return -EIO;
    }
    if (!eng->prog) {
        return -ENOENT;
    }

    rc = p4_exec_run_meta(eng->prog, eng->entries, ops, meta, &er);
    /* On an error as well: a drop made before the pipeline stopped is
     * still the program's decision.  See the header. */
    *suppress = er.dropped;
    return rc;
}

int p4_engine_update(struct p4_engine *eng, const struct p4_update *up,
                     char *err, size_t err_len)
{
    if (!eng || !up) {
        return -EINVAL;
    }
    if (!eng->prog) {
        if (err && err_len) {
            /* Copied rather than printed: the caller's buffer may be
             * shorter than the message, and a truncating snprintf of a
             * literal is a build warning. */
            static const char msg[] = "no program is loaded";
            size_t n = sizeof(msg) - 1U;

            if (n >= err_len) {
                n = err_len - 1U;
            }
            memcpy(err, msg, n);
            err[n] = '\0';
        }
        return -ENOENT;
    }

    int rc = p4_entries_update(eng->entries, eng->prog, up, err, err_len);
    if (rc == 0) {
        eng->changed = true;
    }
    return rc;
}

const char *p4_engine_load_error(const struct p4_engine *eng)
{
    return (eng && eng->load_err[0]) ? eng->load_err : NULL;
}

bool p4_engine_has_program(const struct p4_engine *eng)
{
    return eng != NULL && eng->prog != NULL;
}

void p4_engine_load_abort(struct p4_engine *eng)
{
    if (!eng) {
        return;
    }
    free(eng->load_buf);
    eng->load_buf = NULL;
    eng->load_total = 0;
    eng->load_got = 0;
}

/*
 * Record why a load step failed, for p4_engine_load_error().  Every failure
 * says why, so a caller never reads the reason an earlier load was refused
 * as the reason for this one.
 */
static void p4_engine_load_fail(struct p4_engine *eng, const char *fmt, ...)
    ERNIC_PRINTF_FORMAT(2, 3);

static void p4_engine_load_fail(struct p4_engine *eng, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    /* Truncation is fine here; the message is for a human. */
    (void)vsnprintf(eng->load_err, sizeof(eng->load_err), fmt, ap);
    va_end(ap);
}

int p4_engine_load_begin(struct p4_engine *eng, size_t total_len)
{
    if (!eng) {
        return -EINVAL;
    }

    /* A new load, so the last one's reason no longer applies. */
    eng->load_err[0] = '\0';

    if (total_len == 0) {
        p4_engine_load_fail(eng, "the program is empty");
        return -EINVAL;
    }
    if (total_len > P4_PROGRAM_MAX) {
        p4_engine_load_fail(eng, "the program is %zu bytes; the limit is %zu",
                            total_len, P4_PROGRAM_MAX);
        return -EINVAL;
    }

    /* Whatever was part-way through is gone; this is the only place a
     * second load is allowed to disturb a first. */
    p4_engine_load_abort(eng);

    eng->load_buf = malloc(total_len);
    if (!eng->load_buf) {
        p4_engine_load_fail(eng, "no memory for a %zu-byte program", total_len);
        return -ENOMEM;
    }
    eng->load_total = total_len;
    eng->load_got = 0;
    return 0;
}

int p4_engine_load_chunk(struct p4_engine *eng, uint64_t offset,
                         const void *data, size_t len)
{
    if (!eng) {
        return -EINVAL;
    }
    if (!eng->load_buf) {
        p4_engine_load_fail(eng, "a chunk arrived with no load in progress");
        return -EINVAL;
    }

    /* A null buffer is a failed chunk like any other, and the contract
     * in p4_engine.h is that a failed chunk abandons the load. Returning
     * without abandoning let a caller retry into a half-filled buffer
     * through this one door and no other. */
    if (!data || len == 0) {
        p4_engine_load_fail(eng, "a chunk at offset %" PRIu64 " has no data",
                            offset);
        p4_engine_load_abort(eng);
        return -EINVAL;
    }
    if (offset != eng->load_got) {
        p4_engine_load_fail(eng,
                            "a chunk at offset %" PRIu64
                            " is out of order: the next offset is %zu",
                            offset, eng->load_got);
        p4_engine_load_abort(eng);
        return -EINVAL;
    }

    /*
     * Compare against what is left rather than forming offset + len, which
     * would wrap.  offset is already known to equal load_got, and load_got
     * never exceeds load_total, so the subtraction cannot underflow.
     */
    if (len > eng->load_total - eng->load_got) {
        p4_engine_load_fail(eng,
                            "a %zu-byte chunk at offset %" PRIu64
                            " runs past the %zu-byte program",
                            len, offset, eng->load_total);
        p4_engine_load_abort(eng);
        return -EINVAL;
    }

    memcpy(eng->load_buf + eng->load_got, data, len);
    eng->load_got += len;
    return 0;
}

/*
 * Parse the @len bytes at @buf into *@prog, with empty tables for it in
 * *@entries.  Returns 0, or a negative errno with both left NULL and the
 * reason in load_err.
 */
static int p4_engine_parse(struct p4_engine *eng, const void *buf, size_t len,
                           struct p4_program **prog,
                           struct p4_entries **entries)
{
    *prog = NULL;
    *entries = NULL;

    /* The parser writes its reason into load_err on every failure. */
    int rc =
        p4_json_parse(buf, len, prog, eng->load_err, sizeof(eng->load_err));
    if (rc != 0) {
        return rc;
    }

    *entries = p4_entries_create(*prog);
    if (!*entries) {
        p4_engine_load_fail(eng, "no memory for the program's tables");
        p4_json_free(*prog);
        *prog = NULL;
        return -ENOMEM;
    }
    return 0;
}

/*
 * Run @prog over @entries from now on, or nothing if both are NULL, and free
 * what ran before.  A new program invalidates every entry: the tables it
 * names are not the tables the old entries were written for.
 */
static void p4_engine_install(struct p4_engine *eng, struct p4_program *prog,
                              struct p4_entries *entries)
{
    p4_entries_destroy(eng->entries);
    p4_json_free(eng->prog);
    eng->prog = prog;
    eng->entries = entries;
}

/* p4_engine_load_commit(), keeping the program as the baseline if @baseline */
static int p4_engine_commit(struct p4_engine *eng, bool baseline)
{
    if (!eng) {
        return -EINVAL;
    }
    if (!eng->load_buf || eng->load_got != eng->load_total) {
        /* The parser never saw this, so its reason from some earlier load
         * is not the reason now. */
        p4_engine_load_fail(eng, "the program is incomplete: %zu of %zu bytes",
                            eng->load_got, eng->load_total);
        p4_engine_load_abort(eng);
        return -EINVAL;
    }

    /* A program that replaces a running one only does so once it has been
     * accepted in full, so a bad load cannot leave the pipeline empty. */
    struct p4_program *prog;
    struct p4_entries *entries;
    int rc =
        p4_engine_parse(eng, eng->load_buf, eng->load_got, &prog, &entries);

    if (rc != 0) {
        p4_engine_load_abort(eng);
        return rc;
    }
    p4_engine_install(eng, prog, entries);

    if (baseline) {
        free(eng->base_buf);
        eng->base_buf = eng->load_buf;
        eng->base_len = eng->load_got;
        eng->load_buf = NULL;
    }
    p4_engine_load_abort(eng);
    eng->changed = !baseline;
    eng->blocked = false;
    return 0;
}

int p4_engine_load_commit(struct p4_engine *eng)
{
    return p4_engine_commit(eng, false);
}

int p4_engine_load_commit_baseline(struct p4_engine *eng)
{
    return p4_engine_commit(eng, true);
}

int p4_engine_reset(struct p4_engine *eng)
{
    struct p4_program *prog = NULL;
    struct p4_entries *entries = NULL;
    int rc = 0;

    if (!eng) {
        return -EINVAL;
    }

    /* A load that was begun and never committed */
    p4_engine_load_abort(eng);
    eng->load_err[0] = '\0';
    if (!eng->changed) {
        return 0;
    }

    if (eng->base_buf) {
        rc =
            p4_engine_parse(eng, eng->base_buf, eng->base_len, &prog, &entries);
    }

    /*
     * On failure the engine runs nothing, but blocked rather than empty:
     * with no program it forwards everything, and keeping the program the
     * reset was to remove would hand the guest's policy on to whoever has
     * the device next.  The next reset tries again.
     */
    p4_engine_install(eng, prog, entries);
    eng->blocked = rc != 0;
    eng->changed = rc != 0;
    return rc;
}

void p4_engine_load_progress(const struct p4_engine *eng, size_t *got,
                             size_t *total)
{
    if (got) {
        *got = eng ? eng->load_got : 0;
    }
    if (total) {
        *total = eng ? eng->load_total : 0;
    }
}

/* The other end of a two-port device. */
static uint32_t p4_peer_port(uint32_t port)
{
    return port == P4_PORT_HOST ? P4_PORT_UPLINK : P4_PORT_HOST;
}

int p4_engine_process(struct p4_engine *eng, uint32_t in_port,
                      const void *frame, size_t len, void *out, size_t out_cap,
                      struct p4_result *res)
{
    if (!eng || !frame || !out || !res || len == 0) {
        return -EINVAL;
    }
    if (in_port >= P4_PORT_COUNT) {
        return -EINVAL;
    }

    if (len > P4_FRAME_MAX) {
        eng->stats.frames_too_big++;
        return -EMSGSIZE;
    }
    if (len > out_cap) {
        return -ENOSPC;
    }

    memset(res, 0, sizeof(*res));
    eng->stats.frames_in[in_port]++;

    if (eng->blocked) {
        eng->stats.frames_dropped++;
        res->verdict = P4_VERDICT_DROP;
        return 0;
    }
    if (eng->prog) {
        struct p4_exec_result er;
        int rc =
            p4_exec_run(eng->prog, eng->entries, in_port, p4_peer_port(in_port),
                        frame, len, out, out_cap, &er);

        if (rc != 0) {
            /* A frame the program could not be run over is dropped rather
             * than forwarded unexamined: the pipeline is the policy, and
             * failing open would bypass it. */
            if (rc == -EBADMSG || rc == -EMSGSIZE) {
                eng->stats.parse_errors++;
            }
            eng->stats.frames_dropped++;
            res->verdict = P4_VERDICT_DROP;
            return 0;
        }
        if (er.dropped) {
            eng->stats.frames_dropped++;
            res->verdict = P4_VERDICT_DROP;
            return 0;
        }
        /*
         * A program that ran without assigning egress_spec has not chosen
         * a port.  Treat that as no opinion and forward as the no-program
         * path does, rather than reading the field's initial zero as a
         * request for port 0.
         *
         * Zero is P4_PORT_HOST, so the old reading sent every frame a
         * guest transmitted straight back into its own receive ring: the
         * guest's network became a silent loopback, counted as forwarded
         * rather than dropped.  Any program written for the RDMA path
         * does this, including tests/data/p4/fp8_policy.p4, which is the
         * worked example -- loading it cost the guest its Ethernet.
         *
         * A program that does mean port 0 says so, and is unaffected.
         */
        if (!er.egress_assigned) {
            res->verdict = P4_VERDICT_FORWARD;
            res->egress_port = p4_peer_port(in_port);
            res->len = er.len;
            eng->stats.frames_out[res->egress_port]++;
            return 0;
        }
        if (er.egress_spec >= P4_PORT_COUNT) {
            /* An egress_spec outside this device's ports is a drop, not an
             * index: a ported program may name a port we do not have. */
            eng->stats.frames_dropped++;
            res->verdict = P4_VERDICT_DROP;
            return 0;
        }
        res->verdict = P4_VERDICT_FORWARD;
        res->egress_port = er.egress_spec;
        res->len = er.len;
        eng->stats.frames_out[res->egress_port]++;
        return 0;
    }

    memcpy(out, frame, len);
    res->verdict = P4_VERDICT_FORWARD;
    res->egress_port = p4_peer_port(in_port);
    res->len = len;

    eng->stats.frames_out[res->egress_port]++;
    return 0;
}

void p4_engine_get_stats(const struct p4_engine *eng, struct p4_stats *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (eng) {
        *out = eng->stats;
    }
}
