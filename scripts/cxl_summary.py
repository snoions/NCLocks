#!/usr/bin/env python3
"""Median tables for a scripts/cxl_sweep.sh result directory (needs pandas).

Usage: scripts/cxl_summary.py results/cxl_<date>/ [phase ...]
Phases: p1 abl 2a 2b own ho locks base open dram conc open2b mt kv kvreact kviso kvg2
kvbase klayout kstride kfix g1bound g1 g2bound g2bypass g2 g2grp robust kvrobust reactup kvreactup bkhost react3 kvreact3 skew apps domp1 kvprobe keep kvkeep (default: those whose CSV exists).
Closed loop: throughput in k acq/s (median over reps), node fairness (min/max
completions, median) and the rep spread (max-min)/min in %. Open loop: achieved
rate, unserved fraction and sojourn p50/p99 in us.
"""
import os, sys
import pandas as pd

pd.set_option("display.width", 250)
pd.set_option("display.max_rows", 1000)
pd.set_option("display.max_columns", 80)


def closed(d, extra=()):
    d = d.copy()
    d["NT"] = d.nodes.astype(str) + "x" + d.threads_per_node.astype(str)
    if d["locks"].nunique() > 1:
        d["NT"] = d.NT + " L" + d["locks"].map("{:>3}".format)
    g = d.groupby(["alg", "NT", "config"])
    r = g.agg(thr=("achieved_rps", "median"), lo=("achieved_rps", "min"),
              hi=("achieved_rps", "max"), fair=("node_min_max_ratio", "median"),
              **{e: (e, "median") for e in extra})
    r["thr"] = (r.thr / 1e3).round(0)
    r["spread%"] = ((r.hi - r.lo) / r.lo * 100).round(0)
    r = r.drop(columns=["lo", "hi"])
    return r.unstack("config")


def open_loop(d):
    r = d.groupby(["alg", "config", "target_rps"]).agg(
        ach=("achieved_rps", "median"), unserved=("unserved_frac", "median"),
        p50=("soj_p50", "median"), p99=("soj_p99", "median"),
        fair=("node_min_max_ratio", "median"))
    r["ach"] = (r.ach / 1e3).round(0)
    r["p50"] = (r.p50 / 1e3).round(1)
    r["p99"] = (r.p99 / 1e3).round(1)
    return r.unstack("config")


def conc(d):
    """ncl_memconc: aggregate Mops/s (median) and ns per op per thread, by op and T."""
    r = d.groupby(["op", "threads", "config"]).agg(
        mops=("mops", "median"), ns=("ns_per_op_per_thread", "median"))
    return r.round(1).unstack("config")


def open2b(d):
    """Open-loop rows by variant and offered load; closed-loop rows separately."""
    d = d.copy()
    d["variant"] = (d.alg + "/" + d["mode"] + "/" + d.ho_opts.astype(str) + "/"
                    + d.pick.astype(str)).str.replace("/-/-", "", regex=False)
    o = d[d.arrival != "closed"]
    r = o.groupby(["locks", "target_rps", "variant"]).agg(
        ach=("achieved_rps", "median"), unserved=("unserved_frac", "median"),
        p50=("lock_p50", "median"), p99=("lock_p99", "median"),
        missed=("missed_announce_per_acq", "median"))
    r["ach"] = (r.ach / 1e3).round(0)
    r["p50"] = (r.p50 / 1e3).round(2)
    r["p99"] = (r.p99 / 1e3).round(1)
    out = r.to_string()
    c = d[d.arrival == "closed"]
    if len(c):
        c = c.assign(config=c.config + "/" + c.pick.astype(str))
        out += "\n\nclosed loop, L=256:\n" + closed(c, ["lock_p99", "missed_announce_per_acq"]).to_string()
    return out


def mt(d):
    """Phase mt: one table per part (config column <cfg>:<part>)."""
    d = d.copy()
    d["part"] = d.config.str.split(":").str[1]
    d["cfg"] = d.config.str.split(":").str[0]
    d["variant"] = d.alg + "/" + d["mode"]
    d["NT"] = d.nodes.astype(str) + "x" + d.threads_per_node.astype(str)
    out = []

    def agg(g):
        r = g.agg(thr=("achieved_rps", "median"), fair=("node_min_max_ratio", "median"),
                  p99=("lock_p99", "median"), local=("local_handoff_frac", "median"))
        r["thr"] = (r.thr / 1e3).round(0)
        r["p99"] = (r.p99 / 1e3).round(1)
        return r.round(3)

    c = d[d.part == "cap"]
    if len(c):
        out.append("cap (MT_MAIN, L=1): k/s, fairness, lock p99 us, local handoff fraction\n"
                   + agg(c.groupby(["variant", "local_cap", "cfg"])).unstack("local_cap").to_string())
    c = d[d.part == "locks"]
    if len(c):
        r = agg(c.groupby(["locks", "variant", "cfg"]))[["thr", "fair", "p99"]]
        out.append("locks (MT_MAIN, K=64):\n" + r.unstack("locks").to_string())
    c = d[d.part == "nt"]
    if len(c):
        r = agg(c.groupby(["locks", "NT", "variant", "cfg"]))[["thr", "fair"]]
        out.append("threads per node (K=64):\n" + r.unstack("variant").to_string())
    c = d[d.part == "open"]
    if len(c):
        r = c.groupby(["locks", "target_rps", "variant", "cfg"]).agg(
            ach=("achieved_rps", "median"), unserved=("unserved_frac", "median"),
            p50=("lock_p50", "median"), p99=("lock_p99", "median"),
            fair=("node_min_max_ratio", "median"))
        r["ach"] = (r.ach / 1e3).round(0)
        r["p50"] = (r.p50 / 1e3).round(2)
        r["p99"] = (r.p99 / 1e3).round(1)
        out.append("open loop (MT_MAIN, Poisson): k/s achieved, lock p50 / p99 us\n" + r.round(3).to_string())
    return "\n\n".join(out)


def g1_variant(r):
    """Label a g1/g1bound row: retain variants share alg=tournament, so use `retain`."""
    hot = str(getattr(r, "hot", "-"))
    pre = "react+" if r.alg == "reactive" else ""  # reactive with g1/g2 in its tournament mode
    if hot not in ("-", "nan"):
        return pre + "g2_" + hot.split("/")[0]  # g1 + g2 with K slots: g2_k2, g2_k4
    ret = str(getattr(r, "retain", "-"))
    if r.alg not in ("tournament", "reactive") or ret in ("-", "nan"):
        return r.alg
    if pre:
        return "react+g1"
    check, *_, pol = ret.split("/")
    # Labels name the checks (the default changed from both to acquire on 2026-11-25).
    name = {"both": "retain_both", "acquire": "retain_acq"}.get(check, "retain_" + check)
    if pol.endswith("pen0") or pol.endswith("probe0"):
        name += "_always"
    elif pol.startswith("pen"):
        name += "(onoff)"  # the first, on/off policy (before the learned keep height)
    return name


