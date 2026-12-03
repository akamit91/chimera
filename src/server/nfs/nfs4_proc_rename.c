// SPDX-FileCopyrightText: 2025-2026 Chimera-NAS Project Contributors
//
// SPDX-License-Identifier: LGPL-2.1-only

#include <xxhash.h>

#include "nfs4_procs.h"
#include "nfs4_attr.h"
#include "server/server.h"
#include "vfs/vfs_procs.h"
#include "vfs/vfs_release.h"
#include "vfs/vfs_claim.h"
#include "nfs4_status.h"
#include "nfs_kv_keys.h"

/*
 * RENAME idempotency across a mid-COMPOUND crash (Task 6', generalizing
 * nfs4_proc_link.c's LINK pattern to RENAME).
 *
 * A crash between rename_at's own commit and the COMPOUND's reply being
 * sent would otherwise lose all memory of the rename having happened: a
 * client's retry re-runs rename_at, which this time correctly does NOT find
 * the source name -- but that NFS4ERR_NOENT is the WRONG exactly-once
 * answer, since the original (uncrashed) attempt would have replied
 * NFS4_OK. Before dispatching rename_at, the session's slot (sessionid +
 * slotid, CHIMERA_KV_TYPE_NFS4_RENAME_CKPT -- see nfs_kv_rename_ckpt_key)
 * durably records the *intent* -- which source parent, source name,
 * destination parent, and destination name this slot's rename_at is about
 * to commit -- atomically with that commit (chimera_vfs_rename_at_rc's
 * reply_ckpt).
 *
 * Before dispatching rename_at, RENAME checks this record first: a match
 * (same source parent fh + source name + dest parent fh + dest name) means
 * this exact rename already committed in a prior attempt that crashed
 * before replying, so the reply is NFS4_OK without re-running rename_at at
 * all -- like REMOVE's and LINK's replay (and unlike CREATE's), no live
 * lookup is needed, because RENAME4res carries no information about the
 * renamed object, only the two parents' change_info4, which (as for
 * CREATE/REMOVE/LINK's replay) is reported non-atomic/zero (RFC 7530 2.2.6)
 * in both the normal and replay paths today. A miss (no record, or one for
 * a different source/dest pair) proceeds exactly as before, now also
 * writing the new intent.
 *
 * Record shape differs from all three existing ops: RENAME's intent is
 * (source PARENT fh, source name, dest parent fh, dest name) -- unlike
 * LINK, whose first field is the existing SOURCE OBJECT's fh, not its
 * parent's, since LINK names an object that already exists while RENAME
 * (like CREATE/REMOVE) only ever names things by (parent, name).
 */
#define NFS4_RENAME_CKPT_MAGIC 0x314B4E52u /* "RNK1" */

/* Value: magic(4) + src_dir_fh_len(1) + src_dir_fh + src_name_len(1) +
 * src_name + dst_dir_fh_len(1) + dst_dir_fh + dst_name_len(1) + dst_name.
 * Same two-fh-plus-two-names shape as NFS4_LINK_CKPT_VALUE_MAX, but with a
 * second name instead of a single shared one. */
#define NFS4_RENAME_CKPT_VALUE_MAX \
        (4 + 1 + (CHIMERA_VFS_FH_SIZE + 16) + 1 + (CHIMERA_VFS_NAME_MAX - 1) + \
         1 + (CHIMERA_VFS_FH_SIZE + 16) + 1 + (CHIMERA_VFS_NAME_MAX - 1))

static uint32_t
nfs4_rename_ckpt_serialize(
    uint8_t    *buf,
    uint32_t    buf_size,
    const void *src_dir_fh,
    uint32_t    src_dir_fh_len,
    const void *src_name,
    uint32_t    src_name_len,
    const void *dst_dir_fh,
    uint32_t    dst_dir_fh_len,
    const void *dst_name,
    uint32_t    dst_name_len)
{
    uint32_t p = 0;

    if (src_dir_fh_len > 255 || src_name_len > 255 ||
        dst_dir_fh_len > 255 || dst_name_len > 255 ||
        buf_size < 4 + 1 + src_dir_fh_len + 1 + src_name_len +
        1 + dst_dir_fh_len + 1 + dst_name_len) {
        return 0;
    }

    nfs_kv_put_le32(buf, &p, NFS4_RENAME_CKPT_MAGIC);
    buf[p++] = (uint8_t) src_dir_fh_len;
    memcpy(buf + p, src_dir_fh, src_dir_fh_len);
    p += src_dir_fh_len;
    buf[p++] = (uint8_t) src_name_len;
    memcpy(buf + p, src_name, src_name_len);
    p += src_name_len;
    buf[p++] = (uint8_t) dst_dir_fh_len;
    memcpy(buf + p, dst_dir_fh, dst_dir_fh_len);
    p += dst_dir_fh_len;
    buf[p++] = (uint8_t) dst_name_len;
    memcpy(buf + p, dst_name, dst_name_len);
    p += dst_name_len;
    return p;
} /* nfs4_rename_ckpt_serialize */

