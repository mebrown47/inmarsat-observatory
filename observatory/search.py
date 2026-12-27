# Copyright (c) 2026 Mike Brown
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Inmarsat Observatory — Search: every stored Aero ACARS message (and STD-C EGC broadcast),
filtered by aircraft/station, text, satellite, service, label, GES, CPDLC/ADS-C/EGC, channel,
and UTC date range, with matches per day, clickable facets, pagination, and CSV export.

Adapted from vdl2-observatory's search.py (which follows iridium-observatory's Search tab).
Every value is a bound parameter, % and _ are taken literally in partial matches, and any query
still running after SEARCH_TIME_LIMIT_S is aborted via SQLite's progress handler so a broad
search cannot starve the receiver. Acknowledgements (ack=1 / label _d) are left out unless asked.
"""

import calendar
import csv
import io
import os
import sqlite3
import time

from common import SATELLITES, les_names

SEARCH_LIMIT_MAX = 1000       # rows per page
SEARCH_CSV_MAX = 100000       # rows in one CSV export
SEARCH_TIME_LIMIT_S = 5.0     # abort queries longer than this (protects receiver CPU)


def _like(text):
    """A LIKE pattern matching `text` anywhere, with % and _ taken literally."""
    return "%" + text.replace("\\", "\\\\").replace("%", "\\%").replace("_", "\\_") + "%"


def _day_start(s):
    """Epoch seconds at 00:00 UTC of a YYYY-MM-DD date, or None."""
    try:
        return calendar.timegm(time.strptime(s.strip(), "%Y-%m-%d"))
    except (ValueError, AttributeError):
        return None


def _freq(s):
    """An L-band channel in MHz (1545.3525) or Hz (1545352500), as Hz; None if not one."""
    try:
        x = float(s)
    except (TypeError, ValueError):
        return None
    if 1500 <= x < 1600:
        x *= 1e6
    return int(round(x)) if 1500e6 <= x < 1600e6 else None


def search_filters(q):
    """Parse query-string dict into (mode, WHERE clause, args, cleaned filters).
    mode is 'egc' when searching STD-C EGC broadcasts (kind=egc or svc=egc/stdc), else 'acars'."""
    def one(k):
        return (q.get(k, [""])[0] or "").strip()

    f = {
        "ac": one("ac").upper().lstrip("."),
        "q": one("q"),
        "sat": one("sat"),
        "svc": one("svc").lower(),
        "lbl": one("lbl"),
        "ges": one("ges").upper(),
        "kind": one("kind").lower(),
        "ch": one("ch"),
        "from": one("from"),
        "to": one("to"),
        "hb": one("hb") in ("1", "true", "on"),
    }
    if f["sat"] in ("", "all"):
        f["sat"] = ""
    if f["svc"] not in ("aero", "aerol600", "aerol1200", "stdc", "egc"):
        f["svc"] = ""
    if f["kind"] not in ("cpdlc", "adsc", "egc"):
        f["kind"] = ""

    mode = "egc" if (f["kind"] == "egc" or f["svc"] in ("egc", "stdc")) else "acars"
    where, args = [], []

    if f["sat"]:
        where.append("sat = ?")
        args.append(f["sat"])

    ch = _freq(f["ch"])
    if ch is not None:
        where.append("ABS(freq - ?) <= 500")
        args.append(ch)
        f["ch"] = "%.4f" % (ch / 1e6)
    else:
        f["ch"] = ""

    a, b = _day_start(f["from"]), _day_start(f["to"])
    if a is not None:
        where.append("t >= ?")
        args.append(a)
    else:
        f["from"] = ""
    if b is not None:
        where.append("t < ?")
        args.append(b + 86400)  # inclusive To date
    else:
        f["to"] = ""

    if mode == "egc":
        if f["ac"]:
            where.append("(station LIKE ? ESCAPE '\\' OR CAST(les AS TEXT) LIKE ? ESCAPE '\\' OR service LIKE ? ESCAPE '\\')")
            args += [_like(f["ac"])] * 3
        if f["q"]:
            where.append("(txt LIKE ? ESCAPE '\\' OR service LIKE ? ESCAPE '\\')")
            args += [_like(f["q"])] * 2
        if f["lbl"]:
            where.append("(prio = ? OR service = ?)")
            args += [f["lbl"], f["lbl"]]
        if f["ges"]:
            where.append("CAST(les AS TEXT) = ?")
            args.append(f["ges"])
    else:
        if not f["hb"]:
            where.append("ack = 0")
        if f["svc"]:
            where.append("svc = ?")
            args.append(f["svc"])
        if f["ac"]:
            where.append("(reg LIKE ? ESCAPE '\\' OR aes LIKE ? ESCAPE '\\')")
            args += [_like(f["ac"])] * 2
        if f["q"]:
            where.append("(txt LIKE ? ESCAPE '\\' OR COALESCE(app_sum,'') LIKE ? ESCAPE '\\')")
            args += [_like(f["q"])] * 2
        if f["lbl"]:
            where.append("lbl = ?")
            args.append(f["lbl"])
        if f["ges"]:
            where.append("ges = ?")
            args.append(f["ges"])
        if f["kind"] == "cpdlc":
            where.append("app = 'CPDLC'")
        elif f["kind"] == "adsc":
            where.append("app = 'ADS-C'")

    clause = ("WHERE " + " AND ".join(where)) if where else ""
    return mode, clause, args, f


def _search_con(path):
    if not os.path.exists(path):
        return None
    con = sqlite3.connect(f"file:{path}?mode=ro", uri=True, timeout=5)
    deadline = time.monotonic() + SEARCH_TIME_LIMIT_S
    con.set_progress_handler(lambda: time.monotonic() > deadline, 20000)
    return con


def build_search(path, q):
    """One page of matching messages (Aero ACARS or STD-C EGC), total count, and per-day,
    per-label/priority, per-aircraft/station, and per-channel facets."""
    con = _search_con(path)
    if con is None:
        return {"error": "no database yet: run rollup.py first"}
    try:
        have = {r[0] for r in con.execute("SELECT name FROM sqlite_master WHERE type='table'")}
        if "messages" not in have:
            return {"error": "no messages table yet: run rollup.py first"}
        mode, where, args, f = search_filters(q)

        def num(k, default, lo, hi):
            try:
                return max(lo, min(hi, int(q.get(k, [default])[0])))
            except ValueError:
                return int(default)

        limit = num("limit", "200", 1, SEARCH_LIMIT_MAX)
        offset = num("offset", "0", 0, 10 ** 9)
        order = "ASC" if (q.get("sort", [""])[0] == "oldest") else "DESC"

        sats_present = [r[0] for r in con.execute(
            "SELECT DISTINCT sat FROM messages UNION SELECT DISTINCT sat FROM egc ORDER BY 1"
            if "egc" in have else "SELECT DISTINCT sat FROM messages ORDER BY 1")]

        if mode == "egc":
            if "egc" not in have:
                return {"error": "no egc table yet: run rollup.py first"}
            rows = [{"t": t, "sat": sat, "svc": "stdc", "freq": fr, "les": les, "station": st or "",
                     "service": sv or "", "prio": pr or "", "egc_id": eid, "parts": pt,
                     "complete": bool(comp), "txt": txt or ""}
                    for t, sat, fr, les, st, sv, pr, eid, pt, comp, txt in con.execute(
                        "SELECT t, sat, freq, les, station, service, prio, egc_id, parts, complete, txt "
                        "FROM egc " + where + f" ORDER BY t {order}, id {order} LIMIT ? OFFSET ?",
                        args + [limit, offset])]
            days = con.execute("SELECT date(t,'unixepoch'), COUNT(*) FROM egc " + where +
                               " GROUP BY 1 ORDER BY 1", args).fetchall()
            total = sum(n for _, n in days)
            labels = con.execute("SELECT prio, COUNT(*) FROM egc " + where +
                                 " GROUP BY prio ORDER BY 2 DESC LIMIT 15", args).fetchall()
            aircraft = con.execute("SELECT COALESCE(NULLIF(station,''), 'LES ' || COALESCE(les,'?')), COUNT(*) "
                                   "FROM egc " + where + " GROUP BY 1 ORDER BY 2 DESC LIMIT 15", args).fetchall()
            channels = con.execute("SELECT freq, COUNT(*) FROM egc " + where +
                                   " GROUP BY freq ORDER BY 2 DESC LIMIT 15", args).fetchall()
            span = con.execute("SELECT MIN(t), MAX(t) FROM egc").fetchone()
        else:
            rows = [{"t": t, "sat": sat, "svc": svc, "freq": fr, "aes": aes or "", "ges": ges or "",
                     "reg": reg or "", "lbl": lbl or "", "blk": blk or "", "txt": txt or "",
                     "ack": bool(ack), "app": app or "", "summary": summ or ""}
                    for t, sat, svc, fr, aes, ges, reg, lbl, blk, txt, ack, app, summ in con.execute(
                        "SELECT t, sat, svc, freq, aes, ges, reg, lbl, blk, txt, ack, app, app_sum "
                        "FROM messages " + where + f" ORDER BY t {order}, id {order} LIMIT ? OFFSET ?",
                        args + [limit, offset])]
            days = con.execute("SELECT date(t,'unixepoch'), COUNT(*) FROM messages " + where +
                               " GROUP BY 1 ORDER BY 1", args).fetchall()
            total = sum(n for _, n in days)
            labels = con.execute("SELECT lbl, COUNT(*) FROM messages " + where +
                                 " GROUP BY lbl ORDER BY 2 DESC LIMIT 15", args).fetchall()
            aircraft = con.execute("SELECT CASE WHEN reg != '' THEN reg ELSE aes END, COUNT(*) FROM messages " + where +
                                   " GROUP BY 1 ORDER BY 2 DESC LIMIT 15", args).fetchall()
            channels = con.execute("SELECT freq, COUNT(*) FROM messages " + where +
                                   " GROUP BY freq ORDER BY 2 DESC LIMIT 15", args).fetchall()
            span = con.execute("SELECT MIN(t), MAX(t) FROM messages").fetchone()

        return {
            "mode": mode, "filters": f, "total": total, "offset": offset, "limit": limit,
            "sort": "oldest" if order == "ASC" else "newest", "rows": rows,
            "days": days, "labels": labels, "aircraft": aircraft, "channels": channels,
            "satellites": [{"id": k, **v} for k, v in SATELLITES.items()],
            "sats_present": sats_present, "les_names": les_names(path),
            "span": {"first": span[0], "last": span[1]}, "now": int(time.time()),
        }
    except sqlite3.OperationalError as e:
        if "interrupt" in str(e):
            return {"error": "the search took longer than %d s and was stopped: "
                             "narrow it with a date range or an aircraft" % SEARCH_TIME_LIMIT_S}
        raise
    finally:
        con.close()


def search_csv(path, q):
    """All matching messages (up to SEARCH_CSV_MAX) as CSV text."""
    con = _search_con(path)
    if con is None:
        return "error\nno database yet\n"
    try:
        mode, where, args, _ = search_filters(q)
        out = io.StringIO()
        w = csv.writer(out)
        if mode == "egc":
            w.writerow(["time_utc", "sat", "freq_hz", "les", "station", "priority", "service", "egc_id", "complete", "text"])
            for t, sat, fr, les, st, pr, sv, eid, comp, txt in con.execute(
                    "SELECT t, sat, freq, les, station, prio, service, egc_id, complete, txt FROM egc " + where +
                    " ORDER BY t, id LIMIT ?", args + [SEARCH_CSV_MAX]):
                w.writerow([time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime(t)), sat, fr, les, st or "",
                            pr or "", sv or "", eid, int(bool(comp)), txt or ""])
        else:
            w.writerow(["time_utc", "sat", "service", "freq_hz", "reg", "aes", "ges", "label", "block", "app", "summary", "text"])
            for t, sat, svc, fr, reg, aes, ges, lbl, blk, app, summ, txt in con.execute(
                    "SELECT t, sat, svc, freq, reg, aes, ges, lbl, blk, app, app_sum, txt FROM messages " + where +
                    " ORDER BY t, id LIMIT ?", args + [SEARCH_CSV_MAX]):
                w.writerow([time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime(t)), sat, svc, fr, reg or "",
                            aes or "", ges or "", lbl or "", blk or "", app or "", summ or "", txt or ""])
        return out.getvalue()
    except sqlite3.OperationalError as e:
        if "interrupt" in str(e):
            return "error\nthe export took longer than %d s and was stopped: narrow the search\n" % SEARCH_TIME_LIMIT_S
        raise
    finally:
        con.close()
