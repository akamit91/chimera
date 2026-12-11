// SPDX-FileCopyrightText: 2026 Chimera-NAS Project Contributors
//
// SPDX-License-Identifier: LGPL-2.1-only

/*
 * Retry-later claim answers at the VFS level.  A shim module, "claimmod", is
 * memfs in every respect except that its dispatch counts claim acquires and
 * can answer one with a chosen status.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#undef NDEBUG
#include <assert.h>

#include "evpl/evpl.h"
#include "vfs/vfs.h"
#include "vfs/vfs_claim.h"
#include "vfs/vfs_internal.h"
#include "vfs/vfs_procs.h"
#include "vfs/vfs_release.h"
#include "vfs/sdk/vfs_attrs.h"
#include "vfs/sdk/vfs_cred.h"
#include "vfs/sdk/vfs_error.h"
#include "vfs/sdk/vfs_fh_magic.h"
#include "vfs/sdk/vfs_module.h"
#include "vfs/sdk/vfs_request.h"
#include "common/logging.h"
#include "common/macros.h"
#include "prometheus-c.h"

#define CHECK(cond, name)                                                       \
        do {                                                                    \
            if (!(cond)) {                                                      \
                fprintf(stderr, "  FAIL: %s (%s:%d)\n", name, __FILE__, __LINE__); \
                abort();                                                        \
            }                                                                   \
            fprintf(stderr, "  PASS: %s\n", name);                              \
        } while (0)

extern struct chimera_vfs_module vfs_memfs;

/* ---- the claimmod shim ------------------------------------------------- */

struct shim_rec {
    /* Acquires are dispatched inline on the calling (test) thread. */
    int acquires;
    /* The status the next acquire returns; CHIMERA_VFS_OK delegates to memfs. */
    enum chimera_vfs_error answer;
};

static struct shim_rec shim;

static void
claimmod_dispatch(
    struct chimera_vfs_request *request,
    void                       *private_data)
{
    if (request->opcode == CHIMERA_VFS_OP_CLAIM_ACQUIRE) {
        shim.acquires++;
        if (shim.answer != CHIMERA_VFS_OK) {
            request->claim_acquire.r_granted = 0;
            request->status                  = shim.answer;
            request->complete(request);
            return;
        }
    }
    vfs_memfs.dispatch(request, private_data);
} /* claimmod_dispatch */

/* Found by chimera_vfs_init via dlsym("vfs_claimmod"), which is why the test
 * binary is linked with ENABLE_EXPORTS. */
SYMBOL_EXPORT struct chimera_vfs_module vfs_claimmod = {
    .sdk_version = CHIMERA_VFS_SDK_VERSION,
    .name        = "claimmod",
    .fh_magic    = CHIMERA_VFS_FH_MAGIC_MEMFS,
    .dispatch    = claimmod_dispatch,
};

/* ---- harness ------------------------------------------------------------ */

struct env {
    int                             done;
    enum chimera_vfs_error          status;
    struct chimera_vfs             *vfs;
    struct chimera_vfs_thread      *thread;
    struct evpl                    *evpl;
    struct prometheus_metrics      *metrics;
    struct chimera_vfs_cred         cred;
    uint8_t                         fh[CHIMERA_VFS_FH_SIZE];
    uint32_t                        fh_len;
    struct chimera_vfs_open_handle *handle;
    struct chimera_vfs_file_state  *file;
};

static void
wait_done(struct env *env)
{
    while (!env->done) {
        evpl_continue(env->evpl);
    }
    env->done = 0;
} /* wait_done */

static void
mount_cb(
    struct chimera_vfs_thread *thread,
    enum chimera_vfs_error     status,
    void                      *private_data)
{
    struct env *env = private_data;

    env->status = status;
    env->done   = 1;
} /* mount_cb */

static void
lookup_cb(
    enum chimera_vfs_error    error_code,
    struct chimera_vfs_attrs *attr,
    void                     *private_data)
{
    struct env *env = private_data;

    env->status = error_code;
    if (error_code == CHIMERA_VFS_OK) {
        memcpy(env->fh, attr->va_fh, attr->va_fh_len);
        env->fh_len = attr->va_fh_len;
    }
    env->done = 1;
} /* lookup_cb */

static void
openfh_cb(
    enum chimera_vfs_error          error_code,
    struct chimera_vfs_open_handle *oh,
    void                           *private_data)
{
    struct env *env = private_data;

    env->status = error_code;
    env->handle = oh;
    env->done   = 1;
} /* openfh_cb */

static void
openat_cb(
    enum chimera_vfs_error          error_code,
    struct chimera_vfs_open_handle *oh,
    struct chimera_vfs_attrs       *set_attr,
    struct chimera_vfs_attrs       *attr,
    struct chimera_vfs_attrs       *dir_pre,
    struct chimera_vfs_attrs       *dir_post,
    void                           *private_data)
{
    struct env *env = private_data;

    env->status = error_code;
    env->handle = oh;
    if (error_code == CHIMERA_VFS_OK) {
        memcpy(env->fh, oh->fh, oh->fh_len);
        env->fh_len = oh->fh_len;
    }
    env->done = 1;
} /* openat_cb */

