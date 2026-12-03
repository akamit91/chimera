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
 * LINK idempotency across a mid-COMPOUND crash (Task 6', generalizing
 * nfs4_proc_remove.c's REMOVE pattern to LINK).
 *
 * A crash between link_at's own commit and the COMPOUND's reply being sent
 * would otherwise lose all memory of the link having been made: a client's
 * retry re-runs link_at, which this time correctly fails NFS4ERR_EXIST (the
 * name now exists) -- but that is the WRONG exactly-once answer, since the
 * original (uncrashed) attempt would have replied NFS4_OK. Before
 * dispatching link_at, the session's slot (sessionid + slotid,
 * CHIMERA_KV_TYPE_NFS4_LINK_CKPT -- see nfs_kv_link_ckpt_key) durably
 * records the *intent* -- which source file, destination parent, and
 * destination name this slot's link_at is about to commit -- atomically
 * with that commit (chimera_vfs_link_at_rc's reply_ckpt).
 *
 * Before dispatching link_at, LINK checks this record first: a match (same
 * source fh + dest parent fh + dest name) means this exact link already
 * committed in a prior attempt that crashed before replying, so the reply
 * is NFS4_OK without re-running link_at at all -- like REMOVE's replay (and
 * unlike CREATE's), no live lookup is needed, because LINK4res carries no
 * information about the linked object, only the destination parent's
 * change_info4, which (as for CREATE/REMOVE's replay) is reported
 * non-atomic/zero (RFC 7530 2.2.6) in both the normal and replay paths
 * today. A miss (no record, or one for a different source/parent/name)
 * proceeds exactly as before, now also writing the new intent.
 */
#define NFS4_LINK_CKPT_MAGIC 0x314B4C4Cu /* "LLK1" */

/* Value: magic(4) + src_fh_len(1) + src_fh + dir_fh_len(1) + dir_fh +
 * name_len(1) + name. One more fh than CREATE/REMOVE's checkpoint value
 * (LINK's intent names both the existing source object and the destination
 * parent), so sized for two fhs plus a name. */
#define NFS4_LINK_CKPT_VALUE_MAX \
        (4 + 1 + (CHIMERA_VFS_FH_SIZE + 16) + 1 + (CHIMERA_VFS_FH_SIZE + 16) + \
         1 + (CHIMERA_VFS_NAME_MAX - 1))

static uint32_t
nfs4_link_ckpt_serialize(
    uint8_t    *buf,
    uint32_t    buf_size,
    const void *src_fh,
    uint32_t    src_fh_len,
    const void *dir_fh,
    uint32_t    dir_fh_len,
    const void *name,
    uint32_t    name_len)
{
    uint32_t p = 0;

    if (src_fh_len > 255 || dir_fh_len > 255 || name_len > 255 ||
        buf_size < 4 + 1 + src_fh_len + 1 + dir_fh_len + 1 + name_len) {
        return 0;
    }

    nfs_kv_put_le32(buf, &p, NFS4_LINK_CKPT_MAGIC);
    buf[p++] = (uint8_t) src_fh_len;
    memcpy(buf + p, src_fh, src_fh_len);
    p += src_fh_len;
    buf[p++] = (uint8_t) dir_fh_len;
    memcpy(buf + p, dir_fh, dir_fh_len);
    p += dir_fh_len;
    buf[p++] = (uint8_t) name_len;
    memcpy(buf + p, name, name_len);
    p += name_len;
    return p;
} /* nfs4_link_ckpt_serialize */

/* True if the stored checkpoint names the same (source fh, dest parent fh,
 * dest name) this LINK is about to act on -- i.e. this is a retry of the
 * request that wrote it, not an unrelated earlier use of the same slot. */
static int
nfs4_link_ckpt_matches(
    const uint8_t *buf,
    uint32_t       len,
    const void    *src_fh,
    uint32_t       src_fh_len,
    const void    *dir_fh,
    uint32_t       dir_fh_len,
    const void    *name,
    uint32_t       name_len)
{
    uint32_t p;
    uint32_t stored_len;

    if (len < 5 || nfs_kv_le32(buf) != NFS4_LINK_CKPT_MAGIC) {
        return 0;
    }

    p          = 4;
    stored_len = buf[p++];
    if (p + stored_len > len || stored_len != src_fh_len ||
        memcmp(buf + p, src_fh, src_fh_len) != 0) {
        return 0;
    }
    p += stored_len;

    if (p >= len) {
        return 0;
    }
    stored_len = buf[p++];
    if (p + stored_len > len || stored_len != dir_fh_len ||
        memcmp(buf + p, dir_fh, dir_fh_len) != 0) {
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
} /* nfs4_link_ckpt_matches */

static void
chimera_nfs4_link_complete(
    enum chimera_vfs_error    error_code,
    struct chimera_vfs_attrs *r_attr,
    struct chimera_vfs_attrs *r_dir_pre_attr,
    struct chimera_vfs_attrs *r_dir_post_attr,
    void                     *private_data)
{
    struct nfs_request *req = private_data;
    struct LINK4res    *res = &req->res_compound.resarray[req->index].oplink;
    nfsstat4            status;

    if (error_code != CHIMERA_VFS_OK) {
        status      = chimera_nfs4_errno_to_nfsstat4(error_code);
        res->status = status;
        chimera_vfs_release(req->thread->vfs_thread, req->handle);
        chimera_nfs4_compound_complete(req, status);
        return;
    }

    res->status = NFS4_OK;

    chimera_nfs4_set_changeinfo(&res->resok4.cinfo, r_dir_pre_attr, r_dir_post_attr);

    chimera_vfs_release(req->thread->vfs_thread, req->handle);

    chimera_nfs4_compound_complete(req, NFS4_OK);
} /* chimera_nfs4_link_complete */

/* chimera_vfs_get_key() result for this slot's link checkpoint, consulted
 * before dispatching link_at. A match answers NFS4_OK directly (this exact
 * link already committed); a miss proceeds to link_at_rc with a freshly
 * built checkpoint for this attempt. */
struct nfs4_link_ckpt_ctx {
    struct nfs_request            *req;
    struct chimera_vfs_reply_ckpt   ckpt;
    uint8_t                         key[CHIMERA_KV_NFS_KEY_MAX];
    uint8_t                         value[NFS4_LINK_CKPT_VALUE_MAX];
};

static void
nfs4_link_ckpt_get_cb(
    enum chimera_vfs_error error_code,
    const void            *value,
    uint32_t                value_len,
    void                   *private_data)
{
    struct nfs4_link_ckpt_ctx *cctx = private_data;
    struct nfs_request        *req  = cctx->req;
    struct LINK4args          *args = &req->args_compound->argarray[req->index].oplink;

    if (error_code == CHIMERA_VFS_OK && value &&
        nfs4_link_ckpt_matches(value, value_len,
                               req->saved_fh, req->saved_fhlen,
                               req->fh, req->fhlen,
                               args->newname.data, args->newname.len)) {
        struct LINK4res *res = &req->res_compound.resarray[req->index].oplink;

        res->status              = NFS4_OK;
        res->resok4.cinfo.atomic = 0;
        res->resok4.cinfo.before = 0;
        res->resok4.cinfo.after  = 0;
        chimera_vfs_release(req->thread->vfs_thread, req->handle);
        chimera_nfs4_compound_complete(req, NFS4_OK);
        return;
    }

    cctx->ckpt.key_len   = nfs_kv_link_ckpt_key(cctx->key,
                                                req->session->nfs4_session_id,
                                                req->replay_slot_id);
    cctx->ckpt.key       = cctx->key;
    cctx->ckpt.value_len = nfs4_link_ckpt_serialize(cctx->value,
                                                    sizeof(cctx->value),
                                                    req->saved_fh, req->saved_fhlen,
                                                    req->fh, req->fhlen,
                                                    args->newname.data,
                                                    args->newname.len);
    cctx->ckpt.value     = cctx->value;

    chimera_vfs_link_at_rc(
        req->thread->vfs_thread,
        &req->cred,
        req->saved_fh,
        req->saved_fhlen,
        req->fh,
        req->fhlen,
        args->newname.data,
        args->newname.len,
        0,
        0,
        (CHIMERA_VFS_ATTR_CHANGE | CHIMERA_VFS_ATTR_CTIME),
        (CHIMERA_VFS_ATTR_CHANGE | CHIMERA_VFS_ATTR_CTIME),
        NULL,
        NULL,
        cctx->ckpt.value_len ? &cctx->ckpt : NULL,
        chimera_nfs4_link_complete,
        req);
} /* nfs4_link_ckpt_get_cb */

static void
chimera_nfs4_link_open_callback(
    enum chimera_vfs_error          error_code,
    struct chimera_vfs_open_handle *handle,
    void                           *private_data)
{
    struct nfs_request               *req    = private_data;
    struct chimera_server_nfs_thread *thread = req->thread;
    struct LINK4args                 *args;
    struct LINK4res                  *res;

    args = &req->args_compound->argarray[req->index].oplink;
    res  = &req->res_compound.resarray[req->index].oplink;

    if (error_code != CHIMERA_VFS_OK) {
        res->status = NFS4ERR_IO;
        chimera_nfs4_compound_complete(req,
                                       chimera_nfs4_errno_to_nfsstat4(error_code));
        return;
    }

    req->handle = handle;

    if (req->session &&
        chimera_vfs_can_persist_reply_ckpt(thread->vfs_thread, handle)) {
        struct nfs4_link_ckpt_ctx *cctx =
            xdr_dbuf_alloc_space(sizeof(*cctx), req->encoding->dbuf);
        chimera_nfs_abort_if(cctx == NULL, "Failed to allocate space");
        uint32_t key_len;

        cctx->req = req;
        key_len   = nfs_kv_link_ckpt_key(cctx->key,
                                         req->session->nfs4_session_id,
                                         req->replay_slot_id);
        chimera_vfs_get_key(thread->vfs_thread, cctx->key, key_len,
                            nfs4_link_ckpt_get_cb, cctx);
        return;
    }

    chimera_vfs_link_at(
        thread->vfs_thread,
        &req->cred,
        req->saved_fh,
        req->saved_fhlen,
        req->fh,
        req->fhlen,
        args->newname.data,
        args->newname.len,
        0,
        0,
        (CHIMERA_VFS_ATTR_CHANGE | CHIMERA_VFS_ATTR_CTIME),
        (CHIMERA_VFS_ATTR_CHANGE | CHIMERA_VFS_ATTR_CTIME),
        NULL,
        NULL,
        chimera_nfs4_link_complete,
        req);

} /* chimera_nfs4_link_open_callback */


void
chimera_nfs4_link(
    struct chimera_server_nfs_thread *thread,
    struct nfs_request               *req,
    struct nfs_argop4                *argop,
    struct nfs_resop4                *resop)
{
    struct LINK4args *args = &argop->oplink;
    struct LINK4res  *res  = &resop->oplink;

    if (req->fhlen == 0 || req->saved_fhlen == 0) {
        res->status = NFS4ERR_NOFILEHANDLE;
        chimera_nfs4_compound_complete(req, res->status);
        return;
    }

    res->status = chimera_nfs4_validate_name(&args->newname);

    if (res->status != NFS4_OK) {
        chimera_nfs4_compound_complete(req, res->status);
        return;
    }

    /* RFC 8881 §18.9.4 (hard link to a delegated file must recall the
     * delegation) is now enforced centrally by chimera_vfs_link_at(), which
     * recalls any caching lease on the SAVEFH source before linking. */
    chimera_vfs_open_fh(thread->vfs_thread,
                        &req->cred,
                        req->fh,
                        req->fhlen,
                        CHIMERA_VFS_OPEN_INFERRED | CHIMERA_VFS_OPEN_PATH | CHIMERA_VFS_OPEN_DIRECTORY,
                        chimera_nfs4_link_open_callback,
                        req);

} /* chimera_nfs4_create */