def g1(d):
    """Phases g1, g1bound: throughput (k acq/s, median over reps) per variant at each
    --active subset, the CPU-matched bounds, and every node at L = 1, 16, 256; then
    each retain variant relative to the plain tournament and to the best of
    tournament / reactive / lamport."""
    d = d.copy()
    d["variant"] = d.apply(g1_variant, axis=1)
    d["subset"] = d.config.str.split(":").str[1]
    d["NT"] = d.nodes.astype(str) + "x" + d.threads_per_node.astype(str)
    d["mode"] = d["mode"].replace({"phase1": "P1", "local": "2a"})
    d["think"] = (d.think_ns / 1000).map("{:g}us".format)
    out = []
    sub = d[~d.subset.isin(["all"]) & ~d.subset.str.startswith("bound")]
    bnd = d[d.subset.str.startswith("bound")]
    # A bound's NT is its own -n; key it by the T and the subset it bounds.
    bmap = {"one": "bound1", "far2": "bound2", "far4": "bound4", "near2": "bound2", "near4": "bound4"}
    key = ["mode", "NT", "think", "subset"]
    t = sub.pivot_table(index=key, columns="variant", values="achieved_rps", aggfunc="median") / 1e3
    if len(bnd):
        b = bnd.groupby(["mode", "threads_per_node", "think", "subset"]).achieved_rps.median() / 1e3
        t["bound"] = [b.get((m, int(nt.split("x")[1]), th, bmap.get(s, "")), float("nan"))
                      for m, nt, th, s in t.index]
    rets = [c for c in t.columns if c.startswith(("retain", "g2_"))]
    if len(sub):
        out.append("k acq/s, median over reps (subsets; bound = CPU-matched tournament over the "
                   "levels retention still climbs)\n" + t.round(0).to_string())
        if rets:
            base = [c for c in ("tournament", "reactive", "lamport") if c in t.columns]
            rel = pd.DataFrame(index=t.index)
            g1c = "retain_acq" if "retain_acq" in t.columns else None
            for c in rets:
                rel[c + "/tour"] = t[c] / t["tournament"]
                if g1c and c.startswith("g2_"):
                    rel[c + "/g1"] = t[c] / t[g1c]
                rel[c + "/best"] = t[c] / t[base].max(axis=1)
                if "bound" in t.columns:
                    rel[c + "/bound"] = t[c] / t["bound"]
            out.append("ratios\n" + rel.round(2).to_string())
            summ = rel.groupby(level="subset").agg(["min", "median", "max"]).round(2)
            out.append("ratios by subset (min / median / max over cells)\n" + summ.T.to_string())
    al = d[d.subset == "all"]
    if len(al):
        a = al.pivot_table(index=["mode", "NT", "locks"], columns="variant",
                           values="achieved_rps", aggfunc="median") / 1e3
        cols = list(a.columns)
        for c in [c for c in cols if c.startswith(("retain", "g2_"))]:
            a[c + "/tour"] = a[c] / a["tournament"]
            if c.startswith("g2_") and "retain_acq" in a.columns:
                a[c + "/g1"] = a[c] / a["retain_acq"]
        out.append("every node active, think 0 (k acq/s; ratios vs tournament)\n" + a.round(2).to_string())
    cnt = [c for c in ("ret_hits_per_acq", "ret_skipped_per_acq", "ret_policy_skips_per_acq",
                       "ret_cap_lowers_per_acq", "ret_cap_raises_per_acq", "hot_path_frac",
                       "hot_r_frac", "hot_claims_per_acq", "hot_frees_per_acq") if c in d.columns]
    rr = d[d.variant.str.startswith(("retain", "g2_"))]
    if len(rr) and cnt:
        c = rr.groupby(["variant", "subset", "mode", "NT", "think"])[cnt].median()
        c.columns = [x.replace("ret_", "").replace("_per_acq", "") for x in cnt]
        out.append("retention counters per acquisition (median)\n" + c.round(4).to_string())
    return "\n\n".join(out)


def g2bound(d):
    """Phase g2bound: g2's hot-path bounds vs the best existing lock (tournament,
    reactive, g1) at the subsets they model, and the cold path's extra level."""
    d = d.copy()
    d["variant"] = d.apply(g1_variant, axis=1).replace({"retain_acq": "g1", "tournament": "tour",
                                                         "reactive": "react"})
    tag = d.config.str.split(":").str[1]
    d["tag"] = tag.str.split("@").str[0]
    d["N"] = tag.str.split("@").str[1].astype(int)
    d["NT"] = d.N.astype(str) + "x" + d.threads_per_node.astype(str)
    d["mode"] = d["mode"].replace({"phase1": "P1", "local": "2a"})
    d["think"] = (d.think_ns / 1000).map("{:g}us".format)
    bnd = d.tag.str.startswith(("hot", "cold"))
    d.loc[bnd, "col"] = d.tag
    d.loc[~bnd, "col"] = d.tag + ":" + d.variant
    t = d.pivot_table(index=["mode", "NT", "think"], columns="col", values="achieved_rps",
                      aggfunc="median") / 1e3
    def best(sub):
        return t[[c for c in t.columns if c.startswith(sub + ":")]].max(axis=1)
    r = pd.DataFrame(index=t.index)
    r["near2 hot2_k2/best"] = t["hot2_k2"] / best("near2")
    r["near2 hot2_k4/best"] = t["hot2_k4"] / best("near2")
    r["near4 hot4_k4/best"] = t["hot4_k4"] / best("near4")
    r["one hot1_k2/best"] = t["hot1_k2"] / best("one")
    r["far2 hot2_k4/best"] = t["hot2_k4"] / best("far2")
    r["far4 hot4_k4/best"] = t["hot4_k4"] / best("far4")
    r["cold1/one:tour"] = t["cold1"] / t["one:tour"]
    r["coldall/all:tour"] = t["coldall"] / t["all:tour"]
    cols = [c for c in ["near2:tour", "near2:react", "near2:g1", "hot2_k2", "hot2_k4",
                        "near4:tour", "near4:react", "near4:g1", "hot4_k4",
                        "one:tour", "one:react", "one:g1", "hot1_k2", "cold1",
                        "far2:g1", "far4:g1", "all:tour", "coldall"] if c in t.columns]
    out = ["k acq/s, median over reps (best = max of tournament, reactive, g1 at that subset)\n"
           + t[cols].round(0).to_string(),
           "ratios\n" + r.round(2).to_string(),
           "ratios (min / median / max over cells)\n"
           + r.agg(["min", "median", "max"]).T.round(2).to_string()]
    g = r[["near2 hot2_k2/best", "near2 hot2_k4/best"]].max(axis=1)
    g2 = g[g.index.get_level_values("think") == "2us"]
    out.append("go criterion: near2 cells where max(hot2_k2, hot2_k4) >= 1.2x best: %d of %d "
               "(think 2us: %d of %d)" % ((g >= 1.2).sum(), len(g), (g2 >= 1.2).sum(), len(g2)))
    return "\n\n".join(out)


def g2bypass(d):
    """Phase g2bypass: the tournament reading hot_mode in the root's entry check
    (--hot-probe) relative to the plain tournament."""
    d = d.copy()
    d["case"] = d.config.str.split(":").str[1]
    d.loc[d.case == "all", "case"] = "all L" + d.locks.astype(str)
    d["NT"] = d.nodes.astype(str) + "x" + d.threads_per_node.astype(str)
    d["mode"] = d["mode"].replace({"phase1": "P1", "local": "2a"})
    d["think"] = (d.think_ns / 1000).map("{:g}us".format)
    t = d.pivot_table(index=["case", "mode", "NT", "think"], columns="hot_probe",
                      values="achieved_rps", aggfunc="median") / 1e3
    t.columns = ["plain", "probe"]
    t["probe/plain"] = t.probe / t.plain
    g = d.groupby(["case", "mode", "NT", "think", "hot_probe"]).achieved_rps
    sp = ((g.max() - g.min()) / g.min()).groupby(["case", "mode", "NT", "think"]).max()
    t["rep spread%"] = (sp * 100).round(1)
    s = t["probe/plain"].groupby(level="case").agg(["min", "median", "max"])
    return ("k acq/s, median over reps\n" + t.round(3).to_string()
            + "\n\nprobe/plain by case\n" + s.round(3).to_string()
            + "\n\nall cells: median %.3f, min %.3f, max %.3f"
            % (t["probe/plain"].median(), t["probe/plain"].min(), t["probe/plain"].max()))


def kfix(d):
    """Phase kfix: the stride rule (default) vs --raw-layout."""
    d = d.copy()
    def lab(r):
        if r.alg == "reactive":
            return "reactive " + str(r.react)
        if r.alg == "lamport":
            return "plain lamport"
        return "fixed top%d" % r.tournament_locks
    d["variant"] = d.apply(lab, axis=1)
    d["layout"] = d.raw_layout.map({0: "rule", 1: "raw"})
    r = d.groupby(["config", "variant", "layout"]).agg(
        lines=("lines_per_lock", "first"), thr=("achieved_rps", "median"),
        lo=("achieved_rps", "min"), hi=("achieved_rps", "max"),
        p50=("lock_p50", "median"), p99=("lock_p99", "median"), err=("errors", "max"))
    for k in ("thr", "lo", "hi"):
        r[k] = (r[k] / 1e3).round(0)
    r["p99"] = (r.p99 / 1e3).round(1)
    out = "k ops/s (median, min, max), lock p50 ns / p99 us; lines = meta lines per lock\n" + r.to_string()
    if d.errors.max() > 0:
        out += "\n!!! %d runs with KV check errors" % (d.errors > 0).sum()
    return out


def kstride(d):
    """Phase kstride: throughput vs lock-block stride."""
    d = d.copy()
    d["stride_B"] = d.lines_per_lock * 64
    r = d.groupby(["config", "lines_per_lock", "stride_B"]).agg(
        n=("achieved_rps", "size"), thr=("achieved_rps", "median"), lo=("achieved_rps", "min"),
        hi=("achieved_rps", "max"), p50=("lock_p50", "median"), err=("errors", "max"))
    for k in ("thr", "lo", "hi"):
        r[k] = (r[k] / 1e3).round(0)
    r["stride_mod_1K"] = r.index.get_level_values("stride_B") % 1024
    out = "k ops/s (median, min, max) by lines per lock (stride = 64 B x lines)\n" + r.to_string()
    if d.errors.max() > 0:
        out += "\n!!! %d runs with KV check errors" % (d.errors > 0).sum()
    return out


