#!/usr/bin/env python3
"""Ingest LazyDBT DBTBench "Copy Results" text into bench history.

Supports:
  * results format v1 (build 4, 2026-12-22): native / dbt warmup / dbt /
    interp lines + "dbt stats:" line per bench.
  * results format v2 (build 6): additionally, per bench, any of
        dbt cold:   <ms> ms checksum OK (<hex>) [translation: <ms> ms]
        dbt warm:   <ms> ms checksum OK (<hex>)
        translation: <ms> ms
        profile: helper_calls=N spills=N dispatcher_exits=N
                 memory_checks=N [any further key=value counters]
    Unknown key=value pairs on stats/profile lines are preserved verbatim
    under stats/profile, so new counters need no parser change.
  * results format v3 (build 7+, see bench/RESULTS_FORMAT_V3.md):
    repeated timing lines, optionally indexed ("native[1]: ..."),
    are collected as samples per mode; headline *_ms = median, with
    *_n/*_min_ms/*_variance_ms2/*_stdev_ms recorded. Optional
    "runs: n=5 order=interleaved seed=42" line (global or per bench).
    Geomean headline is LOCKED to the original eight benches
    (geomean_dbt_native_8); all-bench geomean is reported separately
    (geomean_dbt_native_all) and never substituted for it.
  * build 14+: realistic suite (json, sha256, lz4, regex, graph,
    matvec) with its own geomean (geomean_dbt_native_realistic,
    only when all six present with ok checksums), never folded
    into geomean-8. App-reported "geomean-8/-realistic/-all
    dbt/native: Xx" lines are preserved as reported_* and never
    override the recomputed values.

Usage:
  ingest_results.py results.txt --build-number 5
  cat results.txt | ingest_results.py - --build-number 5 --date 2026-12-23
  ingest_results.py --regenerate          # rebuild HISTORY.md from history.json
  ingest_results.py results.txt --dry-run # parse + print JSON, write nothing

Appends one run to bench/history.json and regenerates bench/HISTORY.md
(comparison vs the baseline run: per-bench dbt ms delta % and geomean
dbt/native). Refuses duplicate run ids unless --replace is given.
"""
import argparse
import json
import math
import re
import sys
from datetime import date
from pathlib import Path

BENCH_DIR = Path(__file__).resolve().parent
HISTORY_JSON = BENCH_DIR / "history.json"
HISTORY_MD = BENCH_DIR / "HISTORY.md"

BENCH_NAMES = ["fib_iter", "fib_rec", "sieve", "memcpy",
               "matmul", "vm", "crc32", "qsort"]
REALISTIC_NAMES = ["json", "sha256", "lz4", "regex", "graph", "matvec"]
# Display order: original eight, coremark, realistic six.
BENCH_ORDER = BENCH_NAMES + ["coremark"] + REALISTIC_NAMES
RE_GEOMEAN_LINE = re.compile(
    r"^geomean-(8|realistic|all)\s+dbt/native:\s*"
    r"([0-9]+(?:\.[0-9]+)?)x")

# "<name> (<work description>)" header line, e.g.
# "fib_iter (100M iterations)" / "memcpy (4 MiB x (100 copy + 100 fill))"
RE_BENCH_HEADER = re.compile(r"^([a-z0-9_]+)\s+\((.*)\)\s*$")
# "  native: 58.86 ms checksum OK (31c0f1e2450bd120)"
# "  dbt:    95.31 ms checksum OK (...)  dbt/native=1.62x"
# "  interp: 12989.91 ms checksum OK (...)  interp/dbt=136.29x"
# v2: "  dbt cold: 101.20 ms checksum OK (...)  translation: 5.89 ms"
RE_TIMING = re.compile(
    r"^\s*(native|dbt warmup|dbt cold|dbt warm|dbt|interp|qemu)"
    r"(?:\[(\d+)\])?\s*:\s*"
    r"([0-9]+(?:\.[0-9]+)?)\s*ms\b(.*)$")
# v3: "runs: n=5 order=interleaved seed=42" (global header or per bench)
RE_RUNS = re.compile(r"^\s*runs\s*:\s*(.*)$")
# v3 optional app-computed summary, validated against samples if present:
# "  native summary: n=5 median=56.90 min=56.10 variance=0.42"
RE_SUMMARY = re.compile(
    r"^\s*(native|dbt warmup|dbt cold|dbt warm|dbt|interp|qemu)"
    r"\s+summary\s*:\s*(.*)$")
