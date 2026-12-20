#!/usr/bin/env python3
"""Idempotently restore the SoftSMT fields in struct task_struct.

Why this exists
---------------
The KSU integration step unpacks susfs-1.5.5.zip with `unzip -o`, and that
archive ships a COMPLETE include/linux/sched.h. Unpacking therefore wipes
the SoftSMT members that the SoftSMT sources need:

    #ifdef CONFIG_SOFTSMT
        unsigned char softsmt_sibling;   /* logical core (lane) */
        unsigned char softsmt_flags;     /* SOFTSMT_F_* */
    #endif

kernel/sched/softsmt.c then fails to compile with
"no member named 'softsmt_sibling' in 'struct task_struct'".
This script re-inserts the fields into whatever sched.h is on disk, right
after `struct sched_entity se;`, keeping the susfs/KSU additions intact.
It is a no-op when the fields are already present and fails loudly when the
anchor cannot be found.
"""
import sys

ANCHOR = "\tstruct sched_entity\t\tse;\n"
BLOCK = (
    "#ifdef CONFIG_SOFTSMT\n"
    "\tunsigned char\t\t\tsoftsmt_sibling;\t/* logical core (lane) */\n"
    "\tunsigned char\t\t\tsoftsmt_flags;\t/* SOFTSMT_F_* */\n"
    "#endif\n"
)


def main(path):
    with open(path, "r", encoding="utf-8", errors="surrogateescape") as f:
        s = f.read()
    if "softsmt_sibling" in s:
        print("[SOFTSMT] sched.h already has the SoftSMT fields; nothing to do")
        return 0
    if ANCHOR not in s:
        sys.stderr.write(
            "[SOFTSMT] ERROR: cannot find insertion anchor "
            "'struct sched_entity se;' in %s\n" % path)
        return 1
    if s.count(ANCHOR) != 1:
        sys.stderr.write(
            "[SOFTSMT] ERROR: anchor is ambiguous (%d hits) in %s\n"
            % (s.count(ANCHOR), path))
        return 1
    s = s.replace(ANCHOR, ANCHOR + BLOCK, 1)
    with open(path, "w", encoding="utf-8", errors="surrogateescape") as f:
        f.write(s)
    print("[SOFTSMT] restored softsmt_sibling/softsmt_flags in %s" % path)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1]) if len(sys.argv) == 2 else 2)