def klayout(d):
    """Phase klayout: reactive block layout and stride vs fixed Lamport."""
    d = d.copy()
    def lab(r):
        if r.alg == "reactive":
            return "reactive %s %s" % (r.react, r.react_layout)
        if r.alg == "lamport":
            return "plain lamport (2 lines)"
        return "fixed top%d%s" % (r.tournament_locks, " pad%d" % r.pad_lines if r.pad_lines else "")
    d["variant"] = d.apply(lab, axis=1)
    r = d.groupby(["config", "variant"]).agg(
        n=("achieved_rps", "size"), thr=("achieved_rps", "median"), lo=("achieved_rps", "min"),
        hi=("achieved_rps", "max"), p50=("lock_p50", "median"), p99=("lock_p99", "median"),
        slow=("lamport_slow_frac", "median"), smr=("slow_mode_reads_per_acq", "median"),
        err=("errors", "max"))
    for k in ("thr", "lo", "hi"):
        r[k] = (r[k] / 1e3).round(0)
    r["p99"] = (r.p99 / 1e3).round(1)
    out = "k ops/s (median, min, max), lock p50 ns / p99 us, Lamport slow-path share and slow-path mode reads per global acquisition\n" + r.to_string()
    if d.errors.max() > 0:
        out += "\n!!! %d runs with KV check errors" % (d.errors > 0).sum()
    return out


def kvbase(d):
    """Phase kvbase: coherent baselines vs the non-coherent locks."""
    d = d.copy()
    def lab(r):
        if r.backend == "coherent":
            if r.alg == "pthread":
                return "coh pthread" + (" no-submutex" if r.no_submutex else " +submutex")
            return "coh %s 2a" % r.alg
        if r.alg == "reactive":
            return "cf reactive " + str(r.react)
        return "cf top%d map" % r.tournament_locks
    d["variant"] = d.apply(lab, axis=1)
    d["keys"] = d.apply(lambda r: "uniform" if r.dist == "uniform" else "zipf%.2f" % r.theta, axis=1)
    out = []
    p = d[d.config == "closed"]
    if len(p):
        r = p.groupby(["keys", "locks", "variant"]).agg(
            thr=("achieved_rps", "median"), p50=("lock_p50", "median"), p99=("lock_p99", "median"),
            fair=("node_min_max_ratio", "median"), err=("errors", "max"))
        r["thr"] = (r.thr / 1e3).round(0)
        r["p99"] = (r.p99 / 1e3).round(1)
        out.append("closed loop: k ops/s, lock p50 ns, p99 us\n" + r.to_string())
    p = d[d.config == "open"]
    if len(p):
        r = p.groupby(["target_rps", "variant"]).agg(
            ach=("achieved_rps", "median"), unserved=("unserved_frac", "median"),
            p50=("lock_p50", "median"), p99=("lock_p99", "median"))
        r["ach"] = (r.ach / 1e3).round(0)
        r["p50"] = (r.p50 / 1e3).round(2)
        r["p99"] = (r.p99 / 1e3).round(1)
        out.append("open loop (Zipf 0.99, L=1024): k/s, lock latency us\n" + r.to_string())
    if d.errors.max() > 0:
        out.append("!!! %d runs with KV check errors" % (d.errors > 0).sum())
    return "\n\n".join(out)


def kviso(d):
    """Phase kviso: reactive pinned (switching off) vs fixed maps vs reactive."""
    d = d.copy()
    d["part"] = d.config.str.split(":").str[1]
    def lab(r):
        if r.alg == "reactive" and r.react == "off":
            return "reactive pinned top%d" % r.tournament_locks
        if r.alg == "reactive":
            return "reactive " + str(r.react)
        return "fixed top%d" % r.tournament_locks
    d["variant"] = d.apply(lab, axis=1)
    d["keys"] = d.apply(lambda r: "uniform" if r.dist == "uniform" else "zipf%.2f" % r.theta, axis=1)
    out = []
    p = d[d.part == "closed"]
    if len(p):
        r = p.groupby(["keys", "locks", "variant"]).agg(
            thr=("achieved_rps", "median"), p50=("lock_p50", "median"), p99=("lock_p99", "median"),
            tour=("tournament_acq_frac", "median"), err=("errors", "max"))
        r["thr"] = (r.thr / 1e3).round(0)
        r["p99"] = (r.p99 / 1e3).round(1)
        out.append("closed loop: k ops/s, lock p50 ns, p99 us, tournament share\n" + r.to_string())
    p = d[d.part == "open"]
    if len(p):
        r = p.groupby(["target_rps", "variant"]).agg(
            ach=("achieved_rps", "median"), unserved=("unserved_frac", "median"),
            p50=("lock_p50", "median"), p99=("lock_p99", "median"), p999=("lock_p999", "median"),
            tour=("tournament_acq_frac", "median"))
        r["ach"] = (r.ach / 1e3).round(0)
        for k in ("p50", "p99", "p999"):
            r[k] = (r[k] / 1e3).round(2)
        out.append("open loop (Zipf 0.99, L=1024): k/s, lock latency us\n" + r.to_string())
    if d.errors.max() > 0:
        out.append("!!! %d runs with KV check errors" % (d.errors > 0).sum())
    return "\n\n".join(out)


def kvreact(d):
    """Phase kvreact: reactive lock vs fixed maps and the server chain."""
    d = d.copy()
    d["part"] = d.config.str.split(":").str[1]
    d["variant"] = d.apply(lambda r: "server-chain" if r.alg == "server"
                           else "reactive " + str(r.react) if r.alg == "reactive"
                           else "all-lamport" if r.tournament_locks == 0
                           else "all-tournament" if r.tournament_locks == r.locks
                           else "top%d-tournament" % r.tournament_locks, axis=1)
    d["keys"] = d.apply(lambda r: ("uniform" if r.dist == "uniform" else "zipf%.2f" % r.theta)
                        + ("+aff%.1f" % r.affinity if r.affinity > 0 else ""), axis=1)
    out = []
    p = d[d.part == "closed"]
    if len(p):
        r = p.groupby(["keys", "locks", "variant"]).agg(
            thr=("achieved_rps", "median"), p99=("lock_p99", "median"),
            fair=("node_min_max_ratio", "median"), tour=("tournament_acq_frac", "median"),
            switches=("mode_switches", "median"), err=("errors", "max"))
        r["thr"] = (r.thr / 1e3).round(0)
        r["p99"] = (r.p99 / 1e3).round(1)
        out.append("closed loop (k ops/s, lock p99 us, tour = tournament share of global acq.)\n"
                   + r.round(3).to_string())
    p = d[d.part == "open"]
    if len(p):
        r = p.groupby(["target_rps", "variant"]).agg(
            ach=("achieved_rps", "median"), unserved=("unserved_frac", "median"),
            p50=("lock_p50", "median"), p99=("lock_p99", "median"))
        r["ach"] = (r.ach / 1e3).round(0)
        r["p50"] = (r.p50 / 1e3).round(2)
        r["p99"] = (r.p99 / 1e3).round(1)
        out.append("open loop (L=1024, Zipf 0.99): k/s, lock p50/p99 us\n" + r.to_string())
    if d.errors.max() > 0:
        out.append("!!! %d runs with KV check errors" % (d.errors > 0).sum())
    return "\n\n".join(out)


def g2grp(d):
    """Phase g2grp: contender groups (--groups). Throughput per variant at each group
    layout, ratios of g1 / g2 to reactive and to the best of lamport / reactive /
    tournament, fairness and g2's hot-path fraction."""
    d = d.copy()
    d["variant"] = d.apply(g1_variant, axis=1).replace({"retain_acq": "g1", "tournament": "tour",
                                                         "reactive": "react"})
    d["NT"] = d.nodes.astype(str) + "x" + d.threads_per_node.astype(str)
    d["mode"] = d["mode"].replace({"phase1": "P1", "local": "2a"})
    d["think"] = (d.think_ns / 1000).map("{:g}us".format)
    d["G"] = d.groups.str.split(":").str[0].astype(int)
    d["groups"] = d.groups.where(d.G < d.nodes, "all")
    key = ["NT", "mode", "think", "groups"]
    order = [c for c in ("lamport", "react", "tour", "g1", "g2_k2", "g2_k4", "react+g1", "react+g2_k2",
                         "react+g2_k4") if c in set(d.variant)]
    t = d.pivot_table(index=key, columns="variant", values="achieved_rps", aggfunc="median")[order]
    out = ["k acq/s, median over reps\n" + (t / 1e3).round(0).to_string()]
    base = [c for c in ("lamport", "react", "tour") if c in t.columns]
    rel = pd.DataFrame(index=t.index)
    for c in [c for c in order if c.startswith(("g", "react+"))]:
        rel[c + "/react"] = t[c] / t["react"]
        rel[c + "/best"] = t[c] / t[base].max(axis=1)
    rel["best_base"] = t[base].idxmax(axis=1)
    out.append("ratios (best = best of lamport, reactive, tournament)\n" + rel.round(2).to_string())
    m = rel.drop(columns="best_base").groupby(level="groups").agg(["min", "median", "max"])
    out.append("ratios by group layout, over NT / mode / think\n" + m.round(2).to_string())
    f = d.pivot_table(index=key, columns="variant", values="node_min_max_ratio", aggfunc="median")[order]
    out.append("node fairness (min/max, median)\n" + f.round(2).to_string())
    g2 = [c for c in order if "g2_" in c]
    if g2:
        h = d[d.variant.isin(g2)].pivot_table(index=key, columns="variant", values="hot_path_frac",
                                               aggfunc="median")
        out.append("g2 hot-path fraction (median)\n" + h.round(2).to_string())
    return "\n\n".join(out)


