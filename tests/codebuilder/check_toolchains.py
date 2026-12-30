#!/usr/bin/env python3
"""Compares the checksums in build_code.py with the ones Arm publishes next to each
compiler package (which also checks that every package is still there)."""

import os
import sys
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
root = sys.path[0]
import build_code as b  # noqa: E402

bad = 0
for part, kind, sha in sorted(set((h[0], h[1], h[2] or "") for h in b.ARM_HOSTS.values())):
    name = "arm-gnu-toolchain-%s-%s-arm-none-eabi.%s" % (b.ARM_VERSION, part, kind)
    req = urllib.request.Request(b.ARM_URLS[0].format(v=b.ARM_VERSION, name=name) + ".sha256asc",
                                 headers={"User-Agent": "Mozilla/5.0"})
    try:
        want = urllib.request.urlopen(req, timeout=60).read().decode("ascii", "replace").split()[0].lower()
    except Exception as e:
        want = "not found (%s)" % e
    ok = want == sha
    bad += not ok
    print("%-18s %s %s" % (part, want, "OK" if ok else "build_code.py has '%s'" % sha))
sys.exit(1 if bad else 0)
