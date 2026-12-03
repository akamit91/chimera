#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Chimera-NAS Project Contributors
#
# SPDX-License-Identifier: Unlicense
"""
Three-phase NFSv4.1 client for the mid-COMPOUND crash/retry test, LINK
variant (Task 6', generalizing nfs4_compound_remove_crash_client.py's REMOVE
pattern to LINK). Driven by scripts/nfs4_compound_crash_test_wrapper.sh's
--with-setup mode, with --crash-op-index=4 (LINK's COMPOUND needs a
SAVEFH/PUTFH dance that pushes the op under test one index later than
CREATE/REMOVE/mknod's shared index 3 -- see that flag's definition in the
wrapper).

Phase "setup" (run against boot 0, no crash armed): establishes a
persistent-flagged NFSv4.1 session, creates the source object LINK will act
on (a FIFO, so no devdata/linkdata to construct) and captures its raw file
handle bytes, looks up the export root and captures its raw file handle
bytes too, claims the session slot the crash-armed LINK will use (without
sending it yet), and writes all of that plus the link's destination name to
a state file.

Phase "attempt" (run against boot 1, crash armed): reconnects on a fresh
connection, BIND_CONN_TO_SESSION onto the saved sessionid, then sends the
LINK COMPOUND -- [SEQUENCE(cache_this=True), PUTFH(source), SAVEFH,
PUTFH(dest dir), LINK(newname)] -- using the raw file handle bytes captured
in setup (PUTFH, not PUTROOTFH+LOOKUP, so no extra ops are spent re-deriving
handles already known) and expects the server to crash immediately after
LINK commits, before any reply is sent. That slot's seqid is therefore
never advanced, so it still names the same, not-yet-replied request.

Phase "retry" (run against boot 2, same persistent KV store): reconnects
again, BIND_CONN_TO_SESSION, then resends the *identical* LINK COMPOUND
(same slot, same seqid, same ops) that boot 1 never got to answer. Asserts:

  * the retried COMPOUND succeeds end to end (NFS4_OK), and LINK does NOT
    fail NFS4ERR_EXIST -- i.e. the server's retry answers with the exact
    reply the original (uncrashed) LINK would have produced, not the
    "it's already there" answer a blind re-run would see;
  * a fresh, separate COMPOUND confirms exactly one link of that name exists
    under the export (the link took effect exactly once, not zero or
    twice).

Needs pynfs (nfs4.1 tree) and root (AUTH_SYS uid 0 against a root-owned
export root).
"""
import argparse
import json
import os
import sys
import time

_PYNFS = os.environ.get("PYNFS_DIR", "/opt/pynfs")
sys.path.insert(0, os.path.join(_PYNFS, "nfs4.1"))
sys.path.insert(1, _PYNFS)

import nfs4client  # noqa: E402
import nfs4lib  # noqa: E402
import nfs_ops  # noqa: E402
import rpc  # noqa: E402
from xdrdef.nfs4_const import (  # noqa: E402
    NFS4_OK, NFS4ERR_EXIST, NFS4ERR_DELAY, NFS4ERR_RETRY_UNCACHED_REP,
    NF4FIFO, FATTR4_MODE, CREATE_SESSION4_FLAG_PERSIST, CDFC4_FORE)
from xdrdef.nfs4_type import createtype4  # noqa: E402

op = nfs_ops.NFS4ops()


def compound_retrying_on_delay(c, ops, max_tries=300, delay_s=0.5, **kwargs):
    """c.compound(), retrying on NFS4ERR_DELAY.

    A session/slot hydrated from the KV store on an unknown-session lookup
    (nfs4_drc_session_hydrate) answers DELAY while its background reply scan
    is still running; RFC 8881 requires the client to retry shortly after,
    same as any other DELAY.
    """
    for attempt in range(max_tries):
        res = c.compound(ops, **kwargs)
        print("  retry attempt %d: status=%s" % (
            attempt, nfs4lib.nfsstat4.get(res.status, res.status)))
        if res.status != NFS4ERR_DELAY:
            return res
        time.sleep(delay_s)
    return res


def new_conn(host, port):
    c = nfs4client.NFS4Client(host.encode(), port, minorversion=1)
    c.set_cred(rpc.security.AuthSys().init_cred(uid=0, gid=0,
                                                 name=b"linkcrash"))
    return c


def srcname_for(name):
    return b"%s_src" % name.encode()


def linkname_for(name):
    return b"%s_link" % name.encode()


def bind_to_session(c, sessionid, name):
    res = compound_retrying_on_delay(
        c, [op.bind_conn_to_session(sessionid, CDFC4_FORE, False)],
        credinfo=c.default_cred)
    nfs4lib.check(res, NFS4_OK, msg="BIND_CONN_TO_SESSION")
    print("ok: %s reconnected and bound to session %s"
          % (name, sessionid.hex()))