def kvg2_variant(r):
    """Label a kvg2 row: lock map plus g1 (retain) and g2 (hot slots)."""
    if r.alg == "reactive":
        base = "reactive"  # with g1/g2 in its tournament mode: reactive+g1, reactive+g2_kK
    else:
        base = ("lamport" if r.tournament_locks == 0 else "tour" if r.tournament_locks == r.locks
                else "top%d" % r.tournament_locks)
    ret, hot = str(r.retain), str(r.hot)
    if hot not in ("-", "nan"):
        return base + "+g2_" + hot.split("/")[0]
    if ret not in ("-", "nan"):
        return base + "+g1"
    return base


def kvg2(d):
    """Phase kvg2: g1 / g1+g2 in the KV store vs the Lamport map, the 16-hottest map and
    reactive, per key distribution and N x T (k ops/s, median over reps)."""
    d = d.copy()
    d["variant"] = d.apply(kvg2_variant, axis=1)
    d["NT"] = d.nodes.astype(str) + "x" + d.threads_per_node.astype(str)
    d["keys"] = d.apply(lambda r: ("uniform" if r.dist == "uniform" else "zipf")
                        + ("+aff%.1f" % r.affinity if r.affinity > 0 else "")
                        + ("+share" + str(r.share) if str(r.share) not in ("1:adj", "nan") else ""),
                        axis=1)
    key = ["NT", "keys"]
    t = d.pivot_table(index=key, columns="variant", values="achieved_rps", aggfunc="median") / 1e3
    out = ["k ops/s, median over reps\n" + t.round(0).to_string()]
    base = [c for c in ("lamport", "top16", "reactive") if c in t.columns]
    rel = pd.DataFrame(index=t.index)
    for c in t.columns:
        if "+g" in c:
            ref = c.split("+")[0]
            if ref in t.columns:
                rel[c + "/" + ref] = t[c] / t[ref]
            rel[c + "/best"] = t[c] / t[base].max(axis=1)
    if len(rel.columns):
        out.append("ratios (/best = best of " + ", ".join(base) + ")\n" + rel.round(2).to_string())
    f = d.pivot_table(index=key, columns="variant", values="node_min_max_ratio", aggfunc="median")
    out.append("node fairness (min/max, median)\n" + f.round(2).to_string())
    cnt = [c for c in ("ret_hits_per_tacq", "ret_skipped_per_tacq", "hot_path_frac", "hot_r_frac",
                       "hot_claims_per_tacq") if c in d.columns]
    g = d[d.variant.str.contains(r"\+g")]
    if len(g):
        c = g.groupby(["NT", "keys", "variant"])[cnt].median()
        c.columns = [x.replace("_per_tacq", "") for x in cnt]
        out.append("g1/g2 counters per tournament acquisition (median)\n" + c.round(4).to_string())
    p99 = d.pivot_table(index=key, columns="variant", values="lock_p99", aggfunc="median") / 1e3
    out.append("lock p99 us (median)\n" + p99.round(1).to_string())
    if d.errors.max() > 0:
        out.append("!!! %d runs with KV check errors" % (d.errors > 0).sum())
    return "\n\n".join(out)


# The default being checked: plain reactive (REACT_BEST). react+g2 (reactive + g1 + g2,
# the earlier candidate) stays as a reference: it loses at 16 nodes in applications
# (cxl_results "PARSEC: g1 and g2 separated").
CAND = "react"
G2R = "react+g2"


def robust_variant(r):
    """Label a robust row: reactive + g1 + g2 is react+g2."""
    v = g1_variant(r)
    if v.startswith("react+g2"):
        return G2R
    if v.startswith("g2_"):
        return "tour+g2"
    if r.alg == "bakery":
        return "bakery" if int(r.bakery_arity) == 0 else "bktree%d" % int(r.bakery_arity)
    return {"tournament": "tour", "reactive": "react"}.get(v, v)


def rob_ratios(t, key_parts):
    """The default (CAND) vs react+g2 and vs the best other variant, per cell and summarized."""
    others = [c for c in t.columns if c != CAND]
    rel = pd.DataFrame(index=t.index)
    rel["/" + G2R] = t[CAND] / t[G2R] if G2R in t.columns else float("nan")
    rel["/best"] = t[CAND] / t[others].max(axis=1)
    rel["best"] = t[others].idxmax(axis=1)
    s = rel.drop(columns="best").groupby(level=key_parts).agg(["min", "median", "max"])
    return rel, s


def robust(d):
    """Phase robust: the default (plain reactive) vs the earlier winners and react+g2.
    Closed-loop parts: throughput (k acq/s), ratios to react+g2 and to the best other
    variant, fairness. Open loop: lock p99 and unserved fraction per offered rate."""
    d = d.copy()
    d["variant"] = d.apply(robust_variant, axis=1)
    d["part"] = d.config.str.split(":").str[-1]
    d["NT"] = d.nodes.astype(str) + "x" + d.threads_per_node.astype(str)
    d["mode"] = d["mode"].replace({"phase1": "P1", "local": "2a"})
    d["think"] = (d.think_ns / 1000).map("{:g}us".format)
    order = [c for c in ("lamport", "tour", "bakery", "bktree2", "tour+g2", G2R, CAND)
             if c in set(d.variant)]
    out = []
    c = d[d.part != "open"]
    c = c.assign(sub=c.part.where(c.part.isin(["locks", "t1"]), "sub"),
                 set=c.part.where(~c.part.isin(["locks", "t1"]), "all"))
    key = ["sub", "NT", "mode", "think", "set", "locks"]
    t = c.pivot_table(index=key, columns="variant", values="achieved_rps", aggfunc="median")
    t = t[[o for o in order if o in t.columns]]
    out.append("closed loop, k acq/s, median over reps\n" + (t / 1e3).round(0).to_string())
    rel, s = rob_ratios(t, ["sub"])
    out.append(CAND + " ratios per cell (best = best other variant)\n" + rel.round(2).to_string())
    out.append(CAND + " ratios by part (min / median / max)\n" + s.round(2).to_string())
    _, s = rob_ratios(t, ["sub", "set"])
    out.append(CAND + " ratios by part and active set\n" + s.round(2).to_string())
    worst = rel.sort_values("/best").head(12)
    out.append("12 worst cells for " + CAND + "\n" + worst.round(2).to_string())
    f = c.pivot_table(index=key, columns="variant", values="node_min_max_ratio", aggfunc="median")
    f = f[[o for o in order if o in f.columns]]
    out.append("node fairness (min/max, median), cells where any variant < 0.85\n"
               + f[(f < 0.85).any(axis=1)].round(2).to_string())
    o = d[d.part == "open"]
    if len(o):
        k = ["locks", "target_rps"]
        a = o.pivot_table(index=k, columns="variant", values="lock_p99", aggfunc="median") / 1e3
        u = o.pivot_table(index=k, columns="variant", values="unserved_frac", aggfunc="median")
        out.append("open loop: lock p99 us (median)\n" + a[[x for x in order if x in a.columns]].round(1).to_string())
        out.append("open loop: unserved fraction (median)\n" + u[[x for x in order if x in u.columns]].round(3).to_string())
    return "\n\n".join(out)


