"""
run_q3b.py -- Q3 with reclamation actually running (GC fires).

The submitted answer reports a zero-idle steady state.  In the earlier
run the device was large enough that free-zone pressure never reached
the GC trigger, so gc_count stayed 0 and the experiment did not exercise
reclamation.  This variant shrinks the device so the alive-zone count
crosses the trigger (n_zones - 4) during the run, and reports the same
steady-state metrics *with* GC and targeted migration active.

Output: results_q3/q3_gc.csv
"""
import csv
import os
import random
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
import lzsim.optimizations            # noqa: F401,E402
from lzsim.lifecycle import LifecycleSim  # noqa: E402
from lzsim.device import DeviceConfig  # noqa: E402
from lzsim.systems import DEAD, RESET_PENDING  # noqa: E402

RESULTS = os.path.join(os.path.dirname(__file__), "..", "results_q3")
os.makedirs(RESULTS, exist_ok=True)

PAGE = 4096
SMOKE = os.environ.get("LZ_SMOKE") == "1"
N_ZONES = int(os.environ.get("Q3B_NZONES", "40"))
VW = int(os.environ.get("Q3B_VW", "300000"))
NVERS = int(os.environ.get("Q3B_VERS", "16"))
WARM = int(os.environ.get("Q3B_WARM", "12"))
WL = os.environ.get("Q3B_WL", "backup")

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


def snapshot(sim, ver, writes):
    alive = [z for z in sim.zones.values() if z.state != DEAD]
    pending = [z for z in alive if z.state == RESET_PENDING]
    blocked = [z for z in alive if z.state != RESET_PENDING and
               z.incoming_refs > 0 and z.live_slots == 0]
    md = sim.md_write_bytes + sim.gc_desc_updates * 16
    nand = (sim.data_pages * PAGE + md + sim.gc_migrated_pages * PAGE)
    return {
        "workload": WL, "version": ver, "writes": writes,
        "occupancy": round(1 - sim.free_zones() / sim.n_zones_device, 3),
        "free_zones": sim.free_zones(),
        "wa_total": round(nand / max(1, writes * PAGE), 4),
        "locked_frac": round((len(pending) + len(blocked)) /
                             max(1, len(alive)), 4),
        "pending_zones": len(pending),
        "gc_count": sim.gc_count,
        "gc_mig_pages": sim.gc_migrated_pages,
        "targeted_migs": sim.n_targeted_migs,
        "gc_blocked_pinned": sim.gc_blocked_pinned,
        "mig_gb": round(sim.gc_migrated_pages * PAGE / 2**30, 3),
    }


def main():
    sim = LifecycleSim(dev=DEV(), r=2, n_zones_device=N_ZONES,
                       gc_watermark_lo=0.15, gc_watermark_hi=0.40,
                       migrate=True, max_active=16)
    tr = ensure_trace(WL)
    rng = random.Random(7)
    rows = []
    writes = n_in = ver = 0
    i = 0
    while ver < NVERS:
        op, fp, L = tr.event(i % len(tr))
        i += 1
        if op:
            continue
        if sim.free_zones() <= 0:
            print(f"[Q3B] exhausted at v{ver} ({writes} writes)",
                  flush=True)
            break
        sim.write(fp, L)
        writes += 1
        n_in += 1
        if n_in >= VW:
            ver += 1
            n_in = 0
            sim.discard_wave(0.10, rng, old_frac=1.0,
                             retention_events=2 * VW, wave=ver)
            sim.host_reset_fully_dead()
            rows.append(snapshot(sim, ver, writes))
            r = rows[-1]
            print(f"[Q3B] v{ver}: occ={r['occupancy']:.2f} "
                  f"WA={r['wa_total']:.3f} gc={r['gc_count']} "
                  f"mig={r['gc_mig_pages']}pg locked={r['locked_frac']*100:.1f}%",
                  flush=True)
    with open(os.path.join(RESULTS, "q3_gc.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        w.writeheader()
        w.writerows(rows)
    print(f"saved q3_gc.csv ({len(rows)} rows)")
    ss = [r for r in rows if r["version"] > WARM]
    if ss:
        m = lambda k: sum(r[k] for r in ss) / len(ss)
        print(f"[Q3B] steady state: WA={m('wa_total'):.3f} "
              f"locked={m('locked_frac')*100:.1f}% "
              f"gc={int(m('gc_count'))} mig={int(m('gc_mig_pages'))}pg "
              f"occ={m('occupancy'):.2f}")


if __name__ == "__main__":
    main()
