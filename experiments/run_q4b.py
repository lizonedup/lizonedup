"""
run_q4b.py -- Q4 at MATCHED occupancy: LiZoneDedup vs a global index.

The submitted answer states the comparison is made at 83-85% occupancy.
The earlier run let each arm choose its own occupancy (LiZone 0.83-0.87,
global index 0.19-0.34), which is not a like-for-like comparison.  This
script applies ONE occupancy controller to both arms: host resets are
only issued while occupancy is above the target, so both systems are
held at the same fill level (default 0.83) under the same version-expiry
workload.

Arms:
  lizone  -- full design (r=2)
  global  -- PageFTL-style exact index on flash + DRAM cache capped at
             the routed design's measured DRAM (equal footprint)

Output: results_q4/q4_matched.csv
"""
import csv
import os
import random
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
import lzsim.optimizations            # noqa: F401,E402
from lzsim.lifecycle import LifecycleSim, GlobalIndexLife  # noqa: E402
from lzsim.device import DeviceConfig  # noqa: E402

RESULTS = os.path.join(os.path.dirname(__file__), "..", "results_q4")
os.makedirs(RESULTS, exist_ok=True)

PAGE = 4096
SMOKE = os.environ.get("LZ_SMOKE") == "1"
N_ZONES = int(os.environ.get("Q4B_NZONES", "96"))
TARGET = float(os.environ.get("Q4B_TARGET", "0.83"))
VW = int(os.environ.get("Q4B_VW", "300000"))
NVERS = int(os.environ.get("Q4B_VERS", "10"))
WARM = int(os.environ.get("Q4B_WARM", "4"))
DEV = lambda **kw: DeviceConfig(wi_entries_per_zone=128, **kw)


def ensure_trace(name):
    try:
        from lzsim.traces import Trace
        return Trace(name)
    except FileNotFoundError:
        from lzsim.traces import build_trace
        build_trace(name)
        from lzsim.traces import Trace
        return Trace(name)


def snap(sim, wl, arm, ver, writes):
    alive = [z for z in sim.zones.values() if z.state != 3]   # not DEAD
    occ = 1.0 - sim.free_zones() / sim.n_zones_device
    ra = getattr(sim, "md_read_pages", 0.0) * PAGE / max(1, writes)
    if isinstance(sim, GlobalIndexLife):
        dram = sim.dram_working_set() / 2**20
    else:
        dram = sim.dram_breakdown()["total"] / 2**20
    nand_w = (getattr(sim, "data_pages", 0.0) * PAGE +
              getattr(sim, "md_write_bytes", 0.0) +
              getattr(sim, "gc_desc_updates", 0) * 16 +
              getattr(sim, "gc_migrated_pages", 0) * PAGE)
    return {
        "workload": wl, "arm": arm, "version": ver, "writes": writes,
        "occupancy": round(occ, 3),
        "alive_zones": len(alive),
        "ra_b_per_req": round(ra, 1),
        "dram_mb": round(dram, 2),
        "wa_total": round(nand_w / max(1, writes * PAGE), 4),
        "gc_count": getattr(sim, "gc_count", 0),
        "mig_pages": getattr(sim, "gc_migrated_pages", 0),
        "locked_frac": round(
            sum(1 for z in alive
                if getattr(z, "incoming_refs", 0) > 0 and
                (z.state == 2 or getattr(z, "live_slots", 1) == 0)) /
            max(1, len(alive)), 4),
    }


def run_arm(ctor, wl, arm, cache_mb=None):
    sim = ctor()
    tr = ensure_trace(wl)
    rng = random.Random(7)
    keep = 0.10
    rows = []
    writes = n_in = ver = 0
    i = 0
    while ver < NVERS:
        op, fp, L = tr.event(i % len(tr))
        i += 1
        if op:
            continue
        if sim.free_zones() <= 0:
            break
        sim.write(fp, L)
        writes += 1
        n_in += 1
        if n_in >= VW:
            ver += 1
            n_in = 0
            sim.discard_wave(keep, rng, old_frac=1.0,
                             retention_events=2 * VW, wave=ver)
            # One controller for both arms: only release zones while the
            # device is above the target occupancy.
            occ = 1.0 - sim.free_zones() / sim.n_zones_device
            if occ >= TARGET:
                sim.host_reset_fully_dead()
            occ = 1.0 - sim.free_zones() / sim.n_zones_device
            if occ > TARGET + 0.03:
                keep = max(0.02, keep * 0.72)
            elif occ < TARGET - 0.03:
                keep = min(0.25, keep * 1.25)
            rows.append(snap(sim, wl, arm, ver, writes))
            r = rows[-1]
            print(f"[Q4B/{wl}/{arm}] v{ver}: occ={r['occupancy']:.2f} "
                  f"RA={r['ra_b_per_req']:.0f}B DRAM={r['dram_mb']:.1f}MB "
                  f"WA={r['wa_total']:.3f} gc={r['gc_count']}", flush=True)
    return rows


def main():
    wl = os.environ.get("Q4B_WL", "container")
    rows = []
    rows += run_arm(lambda: LifecycleSim(
        dev=DEV(), r=2, n_zones_device=N_ZONES, gc_watermark_lo=0.15,
        gc_watermark_hi=0.40, migrate=True, max_active=16), wl, "lizone")
    steady = [r["dram_mb"] for r in rows if r["version"] > WARM]
    cap = sum(steady) / len(steady) if steady else 16.0
    print(f"[Q4B] equal DRAM budget for the global arm: {cap:.1f} MB",
          flush=True)
    rows += run_arm(lambda: GlobalIndexLife(
        dev=DEV(), n_zones_device=N_ZONES, gc_watermark_hi=0.40,
        dram_cache_bytes=int(cap * 2**20)), wl, "global-equaldram")
    with open(os.path.join(RESULTS, "q4_matched.csv"), "w",
              newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        w.writeheader()
        w.writerows(rows)
    print(f"saved q4_matched.csv ({len(rows)} rows)")
    print("=" * 72)
    for arm in ("lizone", "global-equaldram"):
        ss = [r for r in rows if r["arm"] == arm and r["version"] > WARM]
        if not ss:
            continue
        m = lambda k: sum(r[k] for r in ss) / len(ss)
        print(f"[Q4B] {wl} {arm:17s} occ={m('occupancy'):.2f} "
              f"RA={m('ra_b_per_req'):8.0f}B DRAM={m('dram_mb'):6.1f}MB "
              f"WA={m('wa_total'):.3f} gc={int(m('gc_count'))} "
              f"locked={m('locked_frac')*100:.1f}%")


if __name__ == "__main__":
    main()