def skew(d):
    """Phase skew: one dominant node (closed loop) with Poisson background traffic, static
    (part dom) or moving every `phase` us (part phase); open loop with a dominant share
    (part open). Closed: the dominant node's throughput (k req/s), reactive's and the
    candidate's ratio to the best variant, background lock p99 (us), and the dominant
    throughput in the first eighth of a phase and in the weakest eighth (1 = even)."""
    d = d.copy()
    d["variant"] = d.apply(robust_variant, axis=1)
    d["part"] = d.config.str.split(":").str[-1]
    d["NT"] = d.nodes.astype(str) + "x" + d.threads_per_node.astype(str)
    d["mode"] = d["mode"].replace({"phase1": "P1", "local": "2a"})
    d["dom_rps"] = d.dom_frac * d.achieved_rps
    bins = d.dom_phase_bins.where(d.dom_phase_bins != "-")
    d["bin0"] = bins.str.split(";").str[0].astype(float)
    d["binmin"] = bins.map(lambda b: min(float(x) for x in b.split(";")) if isinstance(b, str) else float("nan"))
    order = [c for c in ("lamport", "tour", "bakery", "react", "tour+g2", G2R) if c in set(d.variant)]
    out = []
    c = d[d.part != "open"]
    key = ["part", "NT", "mode", "locks", "bg_rate", "phase"]

    def piv(col, scale=1.0, frame=c, k=key):
        t = frame.pivot_table(index=k, columns="variant", values=col, aggfunc="median") / scale
        return t[[o for o in order if o in t.columns]]

    if len(c):
        t = piv("dom_rps")
        out.append("dominant node, k req/s (median over reps)\n" + (t / 1e3).round(0).to_string())
        rel = pd.DataFrame(index=t.index)
        for v in ("react", G2R):
            if v in t.columns:
                others = [o for o in t.columns if o != v]
                rel[v + "/best"] = t[v] / t[others].max(axis=1)
        rel["best"] = t.idxmax(axis=1)
        out.append("ratios to the best other variant\n" + rel.round(2).to_string())
        s = rel.drop(columns="best").groupby(level=["part", "mode"]).agg(["min", "median", "max"])
        out.append("ratios by part and mode (min / median / max)\n" + s.round(2).to_string())
        out.append("background lock p99, us (median)\n" + piv("bg_lock_p99", 1e3).round(0).to_string())
        ph = c[c.part == "phase"]
        if len(ph):
            out.append("phase: dominant throughput in the first eighth of a phase (1 = even)\n"
                       + piv("bin0", frame=ph).round(2).to_string())
            out.append("phase: weakest eighth of a phase\n" + piv("binmin", frame=ph).round(2).to_string())
    o = d[d.part == "open"]
    if len(o):
        k = ["target_rps", "skew", "phase"]
        out.append("open: dominant lock p99, us (median)\n" + piv("dom_lock_p99", 1e3, o, k).round(1).to_string())
        out.append("open: background lock p99, us (median)\n" + piv("bg_lock_p99", 1e3, o, k).round(1).to_string())
        out.append("open: unserved fraction (median)\n" + piv("unserved_frac", 1.0, o, k).round(3).to_string())
    return "\n\n".join(out)


def kvprobe(d):
    """Phase kvprobe: reactive with and without the re-probe in the KV store's open loop.
    Per offered rate and variant (the react suffix after the +l rule): lock and op p99
    (us), unserved fraction, mode switches, probes and lost probes per run, bakery share
    (medians over reps)."""
    d = d.copy()
    d["variant"] = d.react.astype(str).str.replace(r"^12:4:64\+t128:75\+b16\+k16\+l110", "", regex=True)
    d.loc[d.variant == "+f8", "variant"] = "default"
    out = []
    for col, scale, fmt, name in (("lock_p99", 1e3, 1, "lock p99, us"), ("op_p99", 1e3, 1, "op p99, us"),
                                  ("unserved_frac", 1, 3, "unserved fraction"),
                                  ("mode_switches", 1, 0, "mode switches per run"),
                                  ("react_l_reprobes", 1, 0, "re-probes per run"),
                                  ("react_l_lost", 1, 0, "lost re-probes per run"),
                                  ("bakery_acq_frac", 1, 3, "bakery share of global acquisitions")):
        if col not in d.columns:
            continue
        t = d.pivot_table(index="target_rps", columns="variant", values=col, aggfunc="median") / scale
        out.append(name + " (median)\n" + t.round(fmt).to_string())
    if d.errors.max() > 0:
        out.append("!!! %d runs with KV check errors" % (d.errors > 0).sum())
    return "\n\n".join(out)


def domp1(d):
    """Phase domp1: Phase 1, one lock, a dominant node and background traffic. The
    dominant node's throughput (k req/s) per variant, background lock p99 (us), and the
    reactive variants' diagnostics: mode shares, mean acquisition time per mode (us),
    +l evaluations and switches, probes (bakery -> tournament on the contention count)."""
    d = d.copy()
    d["NT"] = d.nodes.astype(str) + "x" + d.threads_per_node.astype(str)
    d["variant"] = d.alg.where(d.alg != "reactive", "react " + d.react.astype(str))
    d["dom"] = d.dom_frac * d.achieved_rps / 1e3
    k = ["NT", "bg_rate"]
    out = ["dominant node, k req/s (median)\n" + d.pivot_table(index=k, columns="variant", values="dom", aggfunc="median").round(0).to_string(),
           "background lock p99, us (median)\n" + (d.pivot_table(index=k, columns="variant", values="bg_lock_p99", aggfunc="median") / 1e3).round(0).to_string()]
    r = d[d.alg == "reactive"]
    g = r.groupby(k + ["variant", "rep"]).agg(dom=("dom", "first"), tour=("react_tour_frac", "first"), bak=("react_bak_frac", "first"),
        tour_us=("react_t_ns", lambda x: x.iloc[0] / 1e3), bak_us=("react_bak_ns", lambda x: x.iloc[0] / 1e3),
        evals=("react_l_evals", "first"), to_bak=("react_l_to_bak", "first"), to_tour=("react_l_to_tour", "first"),
        probes=("react_probe_up", "first"), switches=("react_switches", "first"),
        **({"reprobes": ("react_l_reprobes", "first")} if "react_l_reprobes" in d else {}))
    out.append("reactive diagnostics per run\n" + g.round(3).to_string())
    return "\n\n".join(out)


def app_variant(opts):
    """Label an apps row by its library options."""
    o = opts.strip('"').split()
    if o == ["plain"]:
        return "plain"
    if "--real" in o:
        return "real"
    alg = o[o.index("-a") + 1]
    alg = {"tournament": "tour", "reactive": "react"}.get(alg, alg)
    if "--hot" in o:
        alg += "+g2"
    elif "--retain" in o:
        alg += "+g1"
    if "--keep" in o:
        alg += "+keep"
    if "--cond" in o and o[o.index("--cond") + 1] == "litl":
        alg += "+litl"
    if "--barrier" in o and o[o.index("--barrier") + 1] == "real":
        alg += "+realbar"
    return alg


def apps(d):
    """Phase apps: SPLASH-2x / PARSEC through the interposition library. Run time after the
    library's setup (run_s; plain: whole process), median over reps, per nodes x
    threads and app; slowdown against real pthread mutexes with the same thread
    placement (real = 1.00), best lock, reactive / react+g2 against it."""
    d = d.copy()
    d["variant"] = d.opts.map(app_variant)
    d["NT"] = d.config.str.split(":").str[-1]
    d["t"] = d.run_s.where(d.variant != "plain", d.secs)
    d["mode"] = d["mode"].fillna("-").replace({"phase1": "P1", "local": "2a"})
    d.loc[d.variant.isin(["plain", "real"]), "mode"] = "-"
    bad = d[d.rc != 0]
    out = []
    if len(bad):
        out.append("FAILED runs (rc != 0)\n" + bad[["NT", "app", "variant", "mode", "rc"]].to_string())
    d = d[d.rc == 0]
    t = d.pivot_table(index=["NT", "app"], columns=["mode", "variant"], values="t", aggfunc="median")
    out.append("run time, s (median over reps)\n" + t.round(3).to_string())
    real = t[("-", "real")]
    rel = t.div(real, axis=0)
    out.append("slowdown against real pthread mutexes, same thread placement\n" + rel.round(2).to_string())
    for m in ("P1", "2a"):
        if m not in t.columns.get_level_values(0):
            continue
        tm = t[m]
        r = pd.DataFrame(index=tm.index)
        locks = [c for c in tm.columns if "react" not in c and "+g" not in c]
        if locks:
            r["best"] = tm[locks].idxmin(axis=1)
        for v in ("react", "tour+g1", "tour+g2", "react+g1", "react+g2", "react+keep"):
            if v in tm.columns and locks:
                r[v + "/best"] = (tm[locks].min(axis=1) / tm[v]).round(2)
        # g2 against the same lock without it (time ratio, > 1 = g2 faster)
        for v, g in (("tour", "g1"), ("tour", "g2"), ("react", "g1"), ("react", "g2"),
                     ("react", "keep"), ("tour", "keep"), ("bakery", "keep")):
            if v in tm.columns and v + "+" + g in tm.columns:
                r[v + ":" + g] = (tm[v] / tm[v + "+" + g]).round(2)
        out.append(f"{m}: best fixed lock, the adaptive and g2 variants against it (time ratio, 1 = as fast;"
                   " X:g = X's time / X+g's, > 1 = g faster)\n" + r.to_string())
    a = d[~d.variant.isin(["plain", "real"])]
    rate = a.assign(rate=a.acquires / a.t).pivot_table(index=["NT", "app"], columns="mode", values="rate", aggfunc="median")
    out.append("lock acquisitions per second of run time (median over variants)\n" + (rate / 1e3).round(0).to_string())
    return "\n\n".join(out)


