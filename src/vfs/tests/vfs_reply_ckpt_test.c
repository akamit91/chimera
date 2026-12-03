// SPDX-FileCopyrightText: 2026 Chimera-NAS Project Contributors
//
// SPDX-License-Identifier: LGPL-2.1-only

/*
 * Proves the CHIMERA_VFS_CAP_ATOMIC_REPLY_CKPT plumbing added on top of
 * chimera_vfs_mkdir_at_rc() in isolation, with no NFS or RED code involved
 * (Task 6' Step 4's "narrowest vertical slice", mkdir_at only).
 *
 * Two shim modules wrap memfs for every op except that they intercept
 * OP_MKDIR_AT's completion:
 *   - "replyckpt" advertises CHIMERA_VFS_CAP_ATOMIC_REPLY_CKPT and, when a
 *     reply_ckpt is attached, records the key/value pair into its own
 *     in-memory map synchronously, before the mkdir's completion reaches the
 *     caller -- standing in for "persisted in the same commit as the op" the
 *     way a real backend's transaction would (verified directly against the
 *     shim's own map, not through chimera_vfs_get_key(), since a real
 *     backend's atomic persistence is private storage the generic VFS layer
 *     never reads back through the op -- see struct chimera_vfs_reply_ckpt's
 *     comment in vfs_module.h).
 *   - "noreplyckpt" does NOT advertise the capability (plain memfs
 *     capabilities), proving a reply_ckpt passed to a non-capable backend is
 *     silently ignored rather than breaking the op -- the regression guard
 *     for "must not block other backends' use case".
 */

#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include "common/platform.h"
#else /* ifdef _WIN32 */
#include <unistd.h>
#endif /* ifdef _WIN32 */
#undef NDEBUG
#include <assert.h>

#include "evpl/evpl.h"
#include "vfs/vfs.h"
#include "vfs/vfs_procs.h"
#include "vfs/vfs_release.h"
#include "vfs/sdk/vfs_attrs.h"
#include "vfs/sdk/vfs_cred.h"
#include "vfs/sdk/vfs_error.h"
#include "vfs/sdk/vfs_fh_magic.h"
#include "vfs/sdk/vfs_module.h"
#include "vfs/sdk/vfs_request.h"
#include "common/logging.h"
#include "prometheus-c.h"

#define TEST_PASS(name) fprintf(stderr, "  PASS: %s\n", name)

extern struct chimera_vfs_module vfs_memfs;

/* ---- the replyckpt shim ------------------------------------------------- */

#define CKPT_MAP_MAX 8

struct ckpt_entry {
    uint8_t  key[64];
    uint32_t key_len;
    uint8_t  value[64];
    uint32_t value_len;
    int      used;
};

static struct ckpt_entry   ckpt_map[CKPT_MAP_MAX];
static int                 ckpt_map_n;

static void
ckpt_map_reset(void)
{
    memset(ckpt_map, 0, sizeof(ckpt_map));
    ckpt_map_n = 0;
} /* ckpt_map_reset */

static void
ckpt_map_put(
    const void *key,
    uint32_t    key_len,
    const void *value,
    uint32_t    value_len)
{
    struct ckpt_entry *e;

    assert(ckpt_map_n < CKPT_MAP_MAX);
    assert(key_len <= sizeof(e->key));
    assert(value_len <= sizeof(e->value));

    e = &ckpt_map[ckpt_map_n++];
    memcpy(e->key, key, key_len);
    e->key_len = key_len;
    memcpy(e->value, value, value_len);
    e->value_len = value_len;
    e->used      = 1;
} /* ckpt_map_put */

/* Returns 1 and copies the value out if key is present, else 0. */
static int
ckpt_map_get(
    const void *key,
    uint32_t    key_len,
    uint8_t    *value_out,
    uint32_t   *value_len_out)
{
    for (int i = 0; i < ckpt_map_n; i++) {
        if (ckpt_map[i].used && ckpt_map[i].key_len == key_len &&
            memcmp(ckpt_map[i].key, key, key_len) == 0) {
            memcpy(value_out, ckpt_map[i].value, ckpt_map[i].value_len);
            *value_len_out = ckpt_map[i].value_len;
            return 1;
        }
    }
    return 0;
} /* ckpt_map_get */

/* Reentrancy is fine here: this test never issues two concurrent mkdir_at
 * calls on this shim, same as vfs_split_blocking_test.c's single static
 * dispatch_tid array. */