RE_CHECKSUM = re.compile(r"checksum\s+(OK|FAIL(?:ED)?)\s*(?:\(([0-9a-fA-F]+)\))?")
RE_TRANSLATION = re.compile(r"translation\s*[:=]\s*([0-9]+(?:\.[0-9]+)?)\s*ms")
RE_TRANSLATION_LINE = re.compile(
    r"^\s*translation\s*:\s*([0-9]+(?:\.[0-9]+)?)\s*ms")
# Keys may contain '/' (v1 stats print "host/guest_insns=6.071");
# normalized to host_guest_insns in the JSON.
RE_KV = re.compile(r"([a-zA-Z_][a-zA-Z0-9_/]*)=([0-9]+(?:\.[0-9]+)?)")

TIMING_FIELD = {
    "native": "native_ms",
    "dbt warmup": "dbt_warmup_ms",
    "dbt cold": "dbt_cold_ms",
    "dbt warm": "dbt_warm_ms",
    "dbt": "dbt_ms",
    "interp": "interp_ms",
    "qemu": "qemu_ms",
}
INT_STATS = {"blocks", "dispatcher", "dispatcher_entries", "dispatcher_exits",
             "chain_patches", "chain_hits", "indirect_misses",
             "indirect_exits", "helper_calls", "spills", "spill_loads",
             "spill_stores", "memory_checks", "mem_checks", "bounds_checks",
             "smc_checks", "tlb_hits", "tlb_misses", "traps", "flushes",
             "retranslations", "hot_blocks",
             # v3 real counters (see RESULTS_FORMAT_V3.md / PROFILING.md)
             "chain_transfers", "chain_misses", "dispatcher_fallbacks",
             "host_insns_generated", "host_insns_executed",
             "guest_insns_executed", "guest_insns_translated",
             "invalidations", "blocks_invalidated", "mem_proven",
             "mem_slow", "code_cache_bytes"}


def _num(s):
    return float(s) if "." in s else int(s)