def bkhost(d):
    """Phase bkhost: flat bakery vs trees. Part open: lock p50 / p99 (us), unserved
    fraction and achieved rate by offered rate. Part lat: closed-loop k acq/s by injected
    latency, and flat / best tree."""
    d = d.copy()
    d["part"] = d.config.str.split(":").str[-1]
    d["NT"] = d.nodes.astype(str) + "x" + d.threads_per_node.astype(str)
    d["variant"] = d.alg.replace({"tournament": "tour", "reactive": "react"})
    b = d.alg == "bakery"
    d.loc[b, "variant"] = d[b].bakery_arity.astype(int).map(lambda k: "flat" if k == 0 else "K%d" % k)
    order = ["flat", "K2", "K4", "K8", "tour", "lamport", "react"]
    cols = lambda t: t[[c for c in order if c in t.columns]]
    out = []
    o = d[d.part == "open"]
    if len(o):
        k = ["NT", "locks", "target_rps"]
        for col, name, sc, nd in (("lock_p50", "lock p50 us", 1e3, 2), ("lock_p99", "lock p99 us", 1e3, 1),
                                  ("unserved_frac", "unserved fraction", 1, 3),
                                  ("achieved_rps", "achieved k/s", 1e3, 0)):
            t = o.pivot_table(index=k, columns="variant", values=col, aggfunc="median") / sc
            out.append("open loop (2a): " + name + " (median)\n" + cols(t).round(nd).to_string())
    c = d[d.part == "lat"]
    if len(c):
        k = ["NT", "locks", "dev_lat_ns"]
        t = cols(c.pivot_table(index=k, columns="variant", values="achieved_rps", aggfunc="median"))
        out.append("closed loop (2a) by injected latency: k acq/s (median)\n" + (t / 1e3).round(0).to_string())
        trees = [x for x in t.columns if x.startswith("K")]
        r = pd.DataFrame(index=t.index)
        if trees:
            r["flat/besttree"] = t["flat"] / t[trees].max(axis=1)
        for ref in ("tour", "lamport"):
            if ref in t.columns:
                r["flat/" + ref] = t["flat"] / t[ref]
        out.append("ratios\n" + r.round(2).to_string())
        f = cols(c.pivot_table(index=k, columns="variant", values="node_min_max_ratio", aggfunc="median"))
        out.append("node fairness (min/max, median)\n" + f.round(2).to_string())
    return "\n\n".join(out)


def r3_label(r):
    """react3 / kvreact3 variant: reactive [+g2] [+k[+l][+f]], or the fixed reference."""
    if r.alg == "reactive":
        hot = str(getattr(r, "hot", "-"))
        sfx = "".join("+" + t[0] for t in str(r.react).split("+")[1:] if t[:1] in ("k", "l", "f"))
        return "react" + ("+g2" if hot not in ("-", "0", "nan", "off") else "") + sfx
    if r.alg == "bakery":
        return "bakery"
    if r.alg == "map":
        return "lamport" if r.tournament_locks == 0 else "top%d" % r.tournament_locks
    return {"tournament": "tour"}.get(r.alg, r.alg)


def r3_tables(d, key, refs, unit, extra):
    have = set(d.variant)
    rx = sorted((v for v in have if v.startswith("react")), key=lambda v: ("+g2" in v, len(v), v))
    order = [c for c in ("lamport", "top16", "tour", "bakery") if c in have] + rx
    t = d.pivot_table(index=key, columns="variant", values="achieved_rps", aggfunc="median")[order]
    out = [unit + ", median over reps\n" + (t / 1e3).round(0).to_string()]
    rel, sm = rup_table(t, [x for x in refs if x in t.columns], key)
    out.append("ratio to the best fixed lock (" + " / ".join(refs) + ")\n" + rel.round(2).to_string())
    out.append("summary over cells\n" + sm.round(2).to_string())
    k = pd.DataFrame(index=t.index)
    for v in rx:
        base = "react+g2" if "+g2" in v else "react"
        if v != base and base in t.columns:
            k[v + " / " + base] = t[v] / t[base]
    out.append("bakery-mode variants against the same lock without them\n" + k.round(2).to_string()
               + "\n\nsummary\n" + k.agg(["min", "median", "max"]).round(2).to_string())
    f = d.pivot_table(index=key, columns="variant", values="node_min_max_ratio", aggfunc="median")[order]
    out.append("node fairness (min/max, median)\n" + f.round(2).to_string())
    rx = d[d.alg == "reactive"]
    for col, title in extra:
        if col in rx.columns:
            out.append(title + "\n" + rx.pivot_table(index=key, columns="variant", values=col,
                                                     aggfunc="median").round(2).to_string())
    return out


def react3(d):
    """Phase react3: reactive / react+g2 with and without the bakery mode (+k[+l][+f])."""
    d = d.copy()
    d["variant"] = d.apply(r3_label, axis=1)
    d["NT"] = d.nodes.astype(str) + "x" + d.threads_per_node.astype(str)
    d["mode"] = d["mode"].replace({"phase1": "P1", "local": "2a"})
    return "\n\n".join(r3_tables(d, ["NT", "mode", "locks"], ["lamport", "tour", "bakery"], "k acq/s",
                                  (("react_bak_frac", "share of global acquisitions in bakery mode"),
                                   ("react_tour_frac", "share in tournament mode"),
                                   ("react_switches", "mode switches per run"))))


def kvreact3(d):
    """Phase kvreact3: the same in the KV store."""
    d = d.copy()
    d["variant"] = d.apply(r3_label, axis=1)
    d["NT"] = d.nodes.astype(str) + "x" + d.threads_per_node.astype(str)
    d["keys"] = d.apply(lambda r: ("uniform" if r.dist == "uniform" else "zipf")
                        + ("+aff%.1f" % r.affinity if r.affinity > 0 else "")
                        + ("+share" + str(r.share) if str(r.share) not in ("1:adj", "nan", "-") else ""),
                        axis=1)
    out = r3_tables(d, ["NT", "keys", "locks"], ["lamport", "top16", "bakery"], "k ops/s",
                    (("bakery_acq_frac", "share of global acquisitions on the bakery"),
                     ("tournament_acq_frac", "share on the tournament"),
                     ("mode_switches", "mode switches per run")))
    if d.errors.max() > 0:
        out.append("!!! %d runs with KV check errors" % (d.errors > 0).sum())
    return "\n\n".join(out)


def kvrobust(d):
    """Phase kvrobust: the default (plain reactive) in the KV store vs the Lamport map,
    the 16-hottest map (plain and on g1+g2), the bakery and react+g2."""
    d = d.copy()
    d["variant"] = d.apply(kvg2_variant, axis=1).replace({"reactive+g2_k%s" % k: G2R for k in range(2, 33)})
    d["variant"] = d.variant.replace({"reactive": "react"})
    d.loc[d.alg == "bakery", "variant"] = "bakery"
    d["variant"] = d.variant.str.replace(r"^top16\+g2_k\d+$", "top16+g2", regex=True)
    d["NT"] = d.nodes.astype(str) + "x" + d.threads_per_node.astype(str)
    d["keys"] = d.apply(lambda r: ("uniform" if r.dist == "uniform" else "zipf")
                        + ("+aff%.1f" % r.affinity if r.affinity > 0 else "")
                        + ("+share" + str(r.share) if str(r.share) not in ("1:adj", "nan") else ""),
                        axis=1)
    d["part"] = d.config.str.split(":").str[-1]
    order = [c for c in ("lamport", "top16", "bakery", "top16+g2", G2R, CAND) if c in set(d.variant)]
    out = []
    c = d[d.part != "open"]
    key = ["NT", "workload", "keys", "locks"]
    t = c.pivot_table(index=key, columns="variant", values="achieved_rps", aggfunc="median")[order]
    out.append("k ops/s, median over reps\n" + (t / 1e3).round(0).to_string())
    rel, s = rob_ratios(t, ["NT"])
    out.append(CAND + " ratios per cell (best = best other variant)\n" + rel.round(2).to_string())
    out.append(CAND + " ratios by NT (min / median / max)\n" + s.round(2).to_string())
    f = c.pivot_table(index=key, columns="variant", values="node_min_max_ratio", aggfunc="median")[order]
    out.append("node fairness (min/max, median)\n" + f.round(2).to_string())
    o = d[d.part == "open"]
    if len(o):
        a = o.pivot_table(index="target_rps", columns="variant", values="op_p99", aggfunc="median") / 1e3
        u = o.pivot_table(index="target_rps", columns="variant", values="unserved_frac", aggfunc="median")
        out.append("open loop (Zipf 0.99, L=1024): op p99 us\n" + a.round(1).to_string())
        out.append("open loop: unserved fraction\n" + u.round(3).to_string())
    if d.errors.max() > 0:
        out.append("!!! %d runs with KV check errors" % (d.errors > 0).sum())
    return "\n\n".join(out)