static struct chimera_vfs_reply_ckpt *pending_ckpt;
static chimera_vfs_complete_callback_t pending_orig_complete;

static void
replyckpt_mkdir_at_complete_wrapper(struct chimera_vfs_request *request)
{
    chimera_vfs_complete_callback_t orig = pending_orig_complete;

    if (pending_ckpt && request->status == CHIMERA_VFS_OK) {
        /* Stands in for a real backend's same-transaction persist: happens
         * synchronously, before the original completion (and therefore
         * before the caller's callback and the request's release) runs. */
        ckpt_map_put(pending_ckpt->key, pending_ckpt->key_len,
                    pending_ckpt->value, pending_ckpt->value_len);
    }

    pending_ckpt           = NULL;
    pending_orig_complete  = NULL;
    orig(request);
} /* replyckpt_mkdir_at_complete_wrapper */

static void
replyckpt_dispatch(
    struct chimera_vfs_request *request,
    void                       *private_data)
{
    if (request->opcode == CHIMERA_VFS_OP_MKDIR_AT &&
        request->mkdir_at.reply_ckpt) {
        assert(pending_ckpt == NULL);
        pending_ckpt          = request->mkdir_at.reply_ckpt;
        pending_orig_complete = request->complete;
        request->complete     = replyckpt_mkdir_at_complete_wrapper;
    }

    vfs_memfs.dispatch(request, private_data);
} /* replyckpt_dispatch */

/* Mirrors what a real non-capable backend does: it never looks at
 * reply_ckpt at all, so a request carrying one just runs as a plain
 * mkdir_at. */
static void
noreplyckpt_dispatch(
    struct chimera_vfs_request *request,
    void                       *private_data)
{
    vfs_memfs.dispatch(request, private_data);
} /* noreplyckpt_dispatch */

SYMBOL_EXPORT struct chimera_vfs_module vfs_replyckpt = {
    .sdk_version = CHIMERA_VFS_SDK_VERSION,
    .name        = "replyckpt",
    .fh_magic    = CHIMERA_VFS_FH_MAGIC_MEMFS,
    .dispatch    = replyckpt_dispatch,
};

/* Plain memfs capabilities, no CAP_ATOMIC_REPLY_CKPT: proves a reply_ckpt
 * handed to a non-capable backend is silently ignored. */
SYMBOL_EXPORT struct chimera_vfs_module vfs_noreplyckpt = {
    .sdk_version = CHIMERA_VFS_SDK_VERSION,
    .name        = "noreplyckpt",
    .fh_magic    = CHIMERA_VFS_FH_MAGIC_MEMFS,
    .dispatch    = noreplyckpt_dispatch,
};

/* ---- harness ------------------------------------------------------------ */

struct test_ctx {
    int                             done;
    enum chimera_vfs_error          status;
    struct chimera_vfs             *vfs;
    struct chimera_vfs_thread      *vfs_thread;
    struct evpl                    *evpl;
    struct chimera_vfs_cred         cred;
    uint8_t                         fh[CHIMERA_VFS_FH_SIZE];
    uint32_t                        fh_len;
    struct chimera_vfs_open_handle *handle;
};

static void
wait_done(struct test_ctx *ctx)
{
    while (!ctx->done) {
        evpl_continue(ctx->evpl);
    }
    ctx->done = 0;
} /* wait_done */

static void
mount_cb(
    struct chimera_vfs_thread *thread,
    enum chimera_vfs_error     status,
    void                      *private_data)
{
    struct test_ctx *ctx = private_data;

    ctx->status = status;
    ctx->done   = 1;
} /* mount_cb */

static void
lookup_cb(
    enum chimera_vfs_error    error_code,
    struct chimera_vfs_attrs *attr,
    void                     *private_data)
{
    struct test_ctx *ctx = private_data;

    ctx->status = error_code;
    if (error_code == CHIMERA_VFS_OK) {
        memcpy(ctx->fh, attr->va_fh, attr->va_fh_len);
        ctx->fh_len = attr->va_fh_len;
    }
    ctx->done = 1;
} /* lookup_cb */

static void
openfh_cb(
    enum chimera_vfs_error          error_code,
    struct chimera_vfs_open_handle *handle,
    void                           *private_data)
{
    struct test_ctx *ctx = private_data;

    ctx->status = error_code;
    ctx->handle = handle;
    ctx->done   = 1;
} /* openfh_cb */

