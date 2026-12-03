// SPDX-FileCopyrightText: 2025-2026 Chimera-NAS Project Contributors
//
// SPDX-License-Identifier: LGPL-2.1-only

#include <inttypes.h>
#include <xxhash.h>

#include "nfs4_procs.h"
#include "nfs4_status.h"
#include "nfs4_attr.h"
#include "nfs4_named_attr.h"
#include "server/server.h"
#include "nfs_internal.h"
#include "vfs/vfs_procs.h"
#include "vfs/vfs_release.h"
#include "vfs/vfs_claim.h"
#include "vfs/vfs_pnfs.h"
#include "nfs_kv_keys.h"

/*
 * REMOVE idempotency across a mid-COMPOUND crash (Task 6', generalizing
 * nfs4_proc_create.c's CREATE/NF4DIR pattern to REMOVE).
 *
 * A crash between remove_at's own commit and the COMPOUND's reply being sent
 * would otherwise lose all memory of the name having been removed: a
 * client's retry re-runs remove_at, which this time correctly does NOT find
 * the name -- but that NFS4ERR_NOENT is the WRONG exactly-once answer, since
 * the original (uncrashed) attempt would have replied NFS4_OK. Before
 * dispatching remove_at, the session's slot (sessionid + slotid,
 * CHIMERA_KV_TYPE_NFS4_REMOVE_CKPT -- see nfs_kv_remove_ckpt_key) durably
 * records the *intent* -- which parent and name this slot's remove_at is
 * about to commit -- atomically with that commit
 * (chimera_vfs_remove_at_rc's reply_ckpt).
 *
 * Before dispatching remove_at, REMOVE checks this record first: a match
 * (same parent fh + name) means this exact remove already committed in a
 * prior attempt that crashed before replying, so the reply is NFS4_OK
 * without re-running remove_at at all -- unlike CREATE's replay, no live
 * lookup is needed, because REMOVE's reply carries no information about the
 * removed object, only the parent's change_info4, which (as for CREATE's
 * replay) is reported non-atomic/zero (RFC 7530 2.2.6) in both the normal
 * and replay paths today. A miss (no record, or one for a different
 * parent/name) proceeds exactly as before, now also writing the new intent.
 */
#define NFS4_REMOVE_CKPT_MAGIC 0x314B5244u /* "DRK1" */

/* Value: magic(4) + parent_fh_len(1) + parent_fh + name_len(1) + name. Same
 * shape and sizing as nfs4_proc_create.c's NFS4_CREATE_CKPT_VALUE_MAX. */
#define NFS4_REMOVE_CKPT_VALUE_MAX \
        (4 + 1 + (CHIMERA_VFS_FH_SIZE + 16) + 1 + (CHIMERA_VFS_NAME_MAX - 1))

static uint32_t
nfs4_remove_ckpt_serialize(
    uint8_t    *buf,
    uint32_t    buf_size,
    const void *parent_fh,
    uint32_t    parent_fh_len,
    const void *name,
    uint32_t    name_len)
{
    uint32_t p = 0;

    if (parent_fh_len > 255 || name_len > 255 ||
        buf_size < 4 + 1 + parent_fh_len + 1 + name_len) {
        return 0;
    }

    nfs_kv_put_le32(buf, &p, NFS4_REMOVE_CKPT_MAGIC);
    buf[p++] = (uint8_t) parent_fh_len;
    memcpy(buf + p, parent_fh, parent_fh_len);
    p += parent_fh_len;
    buf[p++] = (uint8_t) name_len;
    memcpy(buf + p, name, name_len);
    p += name_len;
    return p;
} /* nfs4_remove_ckpt_serialize */

/* True if the stored checkpoint names the same (parent fh, name) this REMOVE
 * is about to act on -- i.e. this is a retry of the request that wrote it,
 * not an unrelated earlier use of the same slot. */
static int
nfs4_remove_ckpt_matches(
    const uint8_t *buf,
    uint32_t       len,
    const void    *parent_fh,
    uint32_t       parent_fh_len,
    const void    *name,
    uint32_t       name_len)
{
    uint32_t p;
    uint32_t stored_len;

    if (len < 5 || nfs_kv_le32(buf) != NFS4_REMOVE_CKPT_MAGIC) {
        return 0;
    }

    p          = 4;
    stored_len = buf[p++];
    if (p + stored_len > len || stored_len != parent_fh_len ||
        memcmp(buf + p, parent_fh, parent_fh_len) != 0) {
        return 0;
    }
    p += stored_len;

    if (p >= len) {
        return 0;
    }
    stored_len = buf[p++];
    if (p + stored_len > len || stored_len != name_len ||
        memcmp(buf + p, name, name_len) != 0) {
        return 0;
    }

    return 1;
} /* nfs4_remove_ckpt_matches */