KEEP_DEFAULT = "poll1/lease200/noholder/sibling"


def keep_label(desc):
    """+keep, or +keep[...] naming the options that differ from KEEP_DEFAULT."""
    desc = str(desc)
    if desc in ("-", "nan"):
        return ""
    parts, dflt = desc.split("/"), KEEP_DEFAULT.split("/")
    diffs = [p for p, q in zip(parts, dflt) if p != q] + parts[len(dflt):]
    return "+keep" + ("[" + ",".join(diffs) + "]" if diffs else "")


def keep_variants(t, fair, key_parts):
    """Every react+keep variant against plain reactive: throughput ratio and fairness,
    median per part."""
    ks = [c for c in t.columns if c.startswith("react+keep")]
    if len(ks) < 2:
        return None
    r = pd.DataFrame({k: t[k] / t["react"] for k in ks})
    f = fair[[c for c in ["react"] + ks if c in fair.columns]]
    return ("react+keep variants / react (median by part)\n"
            + r.groupby(level=key_parts).median().round(2).to_string()
            + "\n\nnode fairness (min/max): median and min by part\n"
            + f.groupby(level=key_parts).agg(["median", "min"]).round(2).to_string())


def keep_ratios(t, key_parts, cand="react+keep"):
    """cand vs plain reactive (> 1 = keep faster) and vs the best variant without keep."""
    rel = pd.DataFrame(index=t.index)
    rel["/react"] = t[cand] / t["react"]
    nokeep = [c for c in t.columns if "+keep" not in c]
    rel["/best_nokeep"] = t[cand] / t[nokeep].max(axis=1)
    rel["/best"] = t[cand] / t.drop(columns=cand).max(axis=1)
    rel["best"] = t.drop(columns=cand).idxmax(axis=1)
    s = rel.drop(columns="best").groupby(level=key_parts).agg(["min", "median", "max"])
    return rel, s


def keep(d):
    """Phase keep: reactive+keep in the microbenchmark (2a) against plain reactive, the
    fixed locks and their +keep variants. Closed loop: k acq/s and ratios per part;
    open loop: lock p99 and unserved fraction."""
    d = d.copy()
    d["variant"] = d.alg.map({"tournament": "tour", "reactive": "react"}).fillna(d.alg)
    d["variant"] += d["keep"].map(keep_label)
    d["part"] = d.config.str.split(":").str[-1]
    d["NT"] = d.nodes.astype(str) + "x" + d.threads_per_node.astype(str)
    d["think"] = (d.think_ns / 1000).map("{:g}us".format)
    order = [c for c in ("lamport", "tour", "bakery", "react", "tour+keep", "bakery+keep", "react+keep")
             if c in set(d.variant)] + sorted(v for v in set(d.variant) if v.startswith("react+keep["))
    out = []
    c = d[d.part != "open"]
    c = c.assign(sub=c.part.where(c.part == "locks", "sub"))
    key = ["sub", "part", "NT", "think", "locks"]
    t = c.pivot_table(index=key, columns="variant", values="achieved_rps", aggfunc="median")
    t = t[[o for o in order if o in t.columns]]
    out.append("closed loop, k acq/s, median over reps\n" + (t / 1e3).round(0).to_string())
    rel, s = keep_ratios(t, ["sub", "part"])
    out.append("react+keep ratios per cell\n" + rel.round(2).to_string())
    out.append("react+keep ratios by part (min / median / max)\n" + s.round(2).to_string())
    h = c[c.variant == "react+keep"].pivot_table(index=key, values=["keep_hit_frac", "keep_want_revokes_per_acq", "keep_lease_revokes_per_acq"], aggfunc="median")
    out.append("react+keep counters (per acquisition)\n" + h.round(4).to_string())
    f = c.pivot_table(index=key, columns="variant", values="node_min_max_ratio", aggfunc="median")
    f = f[[o for o in order if o in f.columns]]
    kv = keep_variants(t, f, ["sub", "part"])
    if kv:
        out.append(kv)
    out.append("node fairness (min/max, median), cells where any variant < 0.85\n"
               + f[(f < 0.85).any(axis=1)].round(2).to_string())
    o = d[d.part == "open"]
    if len(o):
        k = ["locks", "target_rps"]
        a = o.pivot_table(index=k, columns="variant", values="lock_p99", aggfunc="median") / 1e3
        u = o.pivot_table(index=k, columns="variant", values="unserved_frac", aggfunc="median")
        out.append("open loop: lock p99 us (median)\n" + a[[x for x in order if x in a.columns]].round(1).to_string())
        out.append("open loop: unserved fraction (median)\n" + u[[x for x in order if x in u.columns]].round(3).to_string())
    return "\n\n".join(out)


def kvkeep(d):
    """Phase kvkeep: reactive+keep in the KV store against plain reactive, the Lamport and
    16-hottest maps, the bakery and bakery+keep."""
    d = d.copy()
    d["variant"] = d.apply(kvg2_variant, axis=1).replace({"reactive": "react"})
    d.loc[d.alg == "bakery", "variant"] = "bakery"
    d["variant"] += d["keep"].map(keep_label)
    d["NT"] = d.nodes.astype(str) + "x" + d.threads_per_node.astype(str)
    d["keys"] = d.apply(lambda r: ("uniform" if r.dist == "uniform" else "zipf")
                        + ("+aff%.1f" % r.affinity if r.affinity > 0 else "")
                        + ("+share" + str(r.share) if str(r.share) not in ("1:adj", "nan") else ""),
                        axis=1)
    d["part"] = d.config.str.split(":").str[-1]
    order = [c for c in ("lamport", "top16", "bakery", "react", "bakery+keep", "react+keep") if c in set(d.variant)] \
        + sorted(v for v in set(d.variant) if v.startswith("react+keep["))
    out = []
    c = d[d.part != "open"]
    key = ["NT", "workload", "keys", "locks"]
    t = c.pivot_table(index=key, columns="variant", values="achieved_rps", aggfunc="median")[order]
    out.append("k ops/s, median over reps\n" + (t / 1e3).round(0).to_string())
    rel, s = keep_ratios(t, ["NT"])
    out.append("react+keep ratios per cell\n" + rel.round(2).to_string())
    out.append("react+keep ratios by NT (min / median / max)\n" + s.round(2).to_string())
    h = c[c.variant == "react+keep"].pivot_table(index=key, values=["keep_hit_frac", "keep_want_revokes_per_acq", "local_handoff_frac"], aggfunc="median")
    out.append("react+keep counters\n" + h.round(4).to_string())
    f = c.pivot_table(index=key, columns="variant", values="node_min_max_ratio", aggfunc="median")[order]
    kv = keep_variants(t, f, ["NT"])
    if kv:
        out.append(kv)
    out.append("node fairness (min/max, median)\n" + f.round(2).to_string())
    o = d[d.part == "open"]
    if len(o):
        a = o.pivot_table(index="target_rps", columns="variant", values="op_p99", aggfunc="median") / 1e3
        u = o.pivot_table(index="target_rps", columns="variant", values="unserved_frac", aggfunc="median")
        out.append("open loop (Zipf 0.99, L=1024): op p99 us\n" + a.round(1).to_string())
        out.append("open loop: unserved fraction\n" + u.round(3).to_string())
    if d.errors.max() > 0:
        out.append("!!! %d runs with KV check errors" % (d.errors > 0).sum())
    return "\n\n".join(out)


def rup_table(t, refs, key):
    """Each reactive threshold's ratio to the best reference, per cell and summarized."""
    best = t[refs].max(axis=1)
    rel = t[[c for c in t.columns if c not in refs]].div(best, axis=0)
    rel["best_ref"] = t[refs].idxmax(axis=1)
    s = rel.drop(columns="best_ref").agg(["min", "median", "max"]).T
    s["cells<0.9"] = (rel.drop(columns="best_ref") < 0.9).sum()
    return rel, s