/* Bring up one VFS instance whose only file module is claimmod with the given
 * capabilities, with a file "/test/f" whose handle stays open. */
static void
env_open(
    struct env *env,
    uint64_t    caps)
{
    struct chimera_vfs_module_cfg   module_cfgs[2];
    struct chimera_vfs_open_handle *mnt;
    struct chimera_vfs_attrs        sattr;
    uint8_t                         root_fh[CHIMERA_VFS_FH_SIZE];
    uint32_t                        root_fh_len;

    memset(env, 0, sizeof(*env));
    memset(&shim, 0, sizeof(shim));
    chimera_vfs_cred_init_unix(&env->cred, 0, 0, 0, NULL);

    vfs_claimmod.capabilities   = caps;
    vfs_claimmod.init           = vfs_memfs.init;
    vfs_claimmod.destroy        = vfs_memfs.destroy;
    vfs_claimmod.thread_init    = vfs_memfs.thread_init;
    vfs_claimmod.thread_destroy = vfs_memfs.thread_destroy;

    env->metrics = prometheus_metrics_create(NULL, NULL, 0);
    assert(env->metrics != NULL);

    memset(module_cfgs, 0, sizeof(module_cfgs));
    strncpy(module_cfgs[0].module_name, "claimmod", sizeof(module_cfgs[0].module_name) - 1);
    strncpy(module_cfgs[1].module_name, "memkv", sizeof(module_cfgs[1].module_name) - 1);

    env->evpl = evpl_create(NULL);
    assert(env->evpl != NULL);

    /* No sync pool and no async pool: every op runs inline on its caller. */
    env->vfs = chimera_vfs_init(0, 0, module_cfgs, 2, "memkv", 60, 0, 0, 0, env->metrics);
    assert(env->vfs != NULL);

    env->thread = chimera_vfs_thread_init(env->evpl, env->vfs);
    assert(env->thread != NULL);

    chimera_vfs_mkfs(env->thread, NULL, "claimmod", "fs0", NULL, mount_cb, env);
    wait_done(env);
    assert(env->status == CHIMERA_VFS_OK);

    chimera_vfs_mount(env->thread, NULL, "/test", "claimmod", "fs0", NULL, mount_cb, env);
    wait_done(env);
    assert(env->status == CHIMERA_VFS_OK);

    chimera_vfs_get_root_fh(env->thread->vfs, root_fh, &root_fh_len);
    chimera_vfs_lookup(env->thread, &env->cred, root_fh, root_fh_len, "test", 4,
                       CHIMERA_VFS_ATTR_FH | CHIMERA_VFS_ATTR_MASK_STAT, 0, lookup_cb, env);
    wait_done(env);
    assert(env->status == CHIMERA_VFS_OK);

    chimera_vfs_open_fh(env->thread, &env->cred, env->fh, env->fh_len,
                        CHIMERA_VFS_OPEN_INFERRED, openfh_cb, env);
    wait_done(env);
    assert(env->status == CHIMERA_VFS_OK);
    mnt = env->handle;

    memset(&sattr, 0, sizeof(sattr));
    sattr.va_set_mask = CHIMERA_VFS_ATTR_MODE;
    sattr.va_mode     = 0644;

    chimera_vfs_open_at(env->thread, &env->cred, mnt, "f", 1, CHIMERA_VFS_OPEN_CREATE,
                        &sattr, CHIMERA_VFS_ATTR_FH, 0, 0, openat_cb, env);
    wait_done(env);
    assert(env->status == CHIMERA_VFS_OK);
    chimera_vfs_release(env->thread, mnt);

    env->file = chimera_vfs_state_get(env->vfs->vfs_state, env->fh, env->fh_len,
                                      chimera_vfs_hash(env->fh, env->fh_len), true);
    assert(env->file != NULL);
} /* env_open */

static void
env_close(struct env *env)
{
    chimera_vfs_state_put(env->vfs->vfs_state, env->file);
    chimera_vfs_release(env->thread, env->handle);

    chimera_vfs_umount(env->thread, NULL, "/test", mount_cb, env);
    wait_done(env);
    assert(env->status == CHIMERA_VFS_OK);

    chimera_vfs_rmfs(env->thread, NULL, "claimmod", "fs0", mount_cb, env);
    wait_done(env);
    assert(env->status == CHIMERA_VFS_OK);

    chimera_vfs_thread_destroy(env->thread);
    chimera_vfs_destroy(env->vfs);
    evpl_destroy(env->evpl);
    prometheus_metrics_destroy(env->metrics);
} /* env_close */

/* memfs capabilities without AGGREGATE: a backend that arbitrates byte
 * ranges only. */
#define CAPS_PLAIN (vfs_memfs.capabilities & ~(uint64_t) CHIMERA_VFS_CAP_CLAIM_AGGREGATE)