def build_link_compound(sessionid, src_fh, dir_fh, linkname, slotid, seqid,
                        highest_slotid):
    """The exact op list both crash-armed phases must send byte-for-byte
    identically, apart from sa_slotid/sa_sequenceid which the caller fixes
    to the saved values on retry so the server sees the same request, not a
    new one. PUTFH with raw handle bytes (captured in setup), not
    PUTROOTFH+LOOKUP, so LINK lands at op index 4 (0 SEQUENCE, 1 PUTFH(src),
    2 SAVEFH, 3 PUTFH(dir), 4 LINK) -- see --crash-op-index=4 above."""
    seq_op = op.sequence(sessionid, seqid, slotid, highest_slotid, True)
    return [
        seq_op,
        op.putfh(src_fh),
        op.savefh(),
        op.putfh(dir_fh),
        op.link(linkname),
    ]


def phase_setup(args):
    c = new_conn(args.host, args.port)
    client_rec = c.new_client(args.name.encode())
    sess = client_rec.create_session(
        flags=CREATE_SESSION4_FLAG_PERSIST)
    sess.compound([op.reclaim_complete(False)])

    srcname = srcname_for(args.name)
    linkname = linkname_for(args.name)

    # Pre-create the source object (not crash-armed; this boot has no hook
    # set) and capture both its raw file handle and the export root's, so
    # the crash-armed LINK compound can PUTFH them directly instead of
    # re-deriving them via LOOKUP, which would consume extra op-index slots.
    create_res = sess.compound([
        op.putrootfh(),
        op.lookup(args.export.encode()),
        op.create(createtype4(NF4FIFO), srcname, {FATTR4_MODE: 0o644}),
        op.getfh(),
    ], credinfo=c.default_cred)
    nfs4lib.check(create_res, NFS4_OK, msg="pre-create of %s"
                  % srcname.decode())
    src_fh = create_res.resarray[-1].object

    dir_res = sess.compound([
        op.putrootfh(),
        op.lookup(args.export.encode()),
        op.getfh(),
    ], credinfo=c.default_cred)
    nfs4lib.check(dir_res, NFS4_OK, msg="lookup of export %s" % args.export)
    dir_fh = dir_res.resarray[-1].object

    # Claim (but do not use) the slot the crash-armed LINK will send on.
    slot = sess.fore_channel.choose_slot()
    slotid = slot.id
    seqid = slot.get_seqid(1)
    highest_slotid = sess.fore_channel.maxrequests - 1

    state = {
        "sessionid_hex": sess.sessionid.hex(),
        "slotid": slotid,
        "seqid": seqid,
        "highest_slotid": highest_slotid,
        "src_fh_hex": src_fh.hex(),
        "dir_fh_hex": dir_fh.hex(),
        "linkname": linkname.decode(),
    }
    with open(args.state, "w") as f:
        json.dump(state, f)
    print("ok: %s setup complete: %s pre-created, session %s persisted"
          % (args.name, srcname.decode(), sess.sessionid.hex()))
    return 0


def phase_attempt(args):
    with open(args.state) as f:
        state = json.load(f)

    sessionid = bytes.fromhex(state["sessionid_hex"])
    slotid = state["slotid"]
    seqid = state["seqid"]
    highest_slotid = state["highest_slotid"]
    src_fh = bytes.fromhex(state["src_fh_hex"])
    dir_fh = bytes.fromhex(state["dir_fh_hex"])
    linkname = state["linkname"].encode()

    c = new_conn(args.host, args.port)
    bind_to_session(c, sessionid, args.name)

    from xdrdef.nfs4_const import nfs_opnum4

    # Same "first post-restart use of a never-before-used slot" absorption
    # as the REMOVE variant's attempt phase (see its comment): a session
    # hydrated from the KV store after boot 0's restart has no per-slot
    # "last seen seqid" memory for a slot that was claimed but never sent
    # on, so its first use also answers NFS4ERR_RETRY_UNCACHED_REP --
    # harmless here, not the gap under test (that is boot 1 -> boot 2,
    # below). Absorb it by bumping to seqid+1, at most once.
    for _probe in range(2):
        ops = build_link_compound(sessionid, src_fh, dir_fh, linkname,
                                  slotid, seqid, highest_slotid)
        print("ok: %s sending LINK compound (expecting the server to crash "
              "mid-compound)" % args.name)
        try:
            res = c.compound(ops, credinfo=c.default_cred)
        except Exception as e:  # noqa: BLE001 - any connection failure is
            # the expected shape of "the server died mid-call"; the wrapper
            # confirms the daemon actually exited.
            print("ok: %s compound did not complete (%s: %s) -- "
                  "consistent with a mid-compound crash" % (args.name,
                                                              type(e).__name__,
                                                              e))
            return 0

        if res.status == NFS4ERR_RETRY_UNCACHED_REP:
            print("ok: %s got NFS4ERR_RETRY_UNCACHED_REP on this slot's "
                  "first post-restart use (expected -- see RFC 8881 "
                  "2.10.6.1.3); resending as a new request at seqid+1"
                  % args.name)
            seqid += 1
            state["seqid"] = seqid
            with open(args.state, "w") as f:
                json.dump(state, f)
            continue

        print("UNEXPECTED: compound completed without the server crashing; "
              "CHIMERA_NFS4_TEST_CRASH_AFTER_OP_INDEX was not effective "
              "(overall status %s)" % nfs4lib.nfsstat4.get(res.status,
                                                            res.status))
        for i, r in enumerate(res.resarray):
            st = getattr(r, "status", None)
            print("  [%d] op %-20s status=%s" % (
                i, nfs_opnum4.get(r.resop, r.resop),
                nfs4lib.nfsstat4.get(st, st) if st is not None else "n/a"))
        return 3

    print("FAIL: %s got NFS4ERR_RETRY_UNCACHED_REP twice in a row -- "
          "unexpected" % args.name)
    return 1