/* REMOVE of a name inside a named-attribute directory deletes the named stream
 * of that name from the base file. */
static void
chimera_nfs4_remove_stream_complete(
    enum chimera_vfs_error          error_code,
    const struct chimera_vfs_attrs *pre_attr,
    const struct chimera_vfs_attrs *post_attr,
    void                           *private_data)
{
    struct nfs_request *req = private_data;
    struct REMOVE4res  *res = &req->res_compound.resarray[req->index].opremove;

    chimera_vfs_release(req->thread->vfs_thread, req->handle);
    req->handle = NULL;

    if (error_code != CHIMERA_VFS_OK) {
        res->status = chimera_nfs4_errno_to_nfsstat4(error_code);
        chimera_nfs4_compound_complete(req, res->status);
        return;
    }

    /* change_info4 is non-atomic and best-effort here (mirrors the ordinary
     * REMOVE path, which also leaves it zeroed). */
    res->resok4.cinfo.atomic = 0;
    res->resok4.cinfo.before = 0;
    res->resok4.cinfo.after  = 0;

    res->status = NFS4_OK;
    chimera_nfs4_compound_complete(req, NFS4_OK);
} /* chimera_nfs4_remove_stream_complete */

static void
chimera_nfs4_remove_attrdir_open_callback(
    enum chimera_vfs_error          error_code,
    struct chimera_vfs_open_handle *handle,
    void                           *private_data)
{
    struct nfs_request *req  = private_data;
    struct REMOVE4args *args = &req->args_compound->argarray[req->index].opremove;
    struct REMOVE4res  *res  = &req->res_compound.resarray[req->index].opremove;

    if (error_code != CHIMERA_VFS_OK) {
        res->status = chimera_nfs4_errno_to_nfsstat4(error_code);
        chimera_nfs4_compound_complete(req, res->status);
        return;
    }

    req->handle = handle;

    chimera_vfs_remove_stream(req->thread->vfs_thread, &req->cred,
                              handle,
                              args->target.data, args->target.len,
                              chimera_nfs4_remove_stream_complete,
                              req);
} /* chimera_nfs4_remove_attrdir_open_callback */

/*
 * REMOVE.  When pNFS is enabled the target may be a flex-files file whose data
 * lives in a backing file on a data server; removing the last link must also
 * delete that backing file or it leaks.  The pNFS layout state is an opaque
 * attribute on the file (CHIMERA_VFS_ATTR_PNFS_LAYOUT, {deviceid, backing-fh}),
 * so we LOOKUP the target first to capture it, remove the MDS file, then -- if
 * it was the last link to a pNFS-backed file -- delete the backing file on the
 * steered data server (best effort: the MDS namespace entry is already gone).
 */
struct nfs4_remove_ctx {
    struct nfs_request             *req;
    struct chimera_vfs_open_handle *parent_handle;
    struct chimera_vfs_open_handle *ds_root_handle;
    uint8_t                         deviceid[CHIMERA_VFS_DEVICEID_SIZE];
    uint64_t                        fileid;
    int                             have_layout;
    char                            backing_name[24];
    /* Reply checkpoint storage for nfs4_remove_mds's idempotency check
     * (see the file-header comment above); unused when req->session is
     * NULL or the parent's backend cannot persist one. */
    struct chimera_vfs_reply_ckpt    ckpt;
    uint8_t                          ckpt_key[CHIMERA_KV_NFS_KEY_MAX];
    uint8_t                          ckpt_value[NFS4_REMOVE_CKPT_VALUE_MAX];
};

static void
nfs4_remove_finish(
    struct nfs4_remove_ctx *ctx,
    nfsstat4                status)
{
    struct nfs_request *req = ctx->req;
    struct REMOVE4res  *res = &req->res_compound.resarray[req->index].opremove;

    if (ctx->ds_root_handle) {
        chimera_vfs_release(req->thread->vfs_thread, ctx->ds_root_handle);
        ctx->ds_root_handle = NULL;
    }
    if (ctx->parent_handle) {
        chimera_vfs_release(req->thread->vfs_thread, ctx->parent_handle);
        ctx->parent_handle = NULL;
    }

    res->status = status;
    chimera_nfs4_compound_complete(req, status);
} /* nfs4_remove_finish */