/* True if the stored checkpoint names the same (source parent fh, source
 * name, dest parent fh, dest name) this RENAME is about to act on -- i.e.
 * this is a retry of the request that wrote it, not an unrelated earlier
 * use of the same slot. */
static int
nfs4_rename_ckpt_matches(
    const uint8_t *buf,
    uint32_t       len,
    const void    *src_dir_fh,
    uint32_t       src_dir_fh_len,
    const void    *src_name,
    uint32_t       src_name_len,
    const void    *dst_dir_fh,
    uint32_t       dst_dir_fh_len,
    const void    *dst_name,
    uint32_t       dst_name_len)
{
    uint32_t p;
    uint32_t stored_len;

    if (len < 5 || nfs_kv_le32(buf) != NFS4_RENAME_CKPT_MAGIC) {
        return 0;
    }

    p          = 4;
    stored_len = buf[p++];
    if (p + stored_len > len || stored_len != src_dir_fh_len ||
        memcmp(buf + p, src_dir_fh, src_dir_fh_len) != 0) {
        return 0;
    }
    p += stored_len;

    if (p >= len) {
        return 0;
    }
    stored_len = buf[p++];
    if (p + stored_len > len || stored_len != src_name_len ||
        memcmp(buf + p, src_name, src_name_len) != 0) {
        return 0;
    }
    p += stored_len;

    if (p >= len) {
        return 0;
    }
    stored_len = buf[p++];
    if (p + stored_len > len || stored_len != dst_dir_fh_len ||
        memcmp(buf + p, dst_dir_fh, dst_dir_fh_len) != 0) {
        return 0;
    }
    p += stored_len;

    if (p >= len) {
        return 0;
    }
    stored_len = buf[p++];
    if (p + stored_len > len || stored_len != dst_name_len ||
        memcmp(buf + p, dst_name, dst_name_len) != 0) {
        return 0;
    }

    return 1;
} /* nfs4_rename_ckpt_matches */

static void
chimera_nfs4_rename_complete(
    enum chimera_vfs_error    error_code,
    struct chimera_vfs_attrs *fromdir_pre_attr,
    struct chimera_vfs_attrs *fromdir_post_attr,
    struct chimera_vfs_attrs *todir_pre_attr,
    struct chimera_vfs_attrs *todir_post_attr,
    void                     *private_data)
{
    struct nfs_request *req = private_data;
    struct RENAME4res  *res = &req->res_compound.resarray[req->index].oprename;
    nfsstat4            status;

    if (error_code != CHIMERA_VFS_OK) {
        status      = chimera_nfs4_errno_to_nfsstat4(error_code);
        res->status = status;
        chimera_vfs_release(req->thread->vfs_thread, req->handle);
        chimera_nfs4_compound_complete(req, status);
        return;
    }

    res->status = NFS4_OK;

    chimera_nfs4_set_changeinfo(&res->resok4.source_cinfo, fromdir_pre_attr, fromdir_post_attr);
    chimera_nfs4_set_changeinfo(&res->resok4.target_cinfo, todir_pre_attr, todir_post_attr);

    chimera_vfs_release(req->thread->vfs_thread, req->handle);

    chimera_nfs4_compound_complete(req, res->status);
} /* chimera_nfs4_rename_complete */

/* chimera_vfs_get_key() result for this slot's rename checkpoint,
 * consulted before dispatching rename_at. A match answers NFS4_OK directly
 * (this exact rename already committed); a miss proceeds to rename_at_rc
 * with a freshly built checkpoint for this attempt. */
struct nfs4_rename_ckpt_ctx {
    struct nfs_request            *req;
    struct chimera_vfs_reply_ckpt   ckpt;
    uint8_t                         key[CHIMERA_KV_NFS_KEY_MAX];
    uint8_t                         value[NFS4_RENAME_CKPT_VALUE_MAX];
};