def _median(xs):
    ys = sorted(xs)
    n = len(ys)
    return ys[n // 2] if n % 2 else (ys[n // 2 - 1] + ys[n // 2]) / 2


def _sample_stats(xs):
    """Median/min/population-variance/stdev for a sample list."""
    n = len(xs)
    mean = sum(xs) / n
    var = sum((x - mean) ** 2 for x in xs) / n
    return {"n": n, "median": _median(xs), "min": min(xs),
            "variance": var, "stdev": math.sqrt(var), "mean": mean}


def _geomean(ratios):
    ratios = [r for r in ratios if r]
    if not ratios:
        return None
    return round(math.exp(sum(math.log(r) for r in ratios) / len(ratios)), 4)


def compute_geomeans(run):
    """Locked methodology: headline = original eight benches only.

    Ratios recomputed from ms (not rounded ratio fields) so historical
    values are reproducible: build4 2.5567, build6 same-8 2.0703,
    build6 all-9 2.0473. Legacy geomean_dbt_native mirrors same-8 when
    all eight are present, else all-bench (labeled by geomean_basis).
    """
    def ratio(name):
        b = run["benches"].get(name, {})
        if b.get("native_ms") and b.get("dbt_ms"):
            return b["dbt_ms"] / b["native_ms"]
        return None
    eight = [ratio(n) for n in BENCH_NAMES]
    run["geomean_dbt_native_8"] = _geomean(eight) \
        if all(eight) else None
    # Realistic geomean (build 14+): all six required, and a failed
    # checksum nulls it (never average over a FAILED bench). Legacy
    # geomean-8/all semantics above are unchanged for old fixtures.
    real = [ratio(n) for n in REALISTIC_NAMES]
    real_ok = all(run["benches"].get(n, {}).get("checksum_ok", True)
                  for n in REALISTIC_NAMES)
    run["geomean_dbt_native_realistic"] = _geomean(real) \
        if all(real) and real_ok else None
    run["geomean_dbt_native_all"] = _geomean(
        [ratio(n) for n in run["benches"]])
    if run["geomean_dbt_native_8"] is not None:
        run["geomean_dbt_native"] = run["geomean_dbt_native_8"]
        run["geomean_basis"] = "original-8"
    else:
        run["geomean_dbt_native"] = run["geomean_dbt_native_all"]
        run["geomean_basis"] = "all-benches-incomplete-8"
    return run


def parse_results(text):
    """Parse Copy Results text (v1 or v2) into a run dict (no id/date/build)."""
    run = {"device": None, "ios": None, "jit": None, "core": None,
           "timing_notes": None, "runs": None, "benches": {}}
    current = None
    for raw in text.splitlines():
        line = raw.rstrip()
        low = line.strip().lower()
        if low.startswith("core:"):
            run["core"] = line.split(":", 1)[1].strip()
            continue
        if low.startswith("jit:"):
            run["jit"] = line.split(":", 1)[1].strip()
            continue
        if low.startswith("device:"):
            rest = line.split(":", 1)[1].strip()
            m = re.search(r"iOS\s+([0-9][0-9A-Za-z.\-]*)", rest)
            if m:
                run["ios"] = m.group(1)
                run["device"] = rest[:m.start()].strip(" ,") or None
            else:
                run["device"] = rest or None
            continue
        if low.startswith("timing:"):
            run["timing_notes"] = line.split(":", 1)[1].strip()
            continue
        m = RE_RUNS.match(line)
        if m and current is None:
            run["runs"] = {k.replace("/", "_"): _num(v)
                           if v.replace(".", "", 1).isdigit() else v
                           for k, v in re.findall(
                               r"([a-zA-Z_][a-zA-Z0-9_]*)=([^\s]+)",
                               m.group(1))}
            continue

        m = RE_GEOMEAN_LINE.match(line.strip())
        if m:
            run["reported_geomean_" + m.group(1)] = float(m.group(2))
            continue
        m = RE_BENCH_HEADER.match(line.strip())
        if m and not line.startswith((" ", "\t")):
            name, work = m.group(1), m.group(2)
            current = run["benches"].setdefault(name, {})
            current["work"] = work
            continue
        if current is None:
            continue

        m = RE_RUNS.match(line)
        if m:
            current["runs"] = {k: _num(v)
                               if v.replace(".", "", 1).isdigit() else v
                               for k, v in re.findall(
                                   r"([a-zA-Z_][a-zA-Z0-9_]*)=([^\s]+)",
                                   m.group(1))}
            continue

        m = RE_SUMMARY.match(line)
        if m:
            field = TIMING_FIELD[m.group(1)]
            summ = current.setdefault("summaries", {}).setdefault(field, {})
            for k, v in RE_KV.findall(m.group(2)):
                summ[k] = _num(v)
            continue

        m = RE_TIMING.match(line)
        if m:
            field = TIMING_FIELD[m.group(1)]
            value = float(m.group(3))
            tail = m.group(4)
            samples = current.setdefault("samples", {}).setdefault(field, [])
            samples.append(value)
            current[field] = value  # provisional; median applied below
            cm = RE_CHECKSUM.search(tail)
            if cm:
                ok = cm.group(1) == "OK"
                # Any failed sample fails the bench; never average over it.
                current["checksum_ok"] = ok and current.get(
                    "checksum_ok", True)
                if not ok:
                    current["checksum_failures"] = current.get(
                        "checksum_failures", 0) + 1
                if cm.group(2):
                    current["checksum"] = cm.group(2).lower()
            tm = RE_TRANSLATION.search(tail)
            if tm:
                ts = current.setdefault("samples", {}).setdefault(
                    "translation_ms", [])
                ts.append(float(tm.group(1)))
                current["translation_ms"] = float(tm.group(1))
            continue

        m = RE_TRANSLATION_LINE.match(line)
        if m:
            ts = current.setdefault("samples", {}).setdefault(
                "translation_ms", [])
            ts.append(float(m.group(1)))
            current["translation_ms"] = float(m.group(1))
            continue

        stripped = line.strip()
        for prefix, key in (("dbt stats:", "stats"), ("stats:", "stats"),
                            ("profile:", "profile")):
            if stripped.lower().startswith(prefix):
                bucket = current.setdefault(key, {})
                for k, v in RE_KV.findall(stripped[len(prefix):]):
                    k = k.replace("/", "_")
                    bucket[k] = int(float(v)) if k in INT_STATS else _num(v)
                break

    if not run["benches"]:
        raise ValueError("no benchmark sections found in results text")
    for b in run["benches"].values():
        if b.get("dbt_ms") and b.get("interp_ms"):
            b["interp_dbt_ratio"] = round(b["interp_ms"] / b["dbt_ms"], 4)
    # v3: headline *_ms = median of samples; record spread. Single
    # sample (v1/v2) keeps its value and gains n=1, variance 0.
    for b in run["benches"].values():
        for field, xs in list(b.get("samples", {}).items()):
            st = _sample_stats(xs)
            stem = field[:-3] if field.endswith("_ms") else field
            b[field] = round(st["median"], 4)
            b[stem + "_n"] = st["n"]
            b[stem + "_min_ms"] = round(st["min"], 4)
            b[stem + "_variance_ms2"] = round(st["variance"], 6)
            b[stem + "_stdev_ms"] = round(st["stdev"], 4)
            b[stem + "_mean_ms"] = round(st["mean"], 4)
    # Ratios from headline (median) ms.
    for b in run["benches"].values():
        if b.get("native_ms") and b.get("dbt_ms"):
            b["dbt_native_ratio"] = round(b["dbt_ms"] / b["native_ms"], 4)
        if b.get("native_ms") and b.get("dbt_warm_ms"):
            b["dbt_warm_native_ratio"] = round(
                b["dbt_warm_ms"] / b["native_ms"], 4)
        if b.get("native_ms") and b.get("dbt_cold_ms"):
            b["dbt_cold_native_ratio"] = round(
                b["dbt_cold_ms"] / b["native_ms"], 4)
    return compute_geomeans(run)


def load_history(path=HISTORY_JSON):
    if Path(path).exists():
        return json.loads(Path(path).read_text())
    return {"schema": 3, "baseline_run_id": None, "runs": []}


def _fmt(v, spec="{:.2f}"):
    return spec.format(v) if isinstance(v, (int, float)) else "—"


def render_history_md(hist):
    runs = hist["runs"]
    for r in runs:  # methodology lock: recompute, never trust stored
        compute_geomeans(r)
    baseline = next((r for r in runs
                     if r["id"] == hist.get("baseline_run_id")),
                    runs[0] if runs else None)
    out = []
    out.append("# LazyDBT benchmark history")
    out.append("")
    out.append("On-device DBTBench results, one row-set per IPA build. "
               "Generated by `bench/ingest_results.py` from "
               "`bench/history.json` — do not edit by hand; paste new "
               "Copy Results text through the parser instead:")
    out.append("")
    out.append("```sh")
    out.append("python3 bench/ingest_results.py results.txt --build-number N")
    out.append("```")
    out.append("")
    out.append("Methodology: `bench/METHODOLOGY.md`. Counter definitions: "
               "`bench/PROFILING.md`. DBT ms is the headline (2nd) run "
               "including translation unless cold/warm fields say "
               "otherwise; ratios are dbt/native (lower is better). "
               "Headline geomean is LOCKED to the original eight "
               "benches (fib_iter, fib_rec, sieve, memcpy, matmul, vm, "
               "crc32, qsort); all-bench geomean is shown separately "
               "and never substituted. Realistic-suite geomean "
               "(json, sha256, lz4, regex, graph, matvec; build 14+) "
               "is likewise separate and never folded into geomean-8. "
               "See bench/METHODOLOGY.md 'Methodology lock'.")
    out.append("")
    if baseline:
        out.append(f"Baseline: **{baseline['id']}** "
                   f"({baseline.get('date', '?')}, "
                   f"{baseline.get('device') or '?'} iOS "
                   f"{baseline.get('ios') or '?'}, geomean dbt/native "
                   f"{_fmt(baseline.get('geomean_dbt_native'))}x). "
                   "Delta % below is dbt ms vs baseline (negative = faster).")
        out.append("")

    # Summary table: one row per run.
    out.append("## Runs")
    out.append("")
    out.append("| run | date | build | device / iOS | geomean-8 "
               "dbt/native | vs baseline | geomean realistic | "
               "geomean all benches |")
    out.append("|---|---|---|---|---|---|---|---|")
    for r in runs:
        geo = r.get("geomean_dbt_native")
        if baseline and geo and baseline.get("geomean_dbt_native"):
            delta = (geo / baseline["geomean_dbt_native"] - 1) * 100
            delta_s = "baseline" if r is baseline else f"{delta:+.1f}%"
        else:
            delta_s = "—"
        build = r.get("build") or {}
        build_s = build.get("label") or (
            f"{build.get('version', '?')} build "
            f"{build.get('build_number', '?')}")
        out.append(f"| {r['id']} | {r.get('date', '—')} | {build_s} | "
                   f"{r.get('device') or '—'} / {r.get('ios') or '—'} | "
                   f"{_fmt(geo)}x | {delta_s} | "
                   f"{_fmt(r.get('geomean_dbt_native_realistic'))}x | "
                   f"{_fmt(r.get('geomean_dbt_native_all'))}x |")
    out.append("")

    # Per-bench comparison: dbt ms (+delta vs baseline) per run.
    names = [n for n in BENCH_ORDER
             if any(n in r["benches"] for r in runs)]
    names += sorted({n for r in runs for n in r["benches"]} - set(names))
    if runs and names:
        out.append("## DBT ms per bench (delta vs baseline)")
        out.append("")
        out.append("| bench | " + " | ".join(r["id"] for r in runs) + " |")
        out.append("|---|" + "---|" * len(runs))
        for name in names:
            cells = []
            base_ms = (baseline["benches"].get(name, {}).get("dbt_ms")
                       if baseline else None)
            for r in runs:
                ms = r["benches"].get(name, {}).get("dbt_ms")
                if ms is None:
                    cells.append("—")
                elif r is baseline or not base_ms:
                    cells.append(f"{ms:.2f}")
                else:
                    cells.append(f"{ms:.2f} ({(ms / base_ms - 1) * 100:+.1f}%)")
            out.append(f"| {name} | " + " | ".join(cells) + " |")
        out.append("")

    # Full detail per run.
    for r in runs:
        out.append(f"## {r['id']} — {r.get('date', '?')}")
        out.append("")
        build = r.get("build") or {}
        meta = [f"build: {build.get('label') or build}"]
        if build.get("ipa_sha256"):
            meta.append(f"ipa sha256: `{build['ipa_sha256']}`")
        meta.append(f"device: {r.get('device') or '?'} iOS "
                    f"{r.get('ios') or '?'}")
        if r.get("jit"):
            meta.append(f"JIT: {r['jit']}")
        if r.get("core"):
            meta.append(f"core: {r['core']}")
        if r.get("timing_notes"):
            meta.append(f"timing: {r['timing_notes']}")
        if r.get("source"):
            meta.append(f"source: {r['source']}")
        if r.get("notes"):
            meta.append(f"notes: {r['notes']}")
        out.append("  \n".join(meta))
        out.append("")
        out.append("| bench | native ms | dbt cold ms | translation ms | "
                   "dbt warm ms | dbt ms | interp ms | dbt/native | "
                   "interp/dbt | host/guest | checksum |")
        out.append("|---|---|---|---|---|---|---|---|---|---|---|")
        for name in names:
            b = r["benches"].get(name)
            if not b:
                continue
            hg = b.get("stats", {}).get("host_guest_insns")
            out.append(
                f"| {name} | {_fmt(b.get('native_ms'))} | "
                f"{_fmt(b.get('dbt_cold_ms'))} | "
                f"{_fmt(b.get('translation_ms'))} | "
                f"{_fmt(b.get('dbt_warm_ms'))} | "
                f"{_fmt(b.get('dbt_ms'))} | {_fmt(b.get('interp_ms'))} | "
                f"{_fmt(b.get('dbt_native_ratio'))}x | "
                f"{_fmt(b.get('interp_dbt_ratio'))}x | "
                f"{_fmt(hg, '{:.3f}')} | "
                f"{'OK' if b.get('checksum_ok') else 'FAIL/—'} |")
        out.append("")
        # Profile counters, only when present.
        prof_names = [n for n in names
                      if r["benches"].get(n, {}).get("profile")]
        if prof_names:
            keys = sorted({k for n in prof_names
                           for k in r["benches"][n]["profile"]})
            out.append("Profile counters:")
            out.append("")
            out.append("| bench | " + " | ".join(keys) + " |")
            out.append("|---|" + "---|" * len(keys))
            for name in prof_names:
                p = r["benches"][name]["profile"]
                out.append(f"| {name} | " +
                           " | ".join(str(p.get(k, "—")) for k in keys) +
                           " |")
            out.append("")
        # Multi-run spread (v3), only when any bench has n>1 samples.
        spread = [(n, f, r["benches"][n]) for n in names
                  for f in ("native", "dbt_cold", "translation",
                            "dbt_warm", "dbt")
                  if r["benches"].get(n, {}).get(f + "_n", 0) > 1]
        if spread:
            out.append("Multi-run spread (headline ms = median):")
            out.append("")
            out.append("| bench | mode | n | median ms | min ms | "
                       "variance ms² | stdev ms |")
            out.append("|---|---|---|---|---|---|---|")
            for name, mode, b in spread:
                out.append(f"| {name} | {mode} | {b[mode + '_n']} | "
                           f"{_fmt(b.get(mode + '_ms'))} | "
                           f"{_fmt(b.get(mode + '_min_ms'))} | "
                           f"{_fmt(b.get(mode + '_variance_ms2'), '{:.4f}')} | "
                           f"{_fmt(b.get(mode + '_stdev_ms'))} |")
            out.append("")
    return "\n".join(out).rstrip() + "\n"


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("results", nargs="?",
                    help="Copy Results text file, or - for stdin")
    ap.add_argument("--build-version", default=None)
    ap.add_argument("--build-number", type=int, default=None)
    ap.add_argument("--build-label", default=None,
                    help='e.g. "v1.1 build 5" (default derived)')
    ap.add_argument("--ipa-sha256", default=None)
    ap.add_argument("--date", default=date.today().isoformat())
    ap.add_argument("--id", default=None,
                    help="run id (default: build-<number>-<date>)")
    ap.add_argument("--source", default="on-device Copy Results")
    ap.add_argument("--notes", default=None)
    ap.add_argument("--baseline", action="store_true",
                    help="mark this run as the comparison baseline")
    ap.add_argument("--replace", action="store_true",
                    help="replace an existing run with the same id")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--regenerate", action="store_true",
                    help="only regenerate HISTORY.md from history.json")
    args = ap.parse_args(argv)

    hist = load_history()
    if args.regenerate:
        hist["schema"] = 3
        for r in hist["runs"]:
            compute_geomeans(r)
        HISTORY_JSON.write_text(json.dumps(hist, indent=2) + "\n")
        HISTORY_MD.write_text(render_history_md(hist))
        print(f"regenerated {HISTORY_MD} ({len(hist['runs'])} runs)")
        return 0
    if not args.results:
        ap.error("results file required (or --regenerate)")

    text = sys.stdin.read() if args.results == "-" else \
        Path(args.results).read_text()
    run = parse_results(text)
    label = args.build_label or (
        f"v{args.build_version} build {args.build_number}"
        if args.build_version and args.build_number else
        f"build {args.build_number}" if args.build_number else "unknown build")
    run.update({
        "id": args.id or f"build-{args.build_number or 'x'}-{args.date}",
        "date": args.date,
        "build": {"version": args.build_version,
                  "build_number": args.build_number,
                  "label": label,
                  "ipa_sha256": args.ipa_sha256},
        "source": args.source,
        "notes": args.notes,
    })
    # Stable key order for readable diffs.
    ordered = {k: run[k] for k in
               ("id", "date", "build", "device", "ios", "jit", "core",
                "timing_notes", "runs", "source", "notes",
                "geomean_dbt_native", "geomean_dbt_native_8",
                "geomean_dbt_native_realistic",
                "geomean_dbt_native_all", "geomean_basis",
                "reported_geomean_8", "reported_geomean_realistic",
                "reported_geomean_all",
                "benches") if k in run}
    run = ordered

    if args.dry_run:
        print(json.dumps(run, indent=2))
        return 0

    existing = [r for r in hist["runs"] if r["id"] == run["id"]]
    if existing and not args.replace:
        print(f"error: run id {run['id']!r} already in history "
              f"(use --replace or --id)", file=sys.stderr)
        return 1
    hist["runs"] = [r for r in hist["runs"] if r["id"] != run["id"]]
    hist["runs"].append(run)
    hist["schema"] = 3
    for r in hist["runs"]:
        compute_geomeans(r)
    if args.baseline or not hist.get("baseline_run_id"):
        hist["baseline_run_id"] = run["id"]
    HISTORY_JSON.write_text(json.dumps(hist, indent=2) + "\n")
    HISTORY_MD.write_text(render_history_md(hist))
    print(f"added {run['id']}: {len(run['benches'])} benches, "
          f"geomean dbt/native {run.get('geomean_dbt_native')}x; "
          f"updated {HISTORY_JSON.name} + {HISTORY_MD.name}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
