# SPDX-License-Identifier: Apache-2.0
"""Checks a telemetry store (one JSON sample per line): every sample number
follows the one before it, so nothing was lost or stored twice."""
import json
import sys

seqs = [json.loads(line)["seq"] for line in open(sys.argv[1]) if line.strip()]
breaks = [(a, b) for a, b in zip(seqs, seqs[1:]) if b != a + 1]
for a, b in breaks[:10]:
    print("break after %d: %d" % (a, b))
if seqs:
    print("store: %d samples, %d to %d, %d breaks in the sequence" % (len(seqs), seqs[0], seqs[-1], len(breaks)))
else:
    print("store: empty")
sys.exit(1 if breaks or not seqs else 0)