static void
mkdir_cb(
    enum chimera_vfs_error    error_code,
    struct chimera_vfs_attrs *set_attr,
    struct chimera_vfs_attrs *attr,
    struct chimera_vfs_attrs *dir_pre_attr,
    struct chimera_vfs_attrs *dir_post_attr,
    void                     *private_data)
{
    struct test_ctx *ctx = private_data;

    ctx->status = error_code;
    ctx->done   = 1;
} /* mkdir_cb */

struct get_key_result {
    int      done;
    int      found;
    uint8_t  value[64];
    uint32_t value_len;
};

static void
get_key_cb(
    enum chimera_vfs_error error_code,
    const void            *value,
    uint32_t               value_len,
    void                  *private_data)
{
    struct get_key_result *r = private_data;

    r->found = (error_code == CHIMERA_VFS_OK);
    if (r->found) {
        assert(value_len <= sizeof(r->value));
        memcpy(r->value, value, value_len);
        r->value_len = value_len;
    }
    r->done = 1;
} /* get_key_cb */

static void
run_phase(
    const char *label,
    const char *module_name,
    const char *kv_module_name,
    int         expect_persisted)
{
    struct test_ctx                 ctx = { 0 };
    struct chimera_vfs_module_cfg   module_cfgs[2];
    struct prometheus_metrics      *metrics;
    struct chimera_vfs_open_handle *mnt;
    uint8_t                         root_fh[CHIMERA_VFS_FH_SIZE];
    uint32_t                        root_fh_len;
    struct chimera_vfs_attrs        sattr;
    struct chimera_vfs_reply_ckpt   ckpt;
    static const char               ckpt_key[]   = "nfs41/reply/xyz";
    static const char               ckpt_value[] = "cached-reply-bytes";
    uint8_t                         got_value[64];
    uint32_t                        got_value_len = 0;
    int                             found;

    fprintf(stderr, "Phase: %s\n", label);

    ckpt_map_reset();

    chimera_vfs_cred_init_unix(&ctx.cred, 0, 0, 0, NULL);

    vfs_replyckpt.capabilities   = vfs_memfs.capabilities |
        CHIMERA_VFS_CAP_ATOMIC_REPLY_CKPT;
    vfs_replyckpt.init           = vfs_memfs.init;
    vfs_replyckpt.destroy        = vfs_memfs.destroy;
    vfs_replyckpt.thread_init    = vfs_memfs.thread_init;
    vfs_replyckpt.thread_destroy = vfs_memfs.thread_destroy;

    vfs_noreplyckpt.capabilities   = vfs_memfs.capabilities;
    vfs_noreplyckpt.init           = vfs_memfs.init;
    vfs_noreplyckpt.destroy        = vfs_memfs.destroy;
    vfs_noreplyckpt.thread_init    = vfs_memfs.thread_init;
    vfs_noreplyckpt.thread_destroy = vfs_memfs.thread_destroy;

    metrics = prometheus_metrics_create(NULL, NULL, 0);
    assert(metrics != NULL);

    memset(module_cfgs, 0, sizeof(module_cfgs));
    strncpy(module_cfgs[0].module_name, module_name, sizeof(module_cfgs[0].module_name) - 1);

    ctx.evpl = evpl_create(NULL);
    assert(ctx.evpl != NULL);

    ctx.vfs = chimera_vfs_init(0, 0, module_cfgs, 1, kv_module_name, 60, 0, 0, 0, metrics);
    assert(ctx.vfs != NULL);

    ctx.vfs_thread = chimera_vfs_thread_init(ctx.evpl, ctx.vfs);
    assert(ctx.vfs_thread != NULL);

    chimera_vfs_mkfs(ctx.vfs_thread, NULL, module_name, "fs0", NULL,
                     mount_cb, &ctx);
    wait_done(&ctx);
    assert(ctx.status == CHIMERA_VFS_OK);

    chimera_vfs_mount(ctx.vfs_thread, NULL, "/test", module_name, "fs0", NULL,
                      mount_cb, &ctx);
    wait_done(&ctx);
    assert(ctx.status == CHIMERA_VFS_OK);

    chimera_vfs_get_root_fh(ctx.vfs_thread->vfs, root_fh, &root_fh_len);
    chimera_vfs_lookup(ctx.vfs_thread, &ctx.cred, root_fh, root_fh_len,
                       "test", 4, CHIMERA_VFS_ATTR_FH | CHIMERA_VFS_ATTR_MASK_STAT, 0,
                       lookup_cb, &ctx);
    wait_done(&ctx);
    assert(ctx.status == CHIMERA_VFS_OK);

    chimera_vfs_open_fh(ctx.vfs_thread, &ctx.cred, ctx.fh, ctx.fh_len,
                        CHIMERA_VFS_OPEN_INFERRED, openfh_cb, &ctx);
    wait_done(&ctx);
    assert(ctx.status == CHIMERA_VFS_OK);
    mnt = ctx.handle;

    memset(&sattr, 0, sizeof(sattr));
    sattr.va_set_mask = CHIMERA_VFS_ATTR_MODE;
    sattr.va_mode     = 0755;

    ckpt.key       = ckpt_key;
    ckpt.key_len   = sizeof(ckpt_key);
    ckpt.value     = ckpt_value;
    ckpt.value_len = sizeof(ckpt_value);

    chimera_vfs_mkdir_at_rc(ctx.vfs_thread, &ctx.cred, mnt, "d", 1,
                            &sattr, CHIMERA_VFS_ATTR_FH, 0, 0,
                            &ckpt, mkdir_cb, &ctx);
    wait_done(&ctx);
    assert(ctx.status == CHIMERA_VFS_OK);

    /* "replyckpt" persists atomically into its own map and needs no default
     * KV; "noreplyckpt" has no capability, so persistence (when it happens
     * at all) is the VFS core's non-atomic fallback into the default KV --
     * check whichever applies to this phase. */
    found = ckpt_map_get(ckpt_key, sizeof(ckpt_key), got_value, &got_value_len);
    if (!found && kv_module_name) {
        struct get_key_result r = { 0 };

        chimera_vfs_get_key(ctx.vfs_thread, ckpt_key, sizeof(ckpt_key),
                            get_key_cb, &r);
        while (!r.done) {
            evpl_continue(ctx.evpl);
        }
        found         = r.found;
        got_value_len = r.value_len;
        memcpy(got_value, r.value, r.value_len);
    }
    assert(found == expect_persisted);
    if (expect_persisted) {
        assert(got_value_len == sizeof(ckpt_value));
        assert(memcmp(got_value, ckpt_value, got_value_len) == 0);
    }

    /* A plain chimera_vfs_mkdir_at() (no reply_ckpt) must not touch the
     * map -- confirms the field is a pure no-op addition when unused. */
    ckpt_map_reset();
    memset(&sattr, 0, sizeof(sattr));
    sattr.va_set_mask = CHIMERA_VFS_ATTR_MODE;
    sattr.va_mode     = 0755;
    chimera_vfs_mkdir_at(ctx.vfs_thread, &ctx.cred, mnt, "d2", 2,
                        &sattr, CHIMERA_VFS_ATTR_FH, 0, 0, mkdir_cb, &ctx);
    wait_done(&ctx);
    assert(ctx.status == CHIMERA_VFS_OK);
    assert(ckpt_map_n == 0);

    chimera_vfs_release(ctx.vfs_thread, mnt);

    chimera_vfs_umount(ctx.vfs_thread, NULL, "/test", mount_cb, &ctx);
    wait_done(&ctx);
    assert(ctx.status == CHIMERA_VFS_OK);

    chimera_vfs_rmfs(ctx.vfs_thread, NULL, module_name, "fs0", mount_cb, &ctx);
    wait_done(&ctx);
    assert(ctx.status == CHIMERA_VFS_OK);

    chimera_vfs_thread_destroy(ctx.vfs_thread);
    chimera_vfs_destroy(ctx.vfs);
    evpl_destroy(ctx.evpl);
    prometheus_metrics_destroy(metrics);

    TEST_PASS(label);
} /* run_phase */

int
main(
    int    argc,
    char **argv)
{
    chimera_log_init();

    run_phase("capable backend persists reply_ckpt atomically with mkdir",
              "replyckpt", NULL, 1);
    /* chimera_vfs_init() always configures a default KV module (memkv when
     * none is named), so there is no "no KV at all" case to construct here;
     * the capability-gated choice between atomic persist and KV fallback is
     * exactly what the two phases above cover. */
    run_phase("non-capable backend falls back to the default KV",
              "noreplyckpt", "memkv", 1);

    fprintf(stderr, "All reply checkpoint tests passed!\n");
    return 0;
} /* main */