struct acq {
    int                               fired;
    enum chimera_vfs_claim_result result;
    struct chimera_vfs_claim_conflict conflict;
};

static void
acq_cb(
    enum chimera_vfs_claim_result            result,
    struct chimera_vfs_claim                *granted,
    const struct chimera_vfs_claim_conflict *conflict,
    void                                    *private_data)
{
    struct acq *a = private_data;

    a->fired  = 1;
    a->result = result;
    memset(&a->conflict, 0, sizeof(a->conflict));
    if (conflict) {
        a->conflict = *conflict;
    }
} /* acq_cb */

/* One direct (projecting) range acquire on the test file.  The caller owns
 * claim and ticket, and releases the claim if the result is GRANTED. */
static void
acquire_range(
    struct env                         *env,
    struct chimera_vfs_claim           *claim,
    struct chimera_vfs_pending_acquire *ticket,
    const struct chimera_claim_owner   *owner,
    uint64_t                            offset,
    uint64_t                            length,
    struct acq                         *out)
{
    memset(claim, 0, sizeof(*claim));
    memset(ticket, 0, sizeof(*ticket));
    memset(out, 0, sizeof(*out));
    chimera_vfs_claim_init_range(claim, true, false, offset, length, owner);
    chimera_vfs_claim_acquire(env->thread, env->vfs->vfs_state, env->file, claim, ticket,
                              false, false, acq_cb, NULL, out);
    assert(out->fired);
} /* acquire_range */

static void
init_nfs_owner(
    struct chimera_claim_owner *owner,
    uint64_t                    client,
    uint64_t                    owner_id)
{
    memset(owner, 0, sizeof(*owner));
    owner->proto      = CHIMERA_CLAIM_PROTO_NFSV4;
    owner->client_key = client;
    owner->owner_lo   = owner_id;
} /* init_nfs_owner */

/* ---- tests -------------------------------------------------------------- */

static void
test_retry_denies_without_a_holder(void)
{
    struct env                         env;
    struct chimera_claim_owner         owner, other;
    struct chimera_vfs_claim           claim, other_claim;
    struct chimera_vfs_pending_acquire ticket, other_ticket;
    struct acq                         a, b;
    int                                asked;

    fprintf(stderr, "\ntest_retry_denies_without_a_holder\n");
    env_open(&env, CAPS_PLAIN);
    init_nfs_owner(&owner, 1, 1);
    init_nfs_owner(&other, 2, 2);

    shim.answer = CHIMERA_VFS_ERETRY;
    acquire_range(&env, &claim, &ticket, &owner, 100, 50, &a);
    CHECK(shim.acquires == 1, "the backend was asked once");
    CHECK(a.result == CHIMERA_CLAIM_DENIED, "ERETRY is a denial");
    CHECK(a.conflict.retry == 1, "the conflict carries the retry flag");
    CHECK(a.conflict.offset == 100 && a.conflict.length == 50,
          "the conflict names the requested range, not the whole file");

    /* A denial must roll back the optimistic local insert.  A leaked claim
     * would deny a different owner locally, without asking the backend. */
    shim.answer = CHIMERA_VFS_OK;
    asked       = shim.acquires;
    acquire_range(&env, &other_claim, &other_ticket, &other, 100, 50, &b);
    CHECK(b.result == CHIMERA_CLAIM_GRANTED, "another owner is granted the range after ERETRY");
    CHECK(shim.acquires == asked + 1, "the other owner's acquire reached the backend");
    chimera_vfs_claim_release(env.vfs->vfs_state, env.file, &other_claim);

    shim.answer = CHIMERA_VFS_EIO;
    acquire_range(&env, &claim, &ticket, &owner, 100, 50, &a);
    CHECK(a.result == CHIMERA_CLAIM_DENIED, "EIO is a denial");
    CHECK(a.conflict.retry == 0, "EIO does not carry the retry flag");

    shim.answer = CHIMERA_VFS_OK;
    asked       = shim.acquires;
    acquire_range(&env, &other_claim, &other_ticket, &other, 100, 50, &b);
    CHECK(b.result == CHIMERA_CLAIM_GRANTED, "another owner is granted the range after EIO");
    CHECK(shim.acquires == asked + 1, "the other owner's acquire reached the backend again");
    chimera_vfs_claim_release(env.vfs->vfs_state, env.file, &other_claim);

    shim.answer = CHIMERA_VFS_OK;
    acquire_range(&env, &claim, &ticket, &owner, 100, 50, &a);
    CHECK(a.result == CHIMERA_CLAIM_GRANTED, "the same range is granted once the backend answers");
    chimera_vfs_claim_release(env.vfs->vfs_state, env.file, &claim);

    env_close(&env);
} /* test_retry_denies_without_a_holder */

int
main(
    int    argc,
    char **argv)
{
    chimera_log_init();

    test_retry_denies_without_a_holder();

    fprintf(stderr, "All claim session tests passed!\n");
    return 0;
} /* main */
