// SPDX-FileCopyrightText: 2025-2026 Chimera-NAS Project Contributors
//
// SPDX-License-Identifier: LGPL-2.1-only

#include <fcntl.h>

#include "nfs4_procs.h"
#include "nfs4_attr.h"
#include "vfs/vfs_procs.h"
#include "vfs/vfs_release.h"
#include "nfs4_status.h"
#include "nfs_kv_keys.h"

/*
 * CREATE idempotency across a mid-COMPOUND crash (Task 6' Step 4b/4e: NF4DIR
 * via mkdir_at, and NF4BLK/NF4CHR/NF4SOCK/NF4FIFO via mknod_at -- both are
 * the CREATE op's own object-type switch, not a separate NFS procedure, so
 * one checkpoint record/helper set covers both; the recorded intent is just
 * (parent fh, name), independent of which VFS call produced it).
 *
 * A crash between mkdir_at's own commit and the COMPOUND's reply being sent
 * would otherwise lose all memory of the directory having been created: a
 * client's retry re-runs mkdir_at and gets NFS4ERR_EXIST. To close that gap
 * without threading a full per-op reply-buffer mechanism yet, the session's
 * slot (sessionid + slotid, CHIMERA_KV_TYPE_NFS4_CREATE_CKPT -- see
 * nfs_kv_create_ckpt_key) durably records the *intent* -- which parent and
 * name this slot's mkdir_at is about to commit -- atomically with that
 * commit (chimera_vfs_mkdir_at_rc's reply_ckpt). The intent is knowable
 * before the op runs, unlike its result, so it fits the write-only
 * reply_ckpt contract directly: no backend needs to hand anything back
 * after the fact.
 *
 * Before dispatching mkdir_at, CREATE checks this record first: a match
 * (same parent fh + name) means this exact create already committed in a
 * prior attempt that crashed before replying, so the result is resolved by
 * a live LOOKUP instead of re-running mkdir_at. A miss (no record, or one
 * for a different parent/name -- i.e. this slot's previous, unrelated use)
 * proceeds exactly as before, now also writing the new intent.
 *
 * The replay path's change_info4 for the parent directory is intentionally
 * reported non-atomic/zero (RFC 7530 2.2.6): the live lookup has no
 * pre-op snapshot of the directory to compare against, which
 * chimera_nfs4_set_changeinfo already treats as a valid, safe fallback.
 */
#define NFS4_CREATE_CKPT_MAGIC 0x314B4344u /* "DCK1" */

/* Value: magic(4) + parent_fh_len(1) + parent_fh + name_len(1) + name. Sized
 * for the largest possible fh (CHIMERA_VFS_FH_SIZE+16, see va_fh) and name
 * (CHIMERA_VFS_NAME_MAX - 1, mkdir_at's own namelen limit). */
#define NFS4_CREATE_CKPT_VALUE_MAX \
        (4 + 1 + (CHIMERA_VFS_FH_SIZE + 16) + 1 + (CHIMERA_VFS_NAME_MAX - 1))

static uint32_t
nfs4_create_ckpt_serialize(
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

    nfs_kv_put_le32(buf, &p, NFS4_CREATE_CKPT_MAGIC);
    buf[p++] = (uint8_t) parent_fh_len;
    memcpy(buf + p, parent_fh, parent_fh_len);
    p += parent_fh_len;
    buf[p++] = (uint8_t) name_len;
    memcpy(buf + p, name, name_len);
    p += name_len;
    return p;
} /* nfs4_create_ckpt_serialize */

/* True if the stored checkpoint names the same (parent fh, name) this CREATE
 * is about to act on -- i.e. this is a retry of the request that wrote it,
 * not an unrelated earlier use of the same slot. */