static void
nfs4_rename_ckpt_get_cb(
    enum chimera_vfs_error error_code,
    const void            *value,
    uint32_t                value_len,
    void                   *private_data)
{
    struct nfs4_rename_ckpt_ctx *cctx = private_data;
    struct nfs_request          *req  = cctx->req;
    struct RENAME4args          *args = &req->args_compound->argarray[req->index].oprename;

    if (error_code == CHIMERA_VFS_OK && value &&
        nfs4_rename_ckpt_matches(value, value_len,
                                 req->saved_fh, req->saved_fhlen,
                                 args->oldname.data, args->oldname.len,
                                 req->fh, req->fhlen,
                                 args->newname.data, args->newname.len)) {
        struct RENAME4res *res = &req->res_compound.resarray[req->index].oprename;

        res->status                     = NFS4_OK;
        res->resok4.source_cinfo.atomic = 0;
        res->resok4.source_cinfo.before = 0;
        res->resok4.source_cinfo.after  = 0;
        res->resok4.target_cinfo.atomic = 0;
        res->resok4.target_cinfo.before = 0;
        res->resok4.target_cinfo.after  = 0;
        chimera_vfs_release(req->thread->vfs_thread, req->handle);
        chimera_nfs4_compound_complete(req, NFS4_OK);
        return;
    }

    cctx->ckpt.key_len   = nfs_kv_rename_ckpt_key(cctx->key,
                                                  req->session->nfs4_session_id,
                                                  req->replay_slot_id);
    cctx->ckpt.key       = cctx->key;
    cctx->ckpt.value_len = nfs4_rename_ckpt_serialize(cctx->value,
                                                      sizeof(cctx->value),
                                                      req->saved_fh, req->saved_fhlen,
                                                      args->oldname.data, args->oldname.len,
                                                      req->fh, req->fhlen,
                                                      args->newname.data, args->newname.len);
    cctx->ckpt.value     = cctx->value;

    chimera_vfs_rename_at_rc(
        req->thread->vfs_thread,
        &req->cred,
        req->saved_fh,
        req->saved_fhlen,
        args->oldname.data,
        args->oldname.len,
        req->fh,
        req->fhlen,
        args->newname.data,
        args->newname.len,
        NULL,
        0,
        0,
        (CHIMERA_VFS_ATTR_CHANGE | CHIMERA_VFS_ATTR_CTIME),
        (CHIMERA_VFS_ATTR_CHANGE | CHIMERA_VFS_ATTR_CTIME),
        NULL,
        NULL,
        cctx->ckpt.value_len ? &cctx->ckpt : NULL,
        chimera_nfs4_rename_complete,
        req);
} /* nfs4_rename_ckpt_get_cb */

static void
chimera_nfs4_rename_do(struct nfs_request *req)
{
    struct RENAME4args *args = &req->args_compound->argarray[req->index].oprename;

    if (req->session &&
        chimera_vfs_can_persist_reply_ckpt(req->thread->vfs_thread, req->handle)) {
        struct nfs4_rename_ckpt_ctx *cctx =
            xdr_dbuf_alloc_space(sizeof(*cctx), req->encoding->dbuf);
        chimera_nfs_abort_if(cctx == NULL, "Failed to allocate space");
        uint32_t key_len;

        cctx->req = req;
        key_len   = nfs_kv_rename_ckpt_key(cctx->key,
                                           req->session->nfs4_session_id,
                                           req->replay_slot_id);
        chimera_vfs_get_key(req->thread->vfs_thread, cctx->key, key_len,
                            nfs4_rename_ckpt_get_cb, cctx);
        return;
    }

    chimera_vfs_rename_at(
        req->thread->vfs_thread,
        &req->cred,
        req->saved_fh,
        req->saved_fhlen,
        args->oldname.data,
        args->oldname.len,
        req->fh,
        req->fhlen,
        args->newname.data,
        args->newname.len,
        NULL,
        0,
        0,
        (CHIMERA_VFS_ATTR_CHANGE | CHIMERA_VFS_ATTR_CTIME),
        (CHIMERA_VFS_ATTR_CHANGE | CHIMERA_VFS_ATTR_CTIME),
        NULL,
        NULL,
        chimera_nfs4_rename_complete,
        req);
} /* chimera_nfs4_rename_do */

/* Recall a delegation found on `attr` (if any); returns true if a recall was
 * kicked and the caller should fail with NFS4ERR_DELAY. */
static bool
chimera_nfs4_rename_recall(
    struct nfs_request       *req,
    enum chimera_vfs_error    error_code,
    struct chimera_vfs_attrs *attr)
{
    if (error_code == CHIMERA_VFS_OK &&
        (attr->va_set_mask & CHIMERA_VFS_ATTR_FH)) {
        uint64_t fh_hash = XXH3_64bits(attr->va_fh, attr->va_fh_len) & INT64_MAX;

        return chimera_vfs_claim_break_caching(req->thread->vfs->vfs_state,
                                               attr->va_fh, attr->va_fh_len,
                                               fh_hash);
    }
    return false;
} /* chimera_nfs4_rename_recall */

