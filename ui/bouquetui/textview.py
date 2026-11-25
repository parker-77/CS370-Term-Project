"""Plain-text views of a snapshot (bouquetctl output)."""


def duration(s):
    if s is None:
        return "-"
    s = int(s)
    if s < 60:
        return "%ds" % s
    if s < 3600:
        return "%dm%02ds" % divmod(s, 60)
    if s < 86400:
        return "%dh%02dm" % (s // 3600, s % 3600 // 60)
    return "%dd%02dh" % (s // 86400, s % 86400 // 3600)


def age(rec):
    """Exact (CLOCK_MONOTONIC, same boot) or "~" approximate (wall clock)."""
    return ("" if rec["age_exact"] else "~") + duration(rec["age_s"])


def mb(kb):
    return "-" if kb is None else "%.1f MB" % (kb / 1024.0)


def source_line(snap):
    src = snap["source"]
    label = "live" if src["live"] else "NOT the live log: may be replayed or synthetic"
    return "data: %s (%s)" % (src["data_dir"], label)


def header(title, snap):
    return "%s   %s   %s" % (title, snap["generated"]["time"], source_line(snap))


def core_line(core):
    if core["state"] == "UNKNOWN":
        return "core     UNKNOWN   %s" % core["why"]
    text = "%s %s (%s)" % (core["unit"], core["active_state"], core["sub_state"])
    if core["for_s"] is not None:
        text += " for %s" % duration(core["for_s"])
    if core["main_pid"]:
        text += ", pid %d" % core["main_pid"]
    if core["n_restarts"] is not None:
        text += ", systemd restarts %d" % core["n_restarts"]
    return "core     %-9s %s" % (core["state"], text)


def status(snap):
    o = snap["overall"]
    lines = [header("Bouquet box: %s" % o["state"], snap)]
    lines += ["  - %s" % r for r in o["reasons"]]
    lines.append(core_line(snap["core"]))
    lines.append("daemons  " + " | ".join("%s %s" % (d["name"], d["state"]) for d in snap["daemons"]))
    for i, s in enumerate(snap["sensors"]):
        lines.append("%s %-6s %-8s %s" % ("sensors " if i == 0 else "        ", s["name"], s["state"], s["detail"]))
    log = snap["log"]
    if log["error"]:
        lines.append("log      cannot read: %s" % log["error"])
    else:
        lines.append("log      %d records read%s, newest seq %s, %d damaged, %d gaps"
                     % (log["records"], " (limit reached)" if log["limited"] else "",
                        log["newest_seq"], log["damaged"], log["gaps"]))
    v = snap["last_verdict"]
    if v:
        lines.append("verdict  %s (%s ago, log seq %d)" % (v["detail"], age(v), v["seq"]))
    return "\n".join(lines) + "\n"


def events(rows, snap):
    if not rows:
        return "no matching records in the newest %d records read\n" % snap["log"]["max_records"]
    lines = ["%-19s %-8s %-5s %-6s %-13s %s" % ("TIME", "AGE", "BOOT", "SEQ", "TYPE", "DETAIL")]
    for r in rows:
        lines.append("%-19s %-8s %-5d %-6d %-13s %s%s" % (r["time"], age(r), r["boot"], r["seq"], r["type"],
                                                          r["detail"], "  !" if r["alert"] else ""))
    return "\n".join(lines) + "\n"


def health(snap):
    lines = [header("Bouquet box health", snap),
             "%-9s %-11s %-6s %-8s %-9s %-4s %s" % ("process", "state", "pid", "up", "rss", "fds", "cpu")]
    for d in [snap["core"]["proc"]] + snap["daemons"]:
        lines.append("%-9s %-11s %-6s %-8s %-9s %-4s %s" % (
            d["name"], d["state"], d["pid"] or "-", duration(d["uptime_s"]), mb(d["rss_kb"]),
            "n/a" if d["pid"] and d["fds"] is None else (d["fds"] if d["fds"] is not None else "-"),
            "-" if d["cpu_s"] is None else "%.2f s" % d["cpu_s"]))
    core = snap["core"]
    lines.append("systemd   %s restarts: %s" % (core["unit"], "?" if core["n_restarts"] is None else core["n_restarts"]))
    log = snap["log"]
    if log["error"]:
        lines.append("log       cannot read: %s" % log["error"])
    else:
        lines.append("log       %d segments, %.1f KB; read %d records%s; newest seq %s"
                     % (log["segments"], log["bytes"] / 1024.0, log["records"],
                        " (limit %d reached)" % log["max_records"] if log["limited"] else " (all)",
                        log["newest_seq"]))
        lines.append("          damaged %d, gaps %d (%d events lost), recoveries %d, ignored tail bytes %d"
                     % (log["damaged"], log["gaps"], log["lost"], log["recoveries"], log["tail_bytes"]))
    boot = snap["boot"]
    lines.append("boot      %s" % ("counter %d (logd has run this boot)" % boot["counter"]
                                   if boot["counter"] is not None else "unknown: %s" % boot["note"]))
    dk = snap["disk"]
    lines.append("disk      %s" % ("cannot read: %s" % dk["error"] if dk["error"] else
                                   "%s: %.1f%% used, %.1f MB free of %.1f MB" % (
                                       dk["path"], dk["used_pct"], dk["free"] / 1e6, dk["total"] / 1e6)))
    for label, key in (("this boot", "this_boot"), ("all read", "read")):
        c = snap["counts"][key]
        if c is None:
            lines.append("counts    %s: unknown (boot unknown)" % label)
            continue
        lines.append("counts    %s: deposits %d, weight removed %d, weight added %d, PAID %d, UNPAID %d, "
                     "UNKNOWN %d, DONATION %d, sensor faults %d, gaps %d"
                     % (label, c["DEPOSIT"], c["weight_removed"], c["weight_added"], c["PAID"], c["UNPAID"],
                        c["UNKNOWN"], c["DONATION"], c["SENSOR_FAULT"], c["GAP"]))
    return "\n".join(lines) + "\n"