static int
nfs4_create_ckpt_matches(
    const uint8_t *buf,
    uint32_t       len,
    const void    *parent_fh,
    uint32_t       parent_fh_len,
    const void    *name,
    uint32_t       name_len)
{
    uint32_t p;
    uint32_t stored_len;

    if (len < 5 || nfs_kv_le32(buf) != NFS4_CREATE_CKPT_MAGIC) {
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
} /* nfs4_create_ckpt_matches */

static void
chimera_nfs4_create_complete(
    enum chimera_vfs_error    error_code,
    struct chimera_vfs_attrs *set_attr,
    struct chimera_vfs_attrs *attr,
    struct chimera_vfs_attrs *dir_pre_attr,
    struct chimera_vfs_attrs *dir_post_attr,
    void                     *private_data)
{
    struct nfs_request *req  = private_data;
    struct CREATE4args *args = &req->args_compound->argarray[req->index].opcreate;
    struct CREATE4res  *res  = &req->res_compound.resarray[req->index].opcreate;

    if (error_code != CHIMERA_VFS_OK) {
        chimera_nfs4_compound_complete(req,
                                       chimera_nfs4_errno_to_nfsstat4(error_code));
        chimera_vfs_release(req->thread->vfs_thread, req->handle);
        return;
    }

    res->status = NFS4_OK;

    res->resok4.attrset = xdr_dbuf_alloc_space(4 * sizeof(uint32_t), req->encoding->dbuf);
    chimera_nfs_abort_if(res->resok4.attrset == NULL, "Failed to allocate space");
    res->resok4.num_attrset = chimera_nfs4_mask2attr(set_attr,
                                                     args->createattrs.num_attrmask,
                                                     args->createattrs.attrmask,
                                                     res->resok4.attrset);

    if (!(attr->va_set_mask & CHIMERA_VFS_ATTR_FH)) {
        res->status = NFS4ERR_SERVERFAULT;
        chimera_vfs_release(req->thread->vfs_thread, req->handle);
        chimera_nfs4_compound_complete(req, NFS4ERR_SERVERFAULT);
        return;
    }

    memcpy(req->fh, attr->va_fh, attr->va_fh_len);
    req->fhlen = attr->va_fh_len;

    chimera_nfs4_set_changeinfo(&res->resok4.cinfo, dir_pre_attr, dir_post_attr);

    chimera_vfs_release(req->thread->vfs_thread, req->handle);

    chimera_nfs4_compound_complete(req, NFS4_OK);
} /* chimera_nfs4_create_complete */

struct nfs4_create_ckpt_ctx {
    struct nfs_request             *req;
    struct chimera_vfs_attrs       *attr;
    struct chimera_vfs_reply_ckpt   ckpt;
    /* NF4DIR dispatches mkdir_at_rc on a miss; NF4BLK/NF4CHR/NF4SOCK/NF4FIFO
     * dispatch mknod_at_rc instead -- same intent record, same replay
     * lookup, different VFS entry point for the first-attempt path. */
    int                              is_mknod;
    uint8_t                          key[CHIMERA_KV_CREATE_CKPT_KEY_LEN];
    uint8_t                          value[NFS4_CREATE_CKPT_VALUE_MAX];
};

/* This CREATE's (parent fh, name) matched a checkpoint already committed by
 * this session's slot: the mkdir ran and committed in a prior attempt that
 * crashed before replying. Resolve the result with a live lookup instead of
 * re-running mkdir_at, which would now fail NFS4ERR_EXIST. */
static void
chimera_nfs4_create_replay_lookup_complete(
    enum chimera_vfs_error    error_code,
    struct chimera_vfs_attrs *attr,
    struct chimera_vfs_attrs *dir_attr,
    void                     *private_data)
{
    (void) dir_attr;
    struct nfs4_create_ckpt_ctx *cctx = private_data;
    struct nfs_request          *req  = cctx->req;
    struct CREATE4args          *args = &req->args_compound->argarray[req->index].opcreate;
    struct CREATE4res           *res  = &req->res_compound.resarray[req->index].opcreate;
    struct chimera_vfs_attrs     no_dir_attr;

    if (error_code != CHIMERA_VFS_OK) {
        /* The checkpoint said this name exists under this parent but the
         * lookup disagrees (e.g. removed since) -- do not fabricate a
         * result; surface whatever the lookup found. */
        chimera_nfs4_compound_complete(req,
                                       chimera_nfs4_errno_to_nfsstat4(error_code));
        chimera_vfs_release(req->thread->vfs_thread, req->handle);
        return;
    }

    res->status = NFS4_OK;

    res->resok4.attrset = xdr_dbuf_alloc_space(4 * sizeof(uint32_t), req->encoding->dbuf);
    chimera_nfs_abort_if(res->resok4.attrset == NULL, "Failed to allocate space");
    res->resok4.num_attrset = chimera_nfs4_mask2attr(cctx->attr,
                                                     args->createattrs.num_attrmask,
                                                     args->createattrs.attrmask,
                                                     res->resok4.attrset);

    if (!(attr->va_set_mask & CHIMERA_VFS_ATTR_FH)) {
        res->status = NFS4ERR_SERVERFAULT;
        chimera_vfs_release(req->thread->vfs_thread, req->handle);
        chimera_nfs4_compound_complete(req, NFS4ERR_SERVERFAULT);
        return;
    }

    memcpy(req->fh, attr->va_fh, attr->va_fh_len);
    req->fhlen = attr->va_fh_len;

    /* No pre-op directory snapshot to compare against on this path --
     * chimera_nfs4_set_changeinfo's documented, safe fallback for a missing
     * side is a non-atomic, zero change_info4 (RFC 7530 2.2.6). */
    memset(&no_dir_attr, 0, sizeof(no_dir_attr));
    chimera_nfs4_set_changeinfo(&res->resok4.cinfo, &no_dir_attr, &no_dir_attr);

    chimera_vfs_release(req->thread->vfs_thread, req->handle);

    chimera_nfs4_compound_complete(req, NFS4_OK);
} /* chimera_nfs4_create_replay_lookup_complete */

static void
chimera_nfs4_create_symlink_complete(
    enum chimera_vfs_error    error_code,
    struct chimera_vfs_attrs *attr,
    struct chimera_vfs_attrs *dir_pre_attr,
    struct chimera_vfs_attrs *dir_post_attr,
    void                     *private_data)
{
    struct nfs_request *req  = private_data;
    struct CREATE4args *args = &req->args_compound->argarray[req->index].opcreate;
    struct CREATE4res  *res  = &req->res_compound.resarray[req->index].opcreate;

    if (error_code != CHIMERA_VFS_OK) {
        chimera_nfs4_compound_complete(req,
                                       chimera_nfs4_errno_to_nfsstat4(error_code));
        chimera_vfs_release(req->thread->vfs_thread, req->handle);
        return;
    }

    res->status = NFS4_OK;

    res->resok4.attrset = xdr_dbuf_alloc_space(4 * sizeof(uint32_t), req->encoding->dbuf);
    chimera_nfs_abort_if(res->resok4.attrset == NULL, "Failed to allocate space");
    res->resok4.num_attrset = chimera_nfs4_mask2attr(attr,
                                                     args->createattrs.num_attrmask,
                                                     args->createattrs.attrmask,
                                                     res->resok4.attrset);

    if (!(attr->va_set_mask & CHIMERA_VFS_ATTR_FH)) {
        res->status = NFS4ERR_SERVERFAULT;
        chimera_vfs_release(req->thread->vfs_thread, req->handle);
        chimera_nfs4_compound_complete(req, NFS4ERR_SERVERFAULT);
        return;
    }

    memcpy(req->fh, attr->va_fh, attr->va_fh_len);
    req->fhlen = attr->va_fh_len;

    chimera_nfs4_set_changeinfo(&res->resok4.cinfo, dir_pre_attr, dir_post_attr);

    chimera_vfs_release(req->thread->vfs_thread, req->handle);

    chimera_nfs4_compound_complete(req, NFS4_OK);
} /* chimera_nfs4_create_symlink_complete */

/* chimera_vfs_get_key() result for this slot's create checkpoint, consulted
 * before dispatching mkdir_at (NF4DIR) or mknod_at (NF4BLK/NF4CHR/NF4SOCK/
 * NF4FIFO). A match resolves the result from a live lookup (this exact
 * create already committed); a miss proceeds to mkdir_at_rc/mknod_at_rc
 * (per cctx->is_mknod) with a freshly built checkpoint for this attempt. */
static void
chimera_nfs4_create_ckpt_get_cb(
    enum chimera_vfs_error error_code,
    const void            *value,
    uint32_t                value_len,
    void                   *private_data)
{
    struct nfs4_create_ckpt_ctx *cctx = private_data;
    struct nfs_request          *req  = cctx->req;
    struct CREATE4args          *args = &req->args_compound->argarray[req->index].opcreate;

    if (error_code == CHIMERA_VFS_OK && value &&
        nfs4_create_ckpt_matches(value, value_len,
                                 req->handle->fh, req->handle->fh_len,
                                 args->objname.data, args->objname.len)) {
        chimera_vfs_lookup_at(req->thread->vfs_thread, &req->cred, req->handle,
                              args->objname.data, args->objname.len,
                              CHIMERA_VFS_ATTR_FH, 0,
                              chimera_nfs4_create_replay_lookup_complete, cctx);
        return;
    }
    cctx->ckpt.key_len   = nfs_kv_create_ckpt_key(cctx->key,
                                                  req->session->nfs4_session_id,
                                                  req->replay_slot_id);
    cctx->ckpt.key       = cctx->key;
    cctx->ckpt.value_len = nfs4_create_ckpt_serialize(cctx->value,
                                                      sizeof(cctx->value),
                                                      req->handle->fh,
                                                      req->handle->fh_len,
                                                      args->objname.data,
                                                      args->objname.len);
    cctx->ckpt.value     = cctx->value;

    if (cctx->is_mknod) {
        chimera_vfs_mknod_at_rc(req->thread->vfs_thread, &req->cred, req->handle,
                               args->objname.data, args->objname.len, cctx->attr,
                               CHIMERA_VFS_ATTR_FH,
                               (CHIMERA_VFS_ATTR_CHANGE | CHIMERA_VFS_ATTR_CTIME),
                               (CHIMERA_VFS_ATTR_CHANGE | CHIMERA_VFS_ATTR_CTIME),
                               cctx->ckpt.value_len ? &cctx->ckpt : NULL,
                               chimera_nfs4_create_complete, req);
    } else {
        chimera_vfs_mkdir_at_rc(req->thread->vfs_thread, &req->cred, req->handle,
                               args->objname.data, args->objname.len, cctx->attr,
                               CHIMERA_VFS_ATTR_FH,
                               (CHIMERA_VFS_ATTR_CHANGE | CHIMERA_VFS_ATTR_CTIME),
                               (CHIMERA_VFS_ATTR_CHANGE | CHIMERA_VFS_ATTR_CTIME),
                               cctx->ckpt.value_len ? &cctx->ckpt : NULL,
                               chimera_nfs4_create_complete, req);
    }
} /* chimera_nfs4_create_ckpt_get_cb */

static void
chimera_nfs4_create_open_callback(
    enum chimera_vfs_error          error_code,
    struct chimera_vfs_open_handle *handle,
    void                           *private_data)
{
    struct nfs_request               *req    = private_data;
    struct chimera_server_nfs_thread *thread = req->thread;
    struct CREATE4args               *args;
    struct chimera_vfs_attrs         *attr;

    args = &req->args_compound->argarray[req->index].opcreate;

    attr = xdr_dbuf_alloc_space(sizeof(*attr), req->encoding->dbuf);
    chimera_nfs_abort_if(attr == NULL, "Failed to allocate space");

    struct chimera_acl               *acl_buf      = NULL;
    unsigned                          acl_buf_aces = 0;
    if (args->createattrs.num_attrmask >= 1 &&
        (args->createattrs.attrmask[0] & (1 << FATTR4_ACL))) {
        acl_buf = xdr_dbuf_alloc_space(chimera_acl_size(CHIMERA_ACL_MAX_ACES),
                                       req->encoding->dbuf);
        acl_buf_aces = acl_buf ? CHIMERA_ACL_MAX_ACES : 0;
    }

    nfsstat4                          rc;

    rc = chimera_nfs4_unmarshall_attrs(attr,
                                       args->createattrs.num_attrmask,
                                       args->createattrs.attrmask,
                                       args->createattrs.attr_vals.data,
                                       args->createattrs.attr_vals.len,
                                       acl_buf,
                                       acl_buf_aces);

    if (error_code == CHIMERA_VFS_OK) {

        if (rc != NFS4_OK) {
            struct CREATE4res *res = &req->res_compound.resarray[req->index].opcreate;
            res->status = rc;
            chimera_nfs4_compound_complete(req, rc);
            chimera_vfs_release(thread->vfs_thread, handle);
            return;
        }

        switch (args->objtype.type) {
            case NF4DIR:
                req->handle = handle;
                if (req->session &&
                    chimera_vfs_can_persist_reply_ckpt(thread->vfs_thread, handle)) {
                    struct nfs4_create_ckpt_ctx *cctx =
                        xdr_dbuf_alloc_space(sizeof(*cctx), req->encoding->dbuf);
                    chimera_nfs_abort_if(cctx == NULL, "Failed to allocate space");
                    uint32_t key_len;

                    cctx->req      = req;
                    cctx->attr     = attr;
                    cctx->is_mknod = 0;
                    key_len        = nfs_kv_create_ckpt_key(cctx->key,
                                                        req->session->nfs4_session_id,
                                                        req->replay_slot_id);
                    chimera_vfs_get_key(thread->vfs_thread, cctx->key, key_len,
                                        chimera_nfs4_create_ckpt_get_cb, cctx);
                } else {
                    chimera_vfs_mkdir_at(thread->vfs_thread, &req->cred,
                                         handle,
                                         args->objname.data,
                                         args->objname.len,
                                         attr,
                                         CHIMERA_VFS_ATTR_FH,
                                         (CHIMERA_VFS_ATTR_CHANGE | CHIMERA_VFS_ATTR_CTIME),
                                         (CHIMERA_VFS_ATTR_CHANGE | CHIMERA_VFS_ATTR_CTIME),
                                         chimera_nfs4_create_complete,
                                         req);
                }
                break;
            case NF4BLK:
            case NF4CHR:
            case NF4SOCK:
            case NF4FIFO:
                req->handle        = handle;
                attr->va_set_mask |= CHIMERA_VFS_ATTR_MODE | CHIMERA_VFS_ATTR_RDEV;
                switch (args->objtype.type) {
                    case NF4BLK:
                        attr->va_mode = (attr->va_mode & ~S_IFMT) | S_IFBLK;
                        attr->va_rdev = ((uint64_t) args->objtype.devdata.specdata1 << 32) |
                            (uint64_t) args->objtype.devdata.specdata2;
                        break;
                    case NF4CHR:
                        attr->va_mode = (attr->va_mode & ~S_IFMT) | S_IFCHR;
                        attr->va_rdev = ((uint64_t) args->objtype.devdata.specdata1 << 32) |
                            (uint64_t) args->objtype.devdata.specdata2;
                        break;
                    case NF4SOCK:
                        attr->va_mode = (attr->va_mode & ~S_IFMT) | S_IFSOCK;
                        attr->va_rdev = 0;
                        break;
                    default: /* NF4FIFO */
                        attr->va_mode = (attr->va_mode & ~S_IFMT) | S_IFIFO;
                        attr->va_rdev = 0;
                        break;
                } /* switch */
                req->handle = handle;
                if (req->session &&
                    chimera_vfs_can_persist_reply_ckpt(thread->vfs_thread, handle)) {
                    struct nfs4_create_ckpt_ctx *cctx =
                        xdr_dbuf_alloc_space(sizeof(*cctx), req->encoding->dbuf);
                    chimera_nfs_abort_if(cctx == NULL, "Failed to allocate space");
                    uint32_t key_len;

                    cctx->req      = req;
                    cctx->attr     = attr;
                    cctx->is_mknod = 1;
                    key_len        = nfs_kv_create_ckpt_key(cctx->key,
                                                            req->session->nfs4_session_id,
                                                            req->replay_slot_id);
                    chimera_vfs_get_key(thread->vfs_thread, cctx->key, key_len,
                                        chimera_nfs4_create_ckpt_get_cb, cctx);
                } else {
                    chimera_vfs_mknod_at(thread->vfs_thread, &req->cred,
                                         handle,
                                         args->objname.data,
                                         args->objname.len,
                                         attr,
                                         CHIMERA_VFS_ATTR_FH,
                                         (CHIMERA_VFS_ATTR_CHANGE | CHIMERA_VFS_ATTR_CTIME),
                                         (CHIMERA_VFS_ATTR_CHANGE | CHIMERA_VFS_ATTR_CTIME),
                                         chimera_nfs4_create_complete,
                                         req);
                }
                break;
            case NF4ATTRDIR:
            case NF4NAMEDATTR:
                chimera_nfs4_compound_complete(req, NFS4ERR_NOTSUPP);
                chimera_vfs_release(thread->vfs_thread, handle);
                return;
            case NF4LNK:
                if (args->objtype.linkdata.len == 0) {
                    struct CREATE4res *res = &req->res_compound.resarray[req->index].opcreate;
                    res->status = NFS4ERR_INVAL;
                    chimera_nfs4_compound_complete(req, NFS4ERR_INVAL);
                    chimera_vfs_release(thread->vfs_thread, handle);
                    return;
                }
                req->handle = handle;

                chimera_vfs_symlink_at(
                    thread->vfs_thread,
                    &req->cred,
                    handle,
                    args->objname.data,
                    args->objname.len,
                    args->objtype.linkdata.data,
                    args->objtype.linkdata.len,
                    attr,
                    CHIMERA_VFS_ATTR_FH,
                    (CHIMERA_VFS_ATTR_CHANGE | CHIMERA_VFS_ATTR_CTIME),
                    (CHIMERA_VFS_ATTR_CHANGE | CHIMERA_VFS_ATTR_CTIME),
                    chimera_nfs4_create_symlink_complete,
                    req);
                break;
            default:
                chimera_nfs4_compound_complete(req,
                                               NFS4ERR_BADTYPE);
                chimera_vfs_release(thread->vfs_thread, handle);
                return;
        } /* switch */
    } else {
        chimera_nfs4_compound_complete(req,
                                       chimera_nfs4_errno_to_nfsstat4(error_code));
    }
} /* chimera_nfs4_create_open_callback */


void
chimera_nfs4_create(
    struct chimera_server_nfs_thread *thread,
    struct nfs_request               *req,
    struct nfs_argop4                *argop,
    struct nfs_resop4                *resop)
{
    struct CREATE4args *args = &argop->opcreate;
    struct CREATE4res  *res  = &resop->opcreate;

    if (req->fhlen == 0) {
        res->status = NFS4ERR_NOFILEHANDLE;
        chimera_nfs4_compound_complete(req, res->status);
        return;
    }

    res->status = chimera_nfs4_validate_name(&args->objname);

    if (res->status != NFS4_OK) {
        chimera_nfs4_compound_complete(req, res->status);
        return;
    }

    res->status = chimera_nfs4_validate_createattrs(args->createattrs.num_attrmask,
                                                    args->createattrs.attrmask);

    if (res->status != NFS4_OK) {
        chimera_nfs4_compound_complete(req, res->status);
        return;
    }

    chimera_vfs_open_fh(thread->vfs_thread, &req->cred,
                        req->fh,
                        req->fhlen,
                        CHIMERA_VFS_OPEN_INFERRED | CHIMERA_VFS_OPEN_PATH | CHIMERA_VFS_OPEN_DIRECTORY,
                        chimera_nfs4_create_open_callback,
                        req);

} /* chimera_nfs4_create */