def reactup(d):
    """Phase reactup: reactive's up rule (bit count vs cost-weighted) at each threshold,
    against Lamport and the tournament (robust's locks cells)."""
    d = d.copy()
    d["variant"] = d.apply(lambda r: "react " + str(r.react) if r.alg == "reactive"
                           else {"tournament": "tour"}.get(r.alg, r.alg), axis=1)
    d["NT"] = d.nodes.astype(str) + "x" + d.threads_per_node.astype(str)
    d["mode"] = d["mode"].replace({"phase1": "P1", "local": "2a"})
    key = ["NT", "mode", "locks"]
    t = d.pivot_table(index=key, columns="variant", values="achieved_rps", aggfunc="median")
    out = ["k acq/s, median over reps\n" + (t / 1e3).round(0).to_string()]
    rel, s = rup_table(t, ["lamport", "tour"], key)
    out.append("ratio to the best of Lamport / tournament\n" + rel.round(2).to_string())
    out.append("summary over cells\n" + s.round(2).to_string())
    f = d.pivot_table(index=key, columns="variant", values="node_min_max_ratio", aggfunc="median")
    out.append("node fairness (min/max, median)\n" + f.round(2).to_string())
    r = d[d.alg == "reactive"]
    sw = r.pivot_table(index=key, columns="variant", values="react_switches", aggfunc="median")
    out.append("mode switches per run (median)\n" + sw.round(0).to_string())
    ff = r.pivot_table(index=key, columns="variant", values="fast_frac", aggfunc="median")
    out.append("Lamport fast-path share of acquisitions (~ time in Lamport mode)\n" + ff.round(2).to_string())
    if "react_tour_ns" in r.columns and (r.react_tour_ns > 0).any():
        lt = r[r.react.astype(str).str.contains(r"\+t")]
        for col, title in (("react_lam_slow_ns", "latency trigger: Lamport slow time per Lamport-mode acquisition (ns, median)"),
                           ("react_tour_ns", "latency trigger: tournament acquisition time (ns, median)")):
            p = lt.pivot_table(index=key, columns="variant", values=col, aggfunc="median")
            out.append(title + "\n" + p.round(0).to_string())
    return "\n\n".join(out)


def kvreactup(d):
    """Phase kvreactup: the same in the KV store, against the Lamport and 16-hottest maps."""
    d = d.copy()
    d["variant"] = d.apply(lambda r: "react " + str(r.react) if r.alg == "reactive"
                           else ("lamport" if r.tournament_locks == 0 else "top%d" % r.tournament_locks), axis=1)
    d["NT"] = d.nodes.astype(str) + "x" + d.threads_per_node.astype(str)
    d["keys"] = d.apply(lambda r: ("uniform" if r.dist == "uniform" else "zipf")
                        + ("+aff%.1f" % r.affinity if r.affinity > 0 else "")
                        + ("+share" + str(r.share) if str(r.share) not in ("1:adj", "nan") else ""),
                        axis=1)
    key = ["NT", "keys", "locks"]
    t = d.pivot_table(index=key, columns="variant", values="achieved_rps", aggfunc="median")
    out = ["k ops/s, median over reps\n" + (t / 1e3).round(0).to_string()]
    refs = [c for c in ("lamport", "top16") if c in t.columns]
    rel, s = rup_table(t, refs, key)
    out.append("ratio to the best of the Lamport map / 16-hottest map\n" + rel.round(2).to_string())
    out.append("summary over cells\n" + s.round(2).to_string())
    f = d.pivot_table(index=key, columns="variant", values="node_min_max_ratio", aggfunc="median")
    out.append("node fairness (min/max, median)\n" + f.round(2).to_string())
    r = d[d.alg == "reactive"]
    out.append("tournament share of global acquisitions (median)\n" + r.pivot_table(
        index=key, columns="variant", values="tournament_acq_frac", aggfunc="median").round(2).to_string())
    out.append("mode switches per run (median)\n" + r.pivot_table(
        index=key, columns="variant", values="mode_switches", aggfunc="median").round(0).to_string())
    if d.errors.max() > 0:
        out.append("!!! %d runs with KV check errors" % (d.errors > 0).sum())
    return "\n\n".join(out)


def kv(d):
    """Phase kv: one table per part (config column <cfg>:<part>)."""
    d = d.copy()
    d["part"] = d.config.str.split(":").str[1]
    d["variant"] = d.apply(lambda r: "server-chain" if r.alg == "server"
                           else "all-lamport" if r.tournament_locks == 0
                           else "all-tournament" if r.tournament_locks == r.locks
                           else "top%d-tournament" % r.tournament_locks, axis=1)
    d["dist"] = d.apply(lambda r: "uniform" if r.dist == "uniform" else "zipf%.2f" % r.theta, axis=1)

    def agg(g):
        r = g.agg(thr=("achieved_rps", "median"), p99=("lock_p99", "median"),
                  fair=("node_min_max_ratio", "median"), err=("errors", "max"))
        r["thr"] = (r.thr / 1e3).round(0)
        r["p99"] = (r.p99 / 1e3).round(1)
        return r

    out = []
    p = d[d.part == "map"]
    if len(p):
        out.append("map (closed loop): k ops/s, lock p99 us, fairness\n"
                   + agg(p.groupby(["workload", "locks", "variant"])).to_string())
    p = d[d.part == "skew"]
    if len(p):
        r = agg(p.groupby(["dist", "affinity", "variant"]))[["thr", "p99", "fair"]]
        out.append("skew x affinity (L=1024, A):\n" + r.unstack("variant").to_string())
    p = d[d.part == "data"]
    if len(p):
        out.append("data maintenance (all tournament):\n"
                   + agg(p.groupby(["locks", "data"])).to_string())
    p = d[d.part == "open"]
    if len(p):
        r = p.groupby(["target_rps", "variant"]).agg(
            ach=("achieved_rps", "median"), unserved=("unserved_frac", "median"),
            p50=("lock_p50", "median"), p99=("lock_p99", "median"), op99=("op_p99", "median"))
        r["ach"] = (r.ach / 1e3).round(0)
        for k in ("p50", "p99", "op99"):
            r[k] = (r[k] / 1e3).round(2)
        out.append("open loop (L=1024, A, Zipf 0.99): k/s, lock p50/p99 and op p99 in us\n"
                   + r.to_string())
    if d.errors.max() > 0:
        out.append("!!! %d runs with KV check errors" % (d.errors > 0).sum())
    return "\n\n".join(out)


EXTRA = {
    "p1": ["fast_frac", "lock_p99"],
    "2a": ["local_handoff_frac"],
    "2b": ["global_handoff_frac", "owner_polls_per_acq", "lock_p99"],
    "own": ["owner_polls_per_acq", "grant_polls_per_acq"],
    "locks": ["fast_frac", "lock_p99"],
    "ho": ["lock_p99", "missed_announce_per_acq", "gate_entries_per_acq"],
}


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    root = sys.argv[1]
    phases = sys.argv[2:] or ["p1", "abl", "2a", "2b", "own", "ho", "locks", "base", "open", "dram",
                              "conc", "open2b", "mt", "kv", "kvreact", "kviso", "kvbase", "klayout", "kstride", "kfix", "g1bound", "g1", "g2bound", "g2bypass", "g2", "g2grp", "kvg2", "robust", "kvrobust", "reactup", "kvreactup", "bkhost", "react3", "kvreact3", "skew", "apps", "domp1", "kvprobe", "keep", "kvkeep"]
    for ph in phases:
        f = os.path.join(root, ph + ".csv")
        if not os.path.exists(f):
            continue
        d = pd.read_csv(f)
        print(f"=== {ph} ({len(d)} rows)")
        if ph == "own":
            d["config"] = d.config + "/" + d["wait"]
        if ph == "ho":
            d["config"] = d["mode"] + "/" + d["ho_opts"]
        if ph == "open":
            print(open_loop(d).to_string())
        elif ph == "conc":
            print(conc(d).to_string())
        elif ph == "open2b":
            print(open2b(d))
        elif ph == "mt":
            print(mt(d))
        elif ph == "kv":
            print(kv(d))
        elif ph == "kvreact":
            print(kvreact(d))
        elif ph == "g2grp":
            print(g2grp(d))
        elif ph == "kvg2":
            print(kvg2(d))
        elif ph == "reactup":
            print(reactup(d))
        elif ph == "kvreactup":
            print(kvreactup(d))
        elif ph == "robust":
            print(robust(d))
        elif ph == "kvrobust":
            print(kvrobust(d))
        elif ph == "react3":
            print(react3(d))
        elif ph == "kvreact3":
            print(kvreact3(d))
        elif ph == "bkhost":
            print(bkhost(d))
        elif ph == "skew":
            print(skew(d))
        elif ph == "apps":
            print(apps(d))
        elif ph == "domp1":
            print(domp1(d))
        elif ph == "kvprobe":
            print(kvprobe(d))
        elif ph == "keep":
            print(keep(d))
        elif ph == "kvkeep":
            print(kvkeep(d))
        elif ph == "kviso":
            print(kviso(d))
        elif ph == "kvbase":
            print(kvbase(d))
        elif ph == "klayout":
            print(klayout(d))
        elif ph == "kstride":
            print(kstride(d))
        elif ph == "kfix":
            print(kfix(d))
        elif ph in ("g1", "g1bound", "g2"):
            print(g1(d))
        elif ph == "g2bound":
            print(g2bound(d))
        elif ph == "g2bypass":
            print(g2bypass(d))
        else:
            print(closed(d, EXTRA.get(ph, ())).to_string())
        print()
    err = os.path.join(root, "errors.log")
    if os.path.exists(err) and os.path.getsize(err):
        print(f"!!! {err} is not empty")


if __name__ == "__main__":
    main()
