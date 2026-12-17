// SPDX-FileCopyrightText: 2025 Chimera NAS contributors
// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <stdint.h>

struct chimera_vfs_state;
struct prometheus_metrics;
struct chimera_vfs_claim_metrics;

enum chimera_vfs_claim_recall_event {
    CHIMERA_VFS_CLAIM_RECALL_RECEIVED,        /* the backend asked for a record back */
    CHIMERA_VFS_CLAIM_RECALL_HELD,            /* it arrived while the record was still being acquired */
    CHIMERA_VFS_CLAIM_RECALL_STALE,           /* no claim held that record any more */
    CHIMERA_VFS_CLAIM_RECALL_BROKEN,          /* the holder was told to give it back */
    CHIMERA_VFS_CLAIM_RECALL_REVOKED_DEAD,    /* the holder's client was dead: revoked at once */
    CHIMERA_VFS_CLAIM_RECALL_REVOKED_DEADLINE,/* the holder did not answer in time: revoked */
    CHIMERA_VFS_CLAIM_RECALL_EVENTS
};

struct chimera_vfs_claim_metrics *
chimera_vfs_claim_metrics_create(
    struct prometheus_metrics *metrics);

void
chimera_vfs_claim_metrics_destroy(
    struct prometheus_metrics        *metrics,
    struct chimera_vfs_claim_metrics *cm);

/* Both are no-ops when metrics are off.  Any thread; the caller may hold
 * file->lock. */
void
chimera_vfs_claim_metrics_count(
    struct chimera_vfs_state           *state,
    enum chimera_vfs_claim_recall_event ev);

/* Sample the time from a recall (a chimera_vfs_now_ticks() stamp) to now. */
void
chimera_vfs_claim_metrics_recall_done(
    struct chimera_vfs_state *state,
    uint64_t                  started_ticks);

/* Read back, for tests. */
uint64_t
chimera_vfs_claim_metrics_events(
    struct chimera_vfs_state           *state,
    enum chimera_vfs_claim_recall_event ev);

uint64_t
chimera_vfs_claim_metrics_samples(
    struct chimera_vfs_state *state);
