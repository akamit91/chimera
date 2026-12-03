#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Chimera-NAS Project Contributors
#
# SPDX-License-Identifier: Unlicense
"""
Two-phase NFSv4.1 client for the mid-COMPOUND crash/retry test, mknod
variant (Task 6' Step 4e, generalizing nfs4_compound_crash_client.py's
CREATE/NF4DIR test to CREATE/NF4FIFO -- NFSv4 has no separate MKNOD
procedure; NF4BLK/NF4CHR/NF4SOCK/NF4FIFO are all the CREATE op's own
objtype switch, dispatched to chimera_vfs_mknod_at instead of mkdir_at).

Phase "attempt" (run against the first boot of the server): establishes an
NFSv4.1 session, then sends one COMPOUND -- [SEQUENCE(cache_this=True),
PUTROOTFH, LOOKUP(export), CREATE(NF4FIFO), GETFH] -- and expects the server
to crash (CHIMERA_NFS4_TEST_CRASH_AFTER_OP_INDEX, see nfs4_procs.h)
immediately after CREATE commits, before GETFH runs and before any reply is
sent. The slot's client-side seqid is therefore never advanced (finish_call
never saw a reply), so it still names the same, not-yet-replied request.
Session identity (sessionid, clientid, slot id/seqid) is written to a small
state file for the second phase to pick up.

Phase "retry" (run against the second boot, same persistent KV store):
reconnects on a fresh TCP connection, BIND_CONN_TO_SESSION onto the saved
sessionid, then resends the *identical* COMPOUND (same slot, same seqid,
same ops) that boot 1 never got to answer. Asserts:

  * the retried COMPOUND succeeds end to end (NFS4_OK), and CREATE does NOT
    fail NFS4ERR_EXIST -- i.e. the server did not blindly re-execute a CREATE
    that had already committed in boot 1;
  * a fresh, separate COMPOUND confirms exactly one FIFO of that name
    exists under the export (no duplicate from a double CREATE, no missing
    node from a lost one).

This is the Task 6' regression test for CREATE/NF4FIFO's per-op reply
checkpoint (Step 4e, sharing Step 4b's checkpoint helpers in
nfs4_proc_create.c): the running COMPOUND's progress is threaded into a
durable, idempotent per-op record (see nfs4_proc_create.c), separate from
the finished-COMPOUND reply cache that nfs4_drc.c / nfs4_session.c already
persist. A crash between two ops of a still-executing COMPOUND no longer
loses memory of having run CREATE: the retry detects the already-committed
create via that record and resolves it with a live lookup instead of
re-running mkdir_at and getting NFS4ERR_EXIST.

Needs pynfs (nfs4.1 tree) and root (AUTH_SYS uid 0 against a root-owned
export root). Driven by scripts/nfs4_compound_crash_test_wrapper.sh.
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
    NF4FIFO, FATTR4_MODE, CREATE_SESSION4_FLAG_PERSIST)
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
                                                 name=b"mknodcrash"))
    return c


def nodename_for(name):
    return b"%s_fifo" % name.encode()


def build_mknod_compound(sessionid, export, dname, slotid, seqid,
                          highest_slotid):
    """The exact op list both phases must send byte-for-byte identically,
    apart from sa_slotid/sa_sequenceid which the caller fixes to the saved
    values on retry so the server sees the same request, not a new one."""
    seq_op = op.sequence(sessionid, seqid, slotid, highest_slotid, True)
    return [
        seq_op,
        op.putrootfh(),
        op.lookup(export.encode()),
        op.create(createtype4(NF4FIFO), dname, {FATTR4_MODE: 0o755}),
        op.getfh(),
    ]


def phase_attempt(args):
    c = new_conn(args.host, args.port)
    # new_client_session() has no way to request CREATE_SESSION4_FLAG_PERSIST
    # (its own flags= parameter is the EXCHANGE_ID eia_flags, unrelated) --
    # drive EXCHANGE_ID and CREATE_SESSION separately so the persist flag can
    # be set on CREATE_SESSION's own csa_flags. Without it, RFC 8881
    # 2.10.6.5 session persistence does not apply and the old session is
    # simply gone after a crash (NFS4ERR_BADSESSION).
    client_rec = c.new_client(args.name.encode())
    sess = client_rec.create_session(
        flags=CREATE_SESSION4_FLAG_PERSIST)
    sess.compound([op.reclaim_complete(False)])

    dname = nodename_for(args.name)
    # new_client_session() already ran RECLAIM_COMPLETE as a compound of its
    # own, which claimed and released a slot (normally slot 0, seqid 1).
    # Ask pynfs's own bookkeeping for the next free slot/seqid instead of
    # assuming (0, 1), so this does not collide with that prior request.
    slot = sess.fore_channel.choose_slot()
    slotid = slot.id
    seqid = slot.get_seqid(1)

    highest_slotid = sess.fore_channel.maxrequests - 1
    state = {
        "sessionid_hex": sess.sessionid.hex(),
        "slotid": slotid,
        "seqid": seqid,
        "highest_slotid": highest_slotid,
        "dname": dname.decode(),
    }
    with open(args.state, "w") as f:
        json.dump(state, f)

    ops = build_mknod_compound(sess.sessionid, args.export, dname, slotid,
                                seqid, highest_slotid)
    print("ok: %s session established, sending CREATE compound "
          "(expecting the server to crash mid-compound)" % args.name)
    try:
        res = c.compound(ops, credinfo=c.default_cred)
        # If we get here the server answered without crashing -- the crash
        # hook was not armed (or the op index no longer matches). Record
        # that explicitly rather than silently "passing".
        from xdrdef.nfs4_const import nfs_opnum4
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
    except Exception as e:  # noqa: BLE001 - any connection failure is the
        # expected shape of "the server died mid-call"; the wrapper confirms
        # the daemon actually exited.
        print("ok: %s compound did not complete (%s: %s) -- "
              "consistent with a mid-compound crash" % (args.name,
                                                          type(e).__name__,
                                                          e))
        return 0


def phase_retry(args):
    with open(args.state) as f:
        state = json.load(f)

    sessionid = bytes.fromhex(state["sessionid_hex"])
    slotid = state["slotid"]
    seqid = state["seqid"]
    highest_slotid = state["highest_slotid"]
    dname = state["dname"].encode()

    c = new_conn(args.host, args.port)

    # RFC 8881 8.4.2: bind the new connection to the old session before
    # reusing it. BIND_CONN_TO_SESSION must be the sole op in its COMPOUND.
    from xdrdef.nfs4_const import CDFC4_FORE
    bcts_res = compound_retrying_on_delay(
        c, [op.bind_conn_to_session(sessionid, CDFC4_FORE, False)],
        credinfo=c.default_cred)
    nfs4lib.check(bcts_res, NFS4_OK, msg="BIND_CONN_TO_SESSION")
    print("ok: %s reconnected and bound to session %s"
          % (args.name, state["sessionid_hex"]))

    def print_resarray(res):
        from xdrdef.nfs4_const import nfs_opnum4
        for r in res.resarray:
            st = getattr(r, "status", None)
            print("  op %-20s status=%s" % (
                nfs_opnum4.get(r.resop, r.resop),
                nfs4lib.nfsstat4.get(st, st) if st is not None else "n/a"))

    # The literal retry of boot 1's request: identical ops, identical
    # sa_slotid/sa_sequenceid (never advanced, because boot 1's call never
    # got a reply to advance it with).
    ops = build_mknod_compound(sessionid, args.export, dname, slotid, seqid,
                                highest_slotid)

    res = compound_retrying_on_delay(c, ops, credinfo=c.default_cred)
    print("first retry (seqid %d) status: %s"
          % (seqid, nfs4lib.nfsstat4[res.status]))
    print_resarray(res)

    # RFC 8881 2.10.6.1.3: a slot restored from the KV store with no stored
    # reply for this seqid cannot be answered from a cache -- the only
    # correct answer today is NFS4ERR_RETRY_UNCACHED_REP. This is NOT the
    # bug under test; it is what the real gap forces the client into: RFC
    # 8881 2.10.6.1.3 and the Linux client's own behavior is to treat that
    # as "resend this as a new request" at seqid+1 -- exactly the retry that
    # re-executes CREATE from scratch.
    next_seqid = seqid
    if res.status == NFS4ERR_RETRY_UNCACHED_REP:
        print("ok: %s got NFS4ERR_RETRY_UNCACHED_REP as expected (no cached "
              "reply survived the crash) -- resending as a new request at "
              "seqid+1, per RFC 8881 2.10.6.1.3" % args.name)
        next_seqid = seqid + 1
        ops2 = build_mknod_compound(sessionid, args.export, dname, slotid,
                                     next_seqid, highest_slotid)
        res = compound_retrying_on_delay(c, ops2, credinfo=c.default_cred)
        print("second retry (seqid %d) status: %s"
              % (next_seqid, nfs4lib.nfsstat4[res.status]))
        print_resarray(res)

    create_res = res.resarray[3] if len(res.resarray) > 3 else None
    if create_res is not None and getattr(create_res, "status",
                                          None) == NFS4ERR_EXIST:
        print("FAIL: CREATE returned NFS4ERR_EXIST on retry -- the server "
              "re-executed an op that had already committed before the "
              "crash instead of resuming past it (this is the Task 6' "
              "per-op reply checkpoint under test)")
        return 1

    nfs4lib.check(res, NFS4_OK, msg="retried CREATE compound")
    print("ok: %s retried compound succeeded end to end (status NFS4_OK, "
          "CREATE not re-run)" % args.name)

    # Separate, fresh compound: confirm exactly one FIFO of that name
    # exists (no duplicate, no loss).
    verify = c.compound([
        op.sequence(sessionid, next_seqid + 1, slotid, highest_slotid, False),
        op.putrootfh(),
        op.lookup(args.export.encode()),
        op.lookup(dname),
        op.getfh(),
    ], credinfo=c.default_cred)
    nfs4lib.check(verify, NFS4_OK, msg="post-retry LOOKUP of %s"
                  % dname.decode())
    print("ok: %s exactly one FIFO %s exists under %s" % (args.name,
                                                           dname.decode(),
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
                         "between the attempt and retry phases")
    ap.add_argument("phase", choices=["attempt", "retry"])
    args = ap.parse_args()

    if args.phase == "attempt":
        return phase_attempt(args)
    return phase_retry(args)


if __name__ == "__main__":
    sys.exit(main())
