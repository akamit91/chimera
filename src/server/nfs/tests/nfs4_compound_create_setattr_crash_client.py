#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Chimera-NAS Project Contributors
#
# SPDX-License-Identifier: Unlicense
"""
Two-phase NFSv4.1 client for the mid-COMPOUND crash/retry test, two-op form:
[SEQUENCE, PUTROOTFH, LOOKUP, CREATE, SETATTR, GETFH].

This is the Task 6' regression test for the claim that CREATE's per-op reply
checkpoint (nfs4_proc_create.c) composes correctly with a *second* mutating
op in the same COMPOUND, without SETATTR needing a reply checkpoint of its
own:

  * If the crash lands after CREATE commits but before SETATTR runs, CREATE's
    checkpoint resolves the created file via a live lookup on retry, and the
    COMPOUND then continues on to run SETATTR for the first time -- no
    different from an ordinary, uncrashed COMPOUND reaching SETATTR.
  * If the crash lands after SETATTR *also* commits (this test's actual
    shape: CHIMERA_NFS4_TEST_CRASH_AFTER_OP_INDEX=4, right after SETATTR),
    CREATE's checkpoint resolves the file the same way on retry, and the
    COMPOUND runs SETATTR a *second* time. This is safe without any
    SETATTR-specific checkpoint because NFSv4 SETATTR has no relative/
    incremental form -- every settable attribute (mode, size via truncate,
    times, acl) is "set to value V", so re-applying the same attrset
    converges to the identical end state and returns NFS4_OK both times.

Asserts the retried COMPOUND succeeds end to end (CREATE does not return
NFS4ERR_EXIST), and that the file's mode afterward is exactly the value
SETATTR set, not some other value from a partial or duplicated attempt.

Needs pynfs (nfs4.1 tree) and root (AUTH_SYS uid 0 against a root-owned
export root). Driven by scripts/nfs4_compound_crash_test_wrapper.sh with
--crash-op-index=4 (CREATE sits at index 3; SETATTR, the op under test for
this checkpoint-composition claim, sits at index 4).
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
    NF4DIR, FATTR4_MODE, CREATE_SESSION4_FLAG_PERSIST)
from xdrdef.nfs4_type import createtype4  # noqa: E402

op = nfs_ops.NFS4ops()

# The mode CREATE's own createattrs request, and the (deliberately
# different) mode the follow-on SETATTR then overwrites it with -- so a
# duplicated or skipped SETATTR on retry would be visible as the wrong final
# mode, not just a wrong status code.
CREATE_MODE = 0o755
SETATTR_MODE = 0o700


def compound_retrying_on_delay(c, ops, max_tries=300, delay_s=0.5, **kwargs):
    """c.compound(), retrying on NFS4ERR_DELAY (see nfs4_compound_crash_client.py)."""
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
                                                 name=b"compoundcreatesetattr"))
    return c


def dirname_for(name):
    return b"%s_dir" % name.encode()


def build_compound(sessionid, export, dname, slotid, seqid, highest_slotid):
    """The exact op list both phases must send byte-for-byte identically,
    apart from sa_slotid/sa_sequenceid which the caller fixes to the saved
    values on retry so the server sees the same request, not a new one."""
    seq_op = op.sequence(sessionid, seqid, slotid, highest_slotid, True)
    return [
        seq_op,
        op.putrootfh(),
        op.lookup(export.encode()),
        op.create(createtype4(NF4DIR), dname, {FATTR4_MODE: CREATE_MODE}),
        op.setattr(nfs4lib.state00, {FATTR4_MODE: SETATTR_MODE}),
        op.getfh(),
    ]


def phase_attempt(args):
    c = new_conn(args.host, args.port)
    client_rec = c.new_client(args.name.encode())
    sess = client_rec.create_session(flags=CREATE_SESSION4_FLAG_PERSIST)
    sess.compound([op.reclaim_complete(False)])

    dname = dirname_for(args.name)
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

    ops = build_compound(sess.sessionid, args.export, dname, slotid, seqid,
                         highest_slotid)
    print("ok: %s session established, sending CREATE+SETATTR compound "
          "(expecting the server to crash mid-compound)" % args.name)
    try:
        res = c.compound(ops, credinfo=c.default_cred)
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
    except Exception as e:  # noqa: BLE001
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

    ops = build_compound(sessionid, args.export, dname, slotid, seqid,
                         highest_slotid)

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
        ops2 = build_compound(sessionid, args.export, dname, slotid,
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
              "crash instead of resuming past it")
        return 1

    nfs4lib.check(res, NFS4_OK, msg="retried CREATE+SETATTR compound")
    print("ok: %s retried compound succeeded end to end (status NFS4_OK, "
          "CREATE not re-run)" % args.name)

    # Separate, fresh compound: confirm exactly one directory of that name
    # exists, with the mode SETATTR set (SETATTR_MODE, not CREATE_MODE --
    # proves SETATTR ran, whether for the first time after a checkpoint
    # replay of CREATE, or a second, idempotent time after both ops had
    # already committed before the crash).
    from xdrdef.nfs4_const import FATTR4_MODE as _MODE_BIT
    verify = c.compound([
        op.sequence(sessionid, next_seqid + 1, slotid, highest_slotid, False),
        op.putrootfh(),
        op.lookup(args.export.encode()),
        op.lookup(dname),
        op.getattr(nfs4lib.list2bitmap([_MODE_BIT])),
    ], credinfo=c.default_cred)
    nfs4lib.check(verify, NFS4_OK, msg="post-retry GETATTR of %s"
                  % dname.decode())
    got_attrs = verify.resarray[-1].obj_attributes
    got_mode = got_attrs[FATTR4_MODE] & 0o777
    if got_mode != SETATTR_MODE:
        print("FAIL: %s has mode 0o%o, expected 0o%o (SETATTR_MODE) -- "
              "SETATTR did not run, or a stale attempt's CREATE_MODE "
              "survived instead" % (dname.decode(), got_mode, SETATTR_MODE))
        return 1
    print("ok: %s exists under %s with mode 0o%o (SETATTR ran exactly once "
          "in effect)" % (dname.decode(), args.export, got_mode))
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