static void
chimera_nfs4_rename_delay(struct nfs_request *req)
{
    struct RENAME4res *res = &req->res_compound.resarray[req->index].oprename;

    chimera_vfs_release(req->thread->vfs_thread, req->handle);
    res->status = NFS4ERR_DELAY;
    chimera_nfs4_compound_complete(req, NFS4ERR_DELAY);
} /* chimera_nfs4_rename_delay */

/* RFC 7530 §10.4.4: a RENAME must recall a delegation on the file being
 * renamed over (the target name), if one exists, before proceeding. */
static void
chimera_nfs4_rename_recall_target(
    enum chimera_vfs_error    error_code,
    struct chimera_vfs_attrs *attr,
    void                     *private_data)
{
    struct nfs_request *req = private_data;

    if (chimera_nfs4_rename_recall(req, error_code, attr)) {
        chimera_nfs4_rename_delay(req);
        return;
    }
    chimera_nfs4_rename_do(req);
} /* chimera_nfs4_rename_recall_target */

/* Recall a delegation on the rename source, then check the target. */
static void
chimera_nfs4_rename_recall_source(
    enum chimera_vfs_error    error_code,
    struct chimera_vfs_attrs *attr,
    void                     *private_data)
{
    struct nfs_request *req  = private_data;
    struct RENAME4args *args = &req->args_compound->argarray[req->index].oprename;

    if (chimera_nfs4_rename_recall(req, error_code, attr)) {
        chimera_nfs4_rename_delay(req);
        return;
    }

    chimera_vfs_lookup(req->thread->vfs_thread, &req->cred,
                       req->fh, req->fhlen,
                       args->newname.data, args->newname.len,
                       CHIMERA_VFS_ATTR_FH, 0,
                       chimera_nfs4_rename_recall_target, req);
} /* chimera_nfs4_rename_recall_source */

static void
chimera_nfs4_rename_open_callback(
    enum chimera_vfs_error          error_code,
    struct chimera_vfs_open_handle *handle,
    void                           *private_data)
{
    struct nfs_request               *req    = private_data;
    struct chimera_server_nfs_thread *thread = req->thread;
    struct RENAME4args               *args;
    struct RENAME4res                *res;

    args = &req->args_compound->argarray[req->index].oprename;
    res  = &req->res_compound.resarray[req->index].oprename;

    if (error_code != CHIMERA_VFS_OK) {
        res->status = NFS4ERR_IO;
        chimera_nfs4_compound_complete(req,
                                       chimera_nfs4_errno_to_nfsstat4(error_code));
        return;
    }

    req->handle = handle;

    /* When delegations are enabled, recall any delegation on the source file
     * and on a file being renamed over before performing the rename. */
    if (chimera_server_config_get_nfs4_delegations(thread->shared->config)) {
        chimera_vfs_lookup(thread->vfs_thread, &req->cred,
                           req->saved_fh, req->saved_fhlen,
                           args->oldname.data, args->oldname.len,
                           CHIMERA_VFS_ATTR_FH, 0,
                           chimera_nfs4_rename_recall_source, req);
        return;
    }

    chimera_nfs4_rename_do(req);
} /* chimera_nfs4_rename_open_callback */



void
chimera_nfs4_rename(
    struct chimera_server_nfs_thread *thread,
    struct nfs_request               *req,
    struct nfs_argop4                *argop,
    struct nfs_resop4                *resop)
{
    struct RENAME4args *args = &argop->oprename;
    struct RENAME4res  *res  = &resop->oprename;
    nfsstat4            status;

    if (req->fhlen == 0 || req->saved_fhlen == 0) {
        res->status = NFS4ERR_NOFILEHANDLE;
        chimera_nfs4_compound_complete(req, res->status);
        return;
    }

    status = chimera_nfs4_validate_name(&args->oldname);

    if (status == NFS4_OK) {
        status = chimera_nfs4_validate_name(&args->newname);
    }

    if (status != NFS4_OK) {
        res->status = status;
        chimera_nfs4_compound_complete(req, status);
        return;
    }

    chimera_vfs_open_fh(thread->vfs_thread, &req->cred,
                        req->fh,
                        req->fhlen,
                        CHIMERA_VFS_OPEN_INFERRED | CHIMERA_VFS_OPEN_PATH | CHIMERA_VFS_OPEN_DIRECTORY,
                        chimera_nfs4_rename_open_callback,
                        req);

} /* chimera_nfs4_create */