static void
nfs4_remove_ds_backing_complete(
    enum chimera_vfs_error    error_code,
    struct chimera_vfs_attrs *pre_attr,
    struct chimera_vfs_attrs *post_attr,
    void                     *private_data)
{
    if (error_code != CHIMERA_VFS_OK) {
        chimera_nfs_error(
            "pNFS: failed to delete data-server backing file (err=%d); space leaked",
            error_code);
    }

    /* Best effort: the MDS file is already gone, so a failure to delete the
     * backing file only leaks data-server space; do not fail the REMOVE. */
    nfs4_remove_finish(private_data, NFS4_OK);
} /* nfs4_remove_ds_backing_complete */

static void
nfs4_remove_ds_root_opened(
    enum chimera_vfs_error          error_code,
    struct chimera_vfs_open_handle *handle,
    void                           *private_data)
{
    struct nfs4_remove_ctx *ctx = private_data;

    if (error_code != CHIMERA_VFS_OK) {
        nfs4_remove_finish(ctx, NFS4_OK);
        return;
    }

    ctx->ds_root_handle = handle;

    snprintf(ctx->backing_name, sizeof(ctx->backing_name), "%016" PRIx64, ctx->fileid);

    chimera_nfs_info("pNFS: deleting data-server backing file %s for removed file",
                     ctx->backing_name);

    chimera_vfs_remove_at(ctx->req->thread->vfs_thread, &ctx->req->cred,
                          ctx->ds_root_handle,
                          ctx->backing_name, strlen(ctx->backing_name),
                          NULL, 0, 0, 0, 0, NULL,
                          nfs4_remove_ds_backing_complete, ctx);
} /* nfs4_remove_ds_root_opened */

static void
nfs4_remove_mds_complete(
    enum chimera_vfs_error    error_code,
    struct chimera_vfs_attrs *pre_attr,
    struct chimera_vfs_attrs *post_attr,
    void                     *private_data)
{
    struct nfs4_remove_ctx      *ctx = private_data;
    struct chimera_vfs          *vfs = ctx->req->thread->shared->vfs;
    const struct chimera_vfs_ds *ds;
    struct REMOVE4res           *res =
        &ctx->req->res_compound.resarray[ctx->req->index].opremove;

    if (error_code != CHIMERA_VFS_OK) {
        nfs4_remove_finish(ctx, chimera_nfs4_errno_to_nfsstat4(error_code));
        return;
    }

    /* change_info4 for the parent directory (RFC 7530 §16.25.5), from its
     * change attribute pre/post the unlink. */
    chimera_nfs4_set_changeinfo(&res->resok4.cinfo, pre_attr, post_attr);

    if (!ctx->have_layout) {
        nfs4_remove_finish(ctx, NFS4_OK);
        return;
    }

    ds = chimera_vfs_pnfs_find_device(vfs, ctx->deviceid);
    if (!ds || ds->root_fh_len == 0) {
        nfs4_remove_finish(ctx, NFS4_OK);
        return;
    }

    chimera_vfs_open_fh(ctx->req->thread->vfs_thread, &ctx->req->cred,
                        ds->root_fh, ds->root_fh_len,
                        CHIMERA_VFS_OPEN_DIRECTORY | CHIMERA_VFS_OPEN_INFERRED,
                        nfs4_remove_ds_root_opened, ctx);
} /* nfs4_remove_mds_complete */

/* Checkpoint lookup callback for nfs4_remove_mds's idempotency check (see
 * the file-header comment). A match means this exact remove already
 * committed in a prior attempt that crashed before replying; a miss (or no
 * checkpoint support) proceeds to remove_at, now also recording the new
 * intent. */
static void
nfs4_remove_ckpt_get_cb(
    enum chimera_vfs_error error_code,
    const void            *value,
    uint32_t                value_len,
    void                   *private_data)
{
    struct nfs4_remove_ctx *ctx  = private_data;
    struct nfs_request     *req  = ctx->req;
    struct REMOVE4args     *args = &req->args_compound->argarray[req->index].opremove;

    if (error_code == CHIMERA_VFS_OK && value &&
        nfs4_remove_ckpt_matches(value, value_len,
                                 ctx->parent_handle->fh, ctx->parent_handle->fh_len,
                                 args->target.data, args->target.len)) {
        struct REMOVE4res *res = &req->res_compound.resarray[req->index].opremove;

        /* Same non-atomic/zero change_info4 fallback the ordinary REMOVE
         * path already uses when it has no pre/post snapshot (see
         * chimera_nfs4_remove_stream_complete above); the replay path never
         * ran the pre/post getattr pair that would populate it for real. */
        res->resok4.cinfo.atomic = 0;
        res->resok4.cinfo.before = 0;
        res->resok4.cinfo.after  = 0;
        nfs4_remove_finish(ctx, NFS4_OK);
        return;
    }

    ctx->ckpt.key_len   = nfs_kv_remove_ckpt_key(ctx->ckpt_key,
                                                 req->session->nfs4_session_id,
                                                 req->replay_slot_id);
    ctx->ckpt.key       = ctx->ckpt_key;
    ctx->ckpt.value_len = nfs4_remove_ckpt_serialize(ctx->ckpt_value,
                                                     sizeof(ctx->ckpt_value),
                                                     ctx->parent_handle->fh,
                                                     ctx->parent_handle->fh_len,
                                                     args->target.data,
                                                     args->target.len);
    ctx->ckpt.value     = ctx->ckpt_value;

    chimera_vfs_remove_at_rc(req->thread->vfs_thread, &req->cred,
                             ctx->parent_handle,
                             args->target.data, args->target.len,
                             NULL, 0, 0,
                             CHIMERA_VFS_ATTR_CHANGE | CHIMERA_VFS_ATTR_CTIME,
                             CHIMERA_VFS_ATTR_CHANGE | CHIMERA_VFS_ATTR_CTIME,
                             NULL,
                             &ctx->ckpt,
                             nfs4_remove_mds_complete, ctx);
} /* nfs4_remove_ckpt_get_cb */

static void
nfs4_remove_mds(struct nfs4_remove_ctx *ctx)
{
    struct nfs_request *req  = ctx->req;
    struct REMOVE4args *args = &req->args_compound->argarray[req->index].opremove;

    if (req->session &&
        chimera_vfs_can_persist_reply_ckpt(req->thread->vfs_thread, ctx->parent_handle)) {
        uint32_t key_len = nfs_kv_remove_ckpt_key(ctx->ckpt_key,
                                                  req->session->nfs4_session_id,
                                                  req->replay_slot_id);
        chimera_vfs_get_key(req->thread->vfs_thread, ctx->ckpt_key, key_len,
                            nfs4_remove_ckpt_get_cb, ctx);
        return;
    }

    chimera_vfs_remove_at(req->thread->vfs_thread, &req->cred,
                          ctx->parent_handle,
                          args->target.data, args->target.len,
                          NULL, 0, 0,
                          CHIMERA_VFS_ATTR_CHANGE | CHIMERA_VFS_ATTR_CTIME,
                          CHIMERA_VFS_ATTR_CHANGE | CHIMERA_VFS_ATTR_CTIME,
                          NULL,
                          nfs4_remove_mds_complete, ctx);
} /* nfs4_remove_mds */

static void
nfs4_remove_lookup_complete(
    enum chimera_vfs_error    error_code,
    struct chimera_vfs_attrs *attr,
    struct chimera_vfs_attrs *dir_attr,
    void                     *private_data)
{
    struct nfs4_remove_ctx *ctx = private_data;
    struct nfs_request     *req = ctx->req;

    /* RFC 7530 §10.4.4: a REMOVE of a delegated file must recall the
     * delegation first.  We looked the target up to learn its FH; if a caching
     * lease is held, kick the recall and tell the client to retry
     * (NFS4ERR_DELAY).  The retry finds no lease and the remove proceeds. */
    if (chimera_server_config_get_nfs4_delegations(req->thread->shared->config) &&
        error_code == CHIMERA_VFS_OK &&
        (attr->va_set_mask & CHIMERA_VFS_ATTR_FH)) {
        uint64_t fh_hash = XXH3_64bits(attr->va_fh, attr->va_fh_len) & INT64_MAX;

        if (chimera_vfs_claim_break_caching(req->thread->vfs->vfs_state,
                                            attr->va_fh, attr->va_fh_len,
                                            fh_hash)) {
            nfs4_remove_finish(ctx, NFS4ERR_DELAY);
            return;
        }
    }

    /* Capture the pNFS layout iff this is the last link to the file; a file
     * with remaining hard links must keep its backing data. */
    if (error_code == CHIMERA_VFS_OK &&
        (attr->va_set_mask & CHIMERA_VFS_ATTR_PNFS_LAYOUT) &&
        attr->va_pnfs_len >= CHIMERA_VFS_DEVICEID_SIZE &&
        (attr->va_set_mask & CHIMERA_VFS_ATTR_NLINK) && attr->va_nlink == 1) {
        memcpy(ctx->deviceid, attr->va_pnfs, CHIMERA_VFS_DEVICEID_SIZE);
        ctx->fileid      = (attr->va_set_mask & CHIMERA_VFS_ATTR_INUM) ? attr->va_ino : 0;
        ctx->have_layout = 1;
    }

    nfs4_remove_mds(ctx);
} /* nfs4_remove_lookup_complete */

static void
chimera_nfs4_remove_open_callback(
    enum chimera_vfs_error          error_code,
    struct chimera_vfs_open_handle *parent_handle,
    void                           *private_data)
{
    struct nfs4_remove_ctx *ctx  = private_data;
    struct nfs_request     *req  = ctx->req;
    struct REMOVE4args     *args = &req->args_compound->argarray[req->index].opremove;

    if (error_code != CHIMERA_VFS_OK) {
        nfs4_remove_finish(ctx, chimera_nfs4_errno_to_nfsstat4(error_code));
        return;
    }

    ctx->parent_handle = parent_handle;

    /* Look the victim up first when delegations OR pNFS are in play: the FH lets
     * us recall a delegation (RFC 7530 §10.4.4) before the remove, and the pNFS
     * attrs let us delete its data-server backing file afterwards.  Skip the
     * extra LOOKUP entirely otherwise (have_layout stays 0). */
    if (chimera_server_config_get_nfs4_delegations(req->thread->shared->config) ||
        chimera_vfs_pnfs_enabled(req->thread->shared->vfs)) {
        chimera_vfs_lookup_at(req->thread->vfs_thread, &req->cred,
                              parent_handle,
                              args->target.data, args->target.len,
                              CHIMERA_VFS_ATTR_FH | CHIMERA_VFS_ATTR_PNFS_LAYOUT |
                              CHIMERA_VFS_ATTR_NLINK | CHIMERA_VFS_ATTR_INUM,
                              0,
                              nfs4_remove_lookup_complete, ctx);
    } else {
        nfs4_remove_mds(ctx);
    }
} /* chimera_nfs4_remove_open_callback */

void
chimera_nfs4_remove(
    struct chimera_server_nfs_thread *thread,
    struct nfs_request               *req,
    struct nfs_argop4                *argop,
    struct nfs_resop4                *resop)
{
    struct REMOVE4args     *args = &argop->opremove;
    struct REMOVE4res      *res  = &resop->opremove;
    struct nfs4_remove_ctx *ctx;

    req->handle = NULL;

    if (req->fhlen == 0) {
        res->status = NFS4ERR_NOFILEHANDLE;
        chimera_nfs4_compound_complete(req, res->status);
        return;
    }

    res->status = chimera_nfs4_validate_name(&args->target);

    if (res->status != NFS4_OK) {
        chimera_nfs4_compound_complete(req, res->status);
        return;
    }

    /* REMOVE inside a named-attribute directory: drop the named stream. */
    if (chimera_nfs4_fh_is_attrdir(req->fh, req->fhlen)) {
        const uint8_t *base;
        int            base_len;

        chimera_nfs4_attrdir_base(req->fh, req->fhlen, &base, &base_len);

        chimera_vfs_open_fh(thread->vfs_thread, &req->cred,
                            base, base_len,
                            CHIMERA_VFS_OPEN_INFERRED | CHIMERA_VFS_OPEN_PATH,
                            chimera_nfs4_remove_attrdir_open_callback,
                            req);
        return;
    }

    ctx = xdr_dbuf_alloc_space(sizeof(*ctx), req->encoding->dbuf);
    chimera_nfs_abort_if(ctx == NULL, "Failed to allocate space");
    memset(ctx, 0, sizeof(*ctx));
    ctx->req = req;

    chimera_vfs_open_fh(thread->vfs_thread, &req->cred,
                        req->fh,
                        req->fhlen,
                        CHIMERA_VFS_OPEN_INFERRED | CHIMERA_VFS_OPEN_PATH | CHIMERA_VFS_OPEN_DIRECTORY,
                        chimera_nfs4_remove_open_callback,
                        ctx);
} /* chimera_nfs4_remove */