def phase_retry(args):
    with open(args.state) as f:
        state = json.load(f)

    sessionid = bytes.fromhex(state["sessionid_hex"])
    slotid = state["slotid"]
    seqid = state["seqid"]
    highest_slotid = state["highest_slotid"]
    src_fh = bytes.fromhex(state["src_fh_hex"])
    dir_fh = bytes.fromhex(state["dir_fh_hex"])
    linkname = state["linkname"].encode()

    c = new_conn(args.host, args.port)
    bind_to_session(c, sessionid, args.name)

    def print_resarray(res):
        from xdrdef.nfs4_const import nfs_opnum4
        for r in res.resarray:
            st = getattr(r, "status", None)
            print("  op %-20s status=%s" % (
                nfs_opnum4.get(r.resop, r.resop),
                nfs4lib.nfsstat4.get(st, st) if st is not None else "n/a"))

    ops = build_link_compound(sessionid, src_fh, dir_fh, linkname, slotid,
                              seqid, highest_slotid)

    res = compound_retrying_on_delay(c, ops, credinfo=c.default_cred)
    print("first retry (seqid %d) status: %s"
          % (seqid, nfs4lib.nfsstat4[res.status]))
    print_resarray(res)

    next_seqid = seqid
    if res.status == NFS4ERR_RETRY_UNCACHED_REP:
        print("ok: %s got NFS4ERR_RETRY_UNCACHED_REP as expected (no cached "
              "reply survived the crash) -- resending as a new request at "
              "seqid+1, per RFC 8881 2.10.6.1.3" % args.name)
        next_seqid = seqid + 1
        ops2 = build_link_compound(sessionid, src_fh, dir_fh, linkname,
                                   slotid, next_seqid, highest_slotid)
        res = compound_retrying_on_delay(c, ops2, credinfo=c.default_cred)
        print("second retry (seqid %d) status: %s"
              % (next_seqid, nfs4lib.nfsstat4[res.status]))
        print_resarray(res)

    link_res = res.resarray[4] if len(res.resarray) > 4 else None
    if link_res is not None and getattr(link_res, "status",
                                        None) == NFS4ERR_EXIST:
        print("FAIL: LINK returned NFS4ERR_EXIST on retry -- the server "
              "re-executed an op that had already committed before the "
              "crash instead of resuming past it (this is the Task 6' "
              "per-op reply checkpoint under test)")
        return 1

    nfs4lib.check(res, NFS4_OK, msg="retried LINK compound")
    print("ok: %s retried compound succeeded end to end (status NFS4_OK, "
          "LINK not re-run)" % args.name)

    # Separate, fresh compound: confirm exactly one link of that name exists
    # (no duplicate, no loss).
    verify = c.compound([
        op.sequence(sessionid, next_seqid + 1, slotid, highest_slotid, False),
        op.putfh(dir_fh),
        op.lookup(linkname),
        op.getfh(),
    ], credinfo=c.default_cred)
    nfs4lib.check(verify, NFS4_OK, msg="post-retry LOOKUP of %s"
                  % linkname.decode())
    print("ok: %s exactly one %s exists under %s" % (args.name,
                                                      linkname.decode(),
                                                      args.export))
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=2049)
    ap.add_argument("--export", default="share")
    ap.add_argument("--name", required=True, help="client owner string")
    ap.add_argument("--state", required=True,
                    help="path to the JSON file carrying session identity "
                         "across phases")
    ap.add_argument("phase", choices=["setup", "attempt", "retry"])
    args = ap.parse_args()

    if args.phase == "setup":
        return phase_setup(args)
    if args.phase == "attempt":
        return phase_attempt(args)
    return phase_retry(args)


if __name__ == "__main__":
    sys.exit(main())
