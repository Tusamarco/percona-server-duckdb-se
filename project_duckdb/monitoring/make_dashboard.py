#!/usr/bin/env python3
# Copyright (c) 2026-present, Marco Tusa. All rights reserved.
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation; version 2 of the License.
#
# Writes duckdb_pmm_dashboard.json, the Grafana / PMM dashboard of the DuckDB
# secondary engine plugin. Edit the panels here and run it again:
#   python3 make_dashboard.py
import json
import os

DS = {"type": "prometheus", "uid": "${datasource}"}
SVC = 'service_name=~"$service_name"'


def gs(name):
    """A duckdb_* status counter as PMM collects it."""
    return f"mysql_global_status_{name}{{{SVC}}}"


def gv(name):
    return f"mysql_global_variables_{name}{{{SVC}}}"


def rate(name):
    return f"rate({gs(name)}[$__rate_interval])"


def sess(state, col="sessions"):
    """Sessions in a DuckDB state now (custom query mysql_duckdb_sessions);
    0 when none."""
    return (f"sum(mysql_duckdb_sessions_{col}{{{SVC},state=\"{state}\"}}) "
            f"or vector(0)")


WAITING = "waiting to run in DuckDB.*"  # both lanes (DWL#12), a regex
SHORT_WAIT = "waiting to run in DuckDB (short lane)"
HEAVY_WAIT = "waiting to run in DuckDB (heavy lane)"


def sess_re(regex, col="sessions"):
    """Sessions in the DuckDB states matching a regex; 0 when none."""
    return (f"sum(mysql_duckdb_sessions_{col}{{{SVC},state=~\"{regex}\"}}) "
            f"or vector(0)")


def sess_re_max(regex):
    return (f"max(mysql_duckdb_sessions_oldest_seconds{{{SVC},state=~\"{regex}\"}}) "
            f"or vector(0)")


def sess_max(state):
    return (f"max(mysql_duckdb_sessions_oldest_seconds{{{SVC},state=\"{state}\"}}) "
            f"or vector(0)")


_id = [0]


def nid():
    _id[0] += 1
    return _id[0]


def target(expr, legend="{{service_name}}", instant=False, fmt=None, ref="A"):
    t = {"datasource": DS, "expr": expr, "legendFormat": legend, "refId": ref}
    if instant:
        t["instant"] = True
        t["range"] = False
    if fmt:
        t["format"] = fmt
    return t


def refs(targets):
    for i, t in enumerate(targets):
        t["refId"] = chr(ord("A") + i)
    return targets


def timeseries(title, targets, x, y, w=12, h=8, unit="short", desc="",
               stack=False, bars=False, minv=0):
    return {
        "id": nid(), "type": "timeseries", "title": title, "description": desc,
        "datasource": DS, "gridPos": {"x": x, "y": y, "w": w, "h": h},
        "targets": refs(targets),
        "fieldConfig": {
            "defaults": {
                "unit": unit, "min": minv,
                "custom": {
                    "drawStyle": "bars" if bars else "line",
                    "lineWidth": 1, "fillOpacity": 60 if bars else 10,
                    "stacking": {"mode": "normal" if stack else "none"},
                    "showPoints": "never", "spanNulls": True,
                },
            },
            "overrides": [],
        },
        "options": {"legend": {"displayMode": "table", "placement": "bottom",
                               "calcs": ["mean", "max", "lastNotNull"]},
                    "tooltip": {"mode": "multi", "sort": "desc"}},
    }


def stat(title, targets, x, y, w=4, h=4, unit="short", desc="",
         thresholds=None, mappings=None, text_mode="value", color_mode="value",
         decimals=None, graph=False):
    d = {"unit": unit,
         "thresholds": {"mode": "absolute",
                        "steps": thresholds or [{"color": "blue",
                                                 "value": None}]},
         "mappings": mappings or [], "color": {"mode": "thresholds"}}
    if decimals is not None:
        d["decimals"] = decimals
    return {
        "id": nid(), "type": "stat", "title": title, "description": desc,
        "datasource": DS, "gridPos": {"x": x, "y": y, "w": w, "h": h},
        "targets": refs(targets),
        "fieldConfig": {"defaults": d, "overrides": []},
        "options": {"reduceOptions": {"calcs": ["lastNotNull"], "fields": "",
                                      "values": False},
                    "textMode": text_mode, "colorMode": color_mode,
                    "graphMode": "area" if graph else "none",
                    "justifyMode": "auto", "orientation": "auto"},
    }


def row(title, y, collapsed=False):
    return {"id": nid(), "type": "row", "title": title, "collapsed": collapsed,
            "gridPos": {"x": 0, "y": y, "w": 24, "h": 1}, "panels": []}


GREEN_RED = [{"color": "green", "value": None}, {"color": "red", "value": 1}]
STATE_CODES = [{"type": "value", "options": {
    "0": {"text": "idle", "color": "green", "index": 0},
    "1": {"text": "reading", "color": "blue", "index": 1},
    "2": {"text": "waiting to commit", "color": "blue", "index": 2},
    "3": {"text": "committing", "color": "blue", "index": 3},
    "4": {"text": "refreshing", "color": "purple", "index": 4},
    "5": {"text": "ERROR", "color": "red", "index": 5},
    "6": {"text": "stopped", "color": "orange", "index": 6},
    "7": {"text": "waiting for memory", "color": "yellow", "index": 7}}}]
ON_OFF = [{"type": "value", "options": {
    "0": {"text": "OFF", "color": "red", "index": 0},
    "1": {"text": "ON", "color": "green", "index": 1}}}]

panels = []
y = 0

# ---------------------------------------------------------------- Overview
panels.append(row("Overview", y)); y += 1
panels += [
    stat("Plugin", [target(gs("duckdb_enabled"))], 0, y, w=3,
         desc="duckdb_enable: OFF means the server behaves as if the plugin "
              "were not loaded.", mappings=ON_OFF,
         thresholds=[{"color": "red", "value": None},
                     {"color": "green", "value": 1}]),
    stat("Applier state",
         [target(gs("duckdb_apply_reader_state_code"), "state")], 3, y, w=4,
         desc="duckdb_apply_reader_state_code: idle (everything applied), "
              "reading, waiting to commit, committing, refreshing (a copy "
              "after DDL), error (the applier stopped: see the error log), "
              "stopped, waiting for memory (a batch commit ran out of DuckDB "
              "memory and is retried: raise duckdb_memory_limit).",
         mappings=STATE_CODES, color_mode="background",
         thresholds=[{"color": "green", "value": None},
                     {"color": "red", "value": 5}]),
    stat("Lag",
         [target(gs("duckdb_apply_lag_seconds"), "lag")], 7, y, w=3, unit="s",
         decimals=1,
         desc="duckdb_apply_lag_seconds: age of the oldest transaction "
              "committed in MySQL and not yet in DuckDB (0 when everything "
              "is applied), as Seconds_Behind_Source.",
         thresholds=[{"color": "green", "value": None},
                     {"color": "orange", "value": 5},
                     {"color": "red", "value": 60}], graph=True),
    stat("Lag (binlog bytes)",
         [target(gs("duckdb_apply_lag_bytes"), "bytes")], 10, y, w=3,
         unit="bytes",
         desc="duckdb_apply_lag_bytes: binary log between the applied "
              "position and the end of the binary log, across files.",
         thresholds=[{"color": "green", "value": None},
                     {"color": "orange", "value": 10 * 1024 * 1024},
                     {"color": "red", "value": 100 * 1024 * 1024}]),
    stat("Avg offloaded query",
         [target(f"sum(increase({gs('duckdb_offload_time_us')}[$__range])) / "
                 f"clamp_min(sum(increase({gs('duckdb_offload_queries')}[$__range])), 1) / 1e6",
                 "avg")], 13, y, w=3, unit="s", decimals=3,
         desc="Average time in DuckDB of the queries it ran, over the time "
              "range (duckdb_offload_time_us / duckdb_offload_queries)."),
    stat("Offload ratio",
         [target(f"100 * sum(increase({gs('duckdb_offload_queries')}[$__range])) / "
                 f"clamp_min(sum(increase({gs('duckdb_offload_queries')}[$__range])) + "
                 f"sum(increase({gs('duckdb_offload_refused')}[$__range])), 1)",
                 "ratio")], 16, y, w=4, unit="percent", decimals=1,
         desc="Queries run in DuckDB / queries tried in DuckDB, over the "
              "time range. Refused queries ran on InnoDB (or failed with "
              "FORCED).",
         thresholds=[{"color": "red", "value": None},
                     {"color": "orange", "value": 50},
                     {"color": "green", "value": 90}]),
    stat("DDL failures (range)",
         [target(f"sum(increase({gs('duckdb_apply_ddl_failures')}[$__range]))",
                 "failures")], 20, y, w=4,
         desc="Copies the applier could not follow after a DDL: they are "
              "STALE now (see the table below).", thresholds=GREEN_RED,
         decimals=0),
]
y += 4
panels += [
    stat("Copies by state",
         [target(f"sum by (state) (mysql_duckdb_tables_copy{{{SVC}}})",
                 "{{state}}", instant=True)], 0, y, w=10,
         desc="DuckDB copies (INFORMATION_SCHEMA.DUCKDB_TABLES): LOADED, "
              "REFRESHING, REFRESH_PENDING, STALE.", text_mode="value_and_name",
         thresholds=[{"color": "green", "value": None}]),
    stat("History copies",
         [target(f"count(mysql_duckdb_tables_copy{{{SVC},retain_history=\"YES\"}}) or vector(0)",
                 "history")], 10, y, w=3,
         desc="Copies with retain_history: their archived rows exist only "
              "in the lake."),
    stat("Stale copies",
         [target(f"count(mysql_duckdb_tables_copy{{{SVC},state=\"STALE\"}}) or vector(0)",
                 "stale")], 13, y, w=3, thresholds=GREEN_RED,
         desc="Copies no longer applied (DROP / detach of a history table, "
              "or a failed refresh). Reattach, SECONDARY_UNLOAD or "
              "duckdb_discard_stale_copy."),
    stat("Last refusal",
         [target(f"mysql_duckdb_last_refusal_info{{{SVC}}}", "{{reason}}",
                 instant=True)], 16, y, w=8, text_mode="name",
         desc="duckdb_offload_last_refusal: why the last query did not run "
              "in DuckDB."),
]
y += 4

# ------------------------------------------------------------- Concurrency
panels.append(row("Offloaded queries now (concurrency)", y)); y += 1
panels += [
    stat("Running", [target(f"sum({gs('duckdb_queries_running')})",
                            "running")], 0, y, w=4, graph=True,
         desc="duckdb_queries_running: offloaded queries admitted now "
              "(computing in DuckDB or sending rows), in both lanes."),
    stat("Computing in DuckDB", [target(sess("running query in DuckDB"),
                                        "computing")], 4, y, w=4, graph=True,
         desc="Sessions in the stage 'running query in DuckDB': DuckDB "
              "computes their first rows (joins, aggregates, sorts). "
              "Custom query mysql_duckdb_sessions."),
    stat("Waiting to run", [target(sess_re(WAITING), "waiting")], 8, y, w=4,
         graph=True,
         desc="Sessions waiting to run in DuckDB, both lanes "
              "(duckdb_max_concurrent_queries, DWL#12 lanes), SHOW "
              "PROCESSLIST 'Waiting to run in DuckDB: ...'.",
         thresholds=[{"color": "green", "value": None},
                     {"color": "orange", "value": 1},
                     {"color": "red", "value": 10}]),
    stat("Oldest wait to run", [target(sess_re_max(WAITING), "oldest")], 12,
         y, w=4, unit="s",
         desc="How long the oldest session waiting to run in DuckDB (either "
              "lane) has been in its statement.",
         thresholds=[{"color": "green", "value": None},
                     {"color": "orange", "value": 10},
                     {"color": "red", "value": 60}]),
    stat("DuckDB memory used", [target(
        f"100 * sum({gs('duckdb_memory_used_bytes')}) / "
        f"clamp_min(sum({gv('duckdb_memory_limit')}), 1)", "used")],
        16, y, w=4, unit="percent", decimals=0, graph=True,
        desc="duckdb_memory_used_bytes / duckdb_memory_limit. Near 100% "
             "with several queries running: they spill.",
        thresholds=[{"color": "green", "value": None},
                    {"color": "orange", "value": 80},
                    {"color": "red", "value": 95}]),
    stat("Spill", [target(f"sum({gs('duckdb_temp_spill_bytes')})", "spill")],
         20, y, w=4, unit="bytes", graph=True,
         desc="duckdb_temp_spill_bytes: data DuckDB wrote to its temporary "
              "directory (duckdb_tmp_path) because of the memory limit.",
         thresholds=[{"color": "green", "value": None},
                     {"color": "orange", "value": 1}]),
]
y += 4
panels += [
    timeseries("Offloaded queries by state", [
        target(f"sum({gs('duckdb_queries_running_short')})", "running, short lane"),
        target(f"sum({gs('duckdb_queries_running_heavy')})", "running, heavy lane"),
        target(sess("running query in DuckDB"), "computing first rows"),
        target(sess(SHORT_WAIT), "waiting, short lane"),
        target(sess(HEAVY_WAIT), "waiting, heavy lane"),
        target(sess("waiting for applier"), "waiting for the applier"),
        target(sess("waiting for copy refresh"), "waiting for a copy refresh"),
        target(f"sum({gv('duckdb_max_concurrent_queries')})",
               "duckdb_max_concurrent_queries (0: max(2, cores / 4))")],
        0, y, w=12, unit="short",
        desc="Running per lane (duckdb_queries_running_short / _heavy), of "
             "which computing the first rows in DuckDB. Pending: waiting to "
             "run per lane, for the applier (read your own writes), for a copy "
             "refresh after DDL. From the status variables and the custom "
             "query mysql_duckdb_sessions."),
    timeseries("Average wait per query", [
        target(f"sum({rate('duckdb_query_wait_us_short')}) / clamp_min("
               f"sum({rate('duckdb_query_waits_short')}), 1e-9) / 1e6",
               "to run, short lane"),
        target(f"sum({rate('duckdb_query_wait_us_heavy')}) / clamp_min("
               f"sum({rate('duckdb_query_waits_heavy')}), 1e-9) / 1e6",
               "to run, heavy lane"),
        target(f"sum({rate('duckdb_executor_queue_wait_us')}) / clamp_min("
               f"sum({rate('duckdb_executor_queue_waits')}), 1e-9) / 1e6",
               "executor thread")],
        12, y, w=6, unit="s",
        desc="Average wait of the queries that waited: to run, per lane "
             "(duckdb_query_wait_us_short / _waits_short, _heavy) and for a "
             "free executor "
             "thread (duckdb_executor_queue_wait_us / _waits)."),
    timeseries("Memory and spill", [
        target(f"sum({gs('duckdb_memory_used_bytes')})", "memory used"),
        target(f"sum({gv('duckdb_memory_limit')})", "memory limit"),
        target(f"sum({gs('duckdb_temp_spill_bytes')})", "spill")],
        18, y, w=6, unit="bytes",
        desc="Concurrency against memory: when the running queries need "
             "more than duckdb_memory_limit, DuckDB spills and all of them "
             "slow down. Lower duckdb_max_concurrent_queries if the spill "
             "grows while it is reached."),
]
y += 8
panels += [
    timeseries("Oldest session per state", [
        target(sess_max("running query in DuckDB"), "computing first rows"),
        target(sess_max(SHORT_WAIT), "waiting to run, short lane"),
        target(sess_max(HEAVY_WAIT), "waiting to run, heavy lane"),
        target(sess_max("waiting for applier"), "waiting for the applier"),
        target(sess_max("waiting for copy refresh"), "waiting for a copy refresh"),
        target(sess_max("copy load"), "copy load (SECONDARY_LOAD)")],
        0, y, w=12, unit="s",
        desc="Seconds the oldest session in each state has been in its "
             "statement (custom query mysql_duckdb_sessions)."),
    timeseries("Waits per second", [
        target(f"sum({rate('duckdb_query_waits')})", "waits to run"),
        target(f"sum({rate('duckdb_executor_queue_waits')})", "executor queue waits"),
        target(f"sum({rate('duckdb_offload_waits')})", "read-your-own-writes waits")],
        12, y, w=12, unit="reqps",
        desc="Queries that waited to run (duckdb_max_concurrent_queries), for an executor thread "
             "(more than 1 ms), for the applier."),
]
y += 8

# ----------------------------------------------------------- Query offload
panels.append(row("Query offload", y)); y += 1
panels += [
    timeseries("Queries", [
        target(f"sum({rate('duckdb_offload_queries')})", "run in DuckDB"),
        target(f"sum({rate('duckdb_offload_refused')})", "refused (InnoDB)"),
        target(f"sum({rate('duckdb_offload_explained')})", "EXPLAIN"),
        target(f"sum({rate('duckdb_offload_out_of_memory')})", "out of memory")],
        0, y, unit="reqps",
        desc="duckdb_offload_queries (run to the end), duckdb_offload_refused, "
             "duckdb_offload_explained, duckdb_offload_out_of_memory (DuckDB "
             "ran out of memory: refused, or an error after the first rows)."),
    timeseries("Offload ratio", [
        target(f"100 * sum({rate('duckdb_offload_queries')}) / clamp_min("
               f"sum({rate('duckdb_offload_queries')}) + "
               f"sum({rate('duckdb_offload_refused')}), 1e-9)", "ratio")],
        12, y, w=6, unit="percent",
        desc="Share of the queries tried in DuckDB that ran there."),
    timeseries("Average offloaded query time", [
        target(f"sum({rate('duckdb_offload_time_us')}) / clamp_min("
               f"sum({rate('duckdb_offload_queries')}), 1e-9) / 1e6", "avg")],
        18, y, w=6, unit="s",
        desc="duckdb_offload_time_us / duckdb_offload_queries: time in DuckDB "
             "(execution and fetch, plus a first run during optimization) "
             "per query run there."),
]
y += 8
panels += [
    timeseries("Read your own writes", [
        target(f"sum({rate('duckdb_offload_waits')})", "waits"),
        target(f"sum({rate('duckdb_offload_wait_timeouts')})", "timeouts (ran on InnoDB)")],
        0, y, w=8, unit="reqps",
        desc="Queries that waited for the session's last commit "
             "(duckdb_offload_wait_applied) and those that hit "
             "duckdb_offload_wait_timeout_ms. Timeouts growing: the applier "
             "is behind."),
    timeseries("FULL scope guard", [
        target(f"sum({rate('duckdb_guard_forced')})", "sent to DuckDB only"),
        target(f"sum({rate('duckdb_guard_rejected')})", "rejected")],
        8, y, w=8, unit="reqps",
        desc="duckdb_guard: statements on history tables under FULL scope."),
    timeseries("DECIMAL reruns", [
        target(f"sum({rate('duckdb_offload_decimal_reruns')})", "reruns")],
        16, y, w=8, unit="reqps",
        desc="Runs again with fewer decimals (duckdb_decimal_overflow=ROUND)."),
]
y += 8

# ----------------------------------------------------------- Binlog applier
panels.append(row("Binlog applier", y)); y += 1
panels += [
    timeseries("Read from the binary log", [
        target(f"sum({rate('duckdb_apply_transactions_read')})", "transactions"),
        target(f"sum({rate('duckdb_apply_row_events_read')})", "row events")],
        0, y, w=8, unit="ops",
        desc="Transactions and row events read (all tables)."),
    timeseries("Rows", [
        target(f"sum({rate('duckdb_apply_rows_decoded')})", "decoded"),
        target(f"sum({rate('duckdb_apply_changes')})", "changes (after collapse)"),
        target(f"sum({rate('duckdb_apply_rows_written')})", "written to DuckDB")],
        8, y, w=8, unit="ops",
        desc="Rows of loaded tables decoded, changes after collapsing per "
             "primary key, rows written to DuckDB."),
    timeseries("Batches", [
        target(f"sum({rate('duckdb_apply_batches')})", "batches (DuckDB commits)"),
        target(f"sum({rate('duckdb_apply_large_transactions')})", "large transactions"),
        target(f"sum({rate('duckdb_apply_pieces')})", "pieces"),
        target(f"sum({rate('duckdb_apply_out_of_memory_retries')})",
               "commits retried (out of memory)"),
        target(f"sum({rate('duckdb_apply_batches_closed_by_bytes')})",
               "closed by the byte cap")],
        16, y, w=8, unit="ops",
        desc="One DuckDB commit per batch; large transactions are applied "
             "in pieces (duckdb_apply_batch_max_rows, "
             "duckdb_apply_batch_max_bytes); a commit or a large transaction "
             "that ran out of DuckDB memory is retried "
             "(duckdb_apply_out_of_memory_retries); batches and pieces closed "
             "by duckdb_apply_batch_max_bytes "
             "(duckdb_apply_batches_closed_by_bytes)."),
]
y += 8
panels += [
    timeseries("Applier lag (seconds)", [
        target(gs("duckdb_apply_lag_seconds"), "{{service_name}}")],
        0, y, unit="s",
        desc="duckdb_apply_lag_seconds: age of the oldest transaction "
             "committed in MySQL and not yet in DuckDB (0 when caught up)."),
    timeseries("Applier lag (binlog bytes)", [
        target(gs("duckdb_apply_lag_bytes"), "{{service_name}}")],
        12, y, unit="bytes",
        desc="duckdb_apply_lag_bytes: binary log not yet applied, across "
             "files (it does not drop when a file rotates)."),
]
y += 8
# DWL#11 11a: where the applier's time goes.
panels += [
    timeseries("Applier busy time (share of each second)", [
        target(f"sum({rate('duckdb_apply_time_read_us')}) / 1e6", "read and decode"),
        target(f"sum({rate('duckdb_apply_time_write_us')}) / 1e6", "write in DuckDB"),
        target(f"sum({rate('duckdb_apply_time_commit_us')}) / 1e6", "commit"),
        target(f"sum({rate('duckdb_apply_time_refresh_us')}) / 1e6", "refresh after DDL")],
        0, y, unit="percentunit", stack=True,
        desc="duckdb_apply_time_*_us per second: the share of time the "
             "single applier thread spends reading and decoding the binary "
             "log, writing batches in DuckDB, committing, refreshing copies "
             "after DDL. Near 100% the applier is saturated and the lag "
             "grows; the largest part says what to tune (DWL-11)."),
    timeseries("Time per batch (ms)", [
        target(f"sum({rate('duckdb_apply_time_write_us')}) / "
               f"sum({rate('duckdb_apply_batches')}) / 1000", "write"),
        target(f"sum({rate('duckdb_apply_time_commit_us')}) / "
               f"sum({rate('duckdb_apply_batches')}) / 1000", "commit")],
        12, y, unit="ms",
        desc="Average milliseconds per batch in DuckDB: writing (deletes, "
             "archive marks, appends; grows with the table size through the "
             "search of the batch's keys) and the COMMIT."),
]
y += 8

# ----------------------------------------------------------- History & DDL
panels.append(row("History and DDL", y)); y += 1
panels += [
    timeseries("History", [
        target(f"sum({rate('duckdb_apply_archived_rows')})", "rows archived"),
        target(f"sum({rate('duckdb_apply_purge_transactions')})", "purge transactions"),
        target(f"sum({rate('duckdb_history_request_rows')})", "archived rows changed (duckdb_history_delete / _update)"),
        target(f"sum({rate('duckdb_history_request_failures')})", "history requests refused"),
        target(f"sum({rate('duckdb_history_undo_rows_final')})", "rows made final (end of undo)")],
        0, y, unit="ops",
        desc="Deletes in transactions tagged duckdb_avoid_purge become "
             "archived rows in DuckDB; duckdb_history_delete / _update "
             "change archived rows on request (DWL-08)."),
    timeseries("DDL handled by the applier", [
        target(f"sum(increase({gs('duckdb_apply_ddl_refreshes')}[$__interval]))", "refreshes"),
        target(f"sum(increase({gs('duckdb_apply_ddl_renames')}[$__interval]))", "renames"),
        target(f"sum(increase({gs('duckdb_apply_ddl_deferred')}[$__interval]))", "deferred"),
        target(f"sum(increase({gs('duckdb_apply_ddl_failures')}[$__interval]))", "failures")],
        12, y, bars=True, stack=True,
        desc="Refreshes after DDL, RENAMEs followed, refreshes deferred to a "
             "later rename, failures (copy marked STALE)."),
]
y += 8

# ------------------------------------------------ Copies and refresh progress
panels.append(row("Copies and progress", y)); y += 1
panels.append({
    "id": nid(), "type": "table", "title": "DuckDB copies",
    "description": "INFORMATION_SCHEMA.DUCKDB_TABLES (custom query).",
    "datasource": DS, "gridPos": {"x": 0, "y": y, "w": 12, "h": 10},
    "targets": refs([target(f"mysql_duckdb_tables_copy{{{SVC}}}", "",
                            instant=True, fmt="table")]),
    "transformations": [{"id": "organize", "options": {
        "excludeByName": {"Time": True, "Value": True, "__name__": True,
                          "agent_id": True, "agent_type": True,
                          "environment": True, "instance": True, "job": True,
                          "machine_id": True, "node_id": True,
                          "node_name": True, "node_type": True,
                          "service_id": True, "service_type": True,
                          "cluster": True, "replication_set": True,
                          "region": True, "az": True, "node_model": True,
                          "custom_label": True},
        "renameByName": {"table_schema": "Schema", "table_name": "Table",
                         "state": "State", "retain_history": "History",
                         "service_name": "Service"}}}],
    "fieldConfig": {"defaults": {}, "overrides": [{
        "matcher": {"id": "byName", "options": "State"},
        "properties": [{"id": "custom.cellOptions",
                        "value": {"type": "color-background"}},
                       {"id": "mappings", "value": [{"type": "value", "options": {
                           "LOADED": {"color": "green", "index": 0},
                           "REFRESHING": {"color": "blue", "index": 1},
                           "REFRESH_PENDING": {"color": "orange", "index": 2},
                           "STALE": {"color": "red", "index": 3}}}]}]}]},
    "options": {"showHeader": True, "sortBy": [{"displayName": "Table"}]},
})
panels.append({
    "id": nid(), "type": "bargauge", "title": "Refresh / load progress",
    "description": "Copies being refreshed after DDL (DUCKDB_TABLES) and "
                   "loads or waits in progress (Performance Schema stages "
                   "stage/duckdb/%, README.md). Rows done / InnoDB's estimate.",
    "datasource": DS, "gridPos": {"x": 12, "y": y, "w": 12, "h": 10},
    "targets": refs([
        target(f"100 * mysql_duckdb_tables_refresh_rows_done{{{SVC}}} / "
               f"(mysql_duckdb_tables_refresh_rows_total{{{SVC}}} > 0)",
               "refresh {{table_schema}}.{{table_name}}", instant=True),
        target(f"100 * mysql_duckdb_stages_work_completed{{{SVC}}} / "
               f"(mysql_duckdb_stages_work_estimated{{{SVC}}} > 0)",
               "{{stage}}", instant=True)]),
    "fieldConfig": {"defaults": {"unit": "percent", "min": 0, "max": 100,
                                 "thresholds": {"mode": "absolute", "steps": [
                                     {"color": "blue", "value": None}]}},
                    "overrides": []},
    "options": {"displayMode": "gradient", "orientation": "horizontal",
                "showUnfilled": True,
                "reduceOptions": {"calcs": ["lastNotNull"], "values": False}},
})
y += 10

# -------------------------------------------------------------- DuckDB engine
panels.append(row("DuckDB engine", y)); y += 1
panels += [
    timeseries("DuckDB memory", [
        target(gs("duckdb_memory_used_bytes"), "used"),
        target(gv("duckdb_memory_limit"), "limit (duckdb_memory_limit)")],
        0, y, unit="bytes",
        desc="duckdb_memory_used_bytes (duckdb_memory(), sampled about every "
             "5 s) against duckdb_memory_limit."),
    timeseries("Spill to disk", [
        target(gs("duckdb_temp_spill_bytes"), "temporary storage")],
        12, y, unit="bytes",
        desc="duckdb_temp_spill_bytes: data DuckDB moved to its temporary "
             "directory (tmp/ in the lake) because of the memory limit."),
]
y += 8
panels += [
    timeseries("DuckDB WAL and checkpoints", [
        target(gs("duckdb_wal_bytes"), "WAL"),
        target(gv("duckdb_checkpoint_threshold"),
               "threshold (duckdb_checkpoint_threshold)")],
        0, y, unit="bytes",
        desc="duckdb_wal_bytes: size of repository.duckdb.wal. It rises to "
             "about duckdb_checkpoint_threshold and drops to 0 at each "
             "checkpoint (seconds of applier pause each). Far above the "
             "threshold for long: checkpoints skipped while long queries "
             "or loads keep DuckDB transactions open."),
    timeseries("Applier batch memory", [
        target(gs("duckdb_apply_batch_memory_max"), "largest batch"),
        target(gv("duckdb_apply_batch_max_bytes"),
               "cap (duckdb_apply_batch_max_bytes)")],
        12, y, unit="bytes",
        desc="duckdb_apply_batch_memory_max: estimated bytes of the largest "
             "batch since the applier started, against "
             "duckdb_apply_batch_max_bytes (0: no cap). Two batches can be "
             "in memory at once (one read, one committed): plan mysqld's "
             "memory as buffer pool + duckdb_memory_limit + twice the cap."),
]
y += 8

# ------------------------------------------------------------- Storage space
# DWL#13 step 2 (2026-12-28): the lake file, the copies in it, and the binary
# logs the server keeps for the applier.
panels.append(row("Storage space", y)); y += 1
panels += [
    timeseries("Lake file: size, used and free", [
        target(gs("duckdb_lake_file_bytes"), "{{service_name}} file"),
        target(gs("duckdb_lake_used_bytes"), "{{service_name}} used"),
        target(gs("duckdb_lake_free_bytes"), "{{service_name}} free")],
        0, y, unit="bytes",
        desc="duckdb_lake_file_bytes: size of repository.duckdb (the file "
             "never shrinks by itself). duckdb_lake_used_bytes / "
             "_free_bytes: blocks inside it (pragma_database_size(), sampled "
             "about every 5 s). Blocks freed by deletes or an unload count "
             "as free after a checkpoint and are reused before the file "
             "grows. Much free space for long: the space compaction would "
             "give back (DWL-13)."),
    timeseries("Binary logs held for the applier", [
        target(gs("duckdb_apply_binlog_held_bytes"), "{{service_name}} held"),
        target(gs("duckdb_apply_lag_bytes"), "{{service_name}} not applied")],
        12, y, unit="bytes",
        desc="duckdb_apply_binlog_held_bytes: binary log files the server "
             "cannot purge because the applier still needs them (0 when it "
             "works in the current file or is stopped). It grows while the "
             "applier is behind or stuck, and the binary log disk with it. "
             "duckdb_apply_lag_bytes: the part not applied yet."),
]
y += 8
panels += [
    timeseries("Size per copy (largest 10)", [
        target(f"topk(10, mysql_duckdb_table_size_data_bytes{{{SVC}}})",
               "{{table_schema}}.{{table_name}} ({{service_name}})")],
        0, y, w=24, unit="bytes",
        desc="DUCKDB_TABLES.DATA_BYTES: storage blocks of each copy, history "
             "rows included, from the custom query mysql_duckdb_table_size "
             "in queries-duckdb-low.yml (once a minute: it scans each "
             "copy's storage metadata). Rows still in the WAL are not "
             "counted; small copies can share a block, counted in each."),
]
y += 8

# ----------------------------------------------------------------- Executor
panels.append(row("Executor (threads that run DuckDB calls)", y)); y += 1
panels += [
    timeseries("Executor threads", [
        target(gs("duckdb_executor_threads_busy"), "busy"),
        target(gv("duckdb_executor_threads"), "configured"),
        target(gs("duckdb_executor_queue_length"), "queued tasks")],
        0, y, unit="short",
        desc="Busy executor threads against duckdb_executor_threads, and "
             "tasks waiting. A queue that stays above 0: raise "
             "duckdb_executor_threads."),
    timeseries("Executor tasks and waits", [
        target(f"sum({rate('duckdb_executor_tasks')})", "tasks"),
        target(f"sum({rate('duckdb_executor_queue_waits')})", "tasks that waited (> 1 ms)"),
        target(f"sum({rate('duckdb_executor_queue_wait_us')}) / 1e6",
               "seconds waited per second")],
        12, y, unit="ops",
        desc="DuckDB calls run by the executor, those that waited for a "
             "free thread, and the total wait (duckdb_executor_queue_*)."),
]
y += 8
panels += [
    timeseries("Running queries and lanes", [
        target(gs("duckdb_queries_running_short"), "running, short lane"),
        target(gs("duckdb_queries_running_heavy"), "running, heavy lane"),
        target(gv("duckdb_max_concurrent_queries"), "configured (0: max(2, cores / 4))"),
        target(gv("duckdb_short_queries_reserved"), "kept for short queries")],
        0, y, unit="short",
        desc="Offloaded queries running per lane against "
             "duckdb_max_concurrent_queries (0 means the default, "
             "max(2, cores / 4)); heavy queries use at most the places not "
             "kept for short ones (DWL#12)."),
    timeseries("Waits to run, per lane", [
        target(f"sum({rate('duckdb_query_waits_short')})", "waits, short lane"),
        target(f"sum({rate('duckdb_query_waits_heavy')})", "waits, heavy lane"),
        target(f"sum({rate('duckdb_query_wait_us')}) / 1000000",
               "seconds waited per second"),
        target(f"sum({rate('duckdb_lane_history_hits')})", "lane from earlier runs"),
        target(f"sum({rate('duckdb_lane_history_misses')})", "shape not seen before")],
        12, y, unit="short",
        desc="Queries that waited to run, per lane, and how lanes were "
             "chosen (duckdb_lane_history_hits / _misses). Short queries "
             "waiting: raise duckdb_short_queries_reserved. Many waits with "
             "little spill: raise duckdb_max_concurrent_queries; spill with "
             "waits: keep it or lower it."),
]
y += 8

# ------------------------------------------------------------ Configuration
panels.append(row("Configuration", y)); y += 1
cfg = [("Memory limit", "duckdb_memory_limit", "bytes"),
       ("DuckDB threads", "duckdb_threads", "short"),
       ("Executor threads", "duckdb_executor_threads", "short"),
       ("Max concurrent queries", "duckdb_max_concurrent_queries", "short"),
       ("Batch max trx", "duckdb_apply_batch_max_trx", "short"),
       ("Batch max rows", "duckdb_apply_batch_max_rows", "short"),
       ("Batch max delay", "duckdb_apply_batch_max_delay_ms", "ms"),
       ("Batch max bytes", "duckdb_apply_batch_max_bytes", "bytes"),
       ("Offload min rows", "duckdb_offload_min_rows", "short"),
       ("Wait timeout", "duckdb_offload_wait_timeout_ms", "ms")]
for i, (title, var, unit) in enumerate(cfg):
    panels.append(stat(title, [target(gv(var))], (i % 8) * 3, y + (i // 8) * 3,
                       w=3, h=3, unit=unit, desc=f"{var} (global value)."))
y += 3 * ((len(cfg) + 7) // 8)

dashboard = {
    "title": "MySQL DuckDB Secondary Engine",
    "uid": "mysql-duckdb-secondary-engine",
    "description": "DuckDB secondary engine plugin: query offload, binlog "
                   "applier, copies, history, executor. Status counters from "
                   "PMM's mysqld_exporter; applier lag, copies and progress "
                   "from the custom queries in queries-duckdb-medium.yml (copies, sessions by DuckDB state, stages, last refusal code) and queries-duckdb-low.yml (size per copy).",
    "tags": ["Percona", "MySQL", "DuckDB"],
    "editable": True, "graphTooltip": 1, "schemaVersion": 39,
    "time": {"from": "now-3h", "to": "now"}, "refresh": "30s",
    "timezone": "browser",
    "templating": {"list": [
        {"name": "datasource", "label": "Data source", "type": "datasource",
         "query": "prometheus", "current": {"text": "Metrics", "value": "Metrics"},
         "hide": 0},
        {"name": "service_name", "label": "Service", "type": "query",
         "datasource": DS,
         "query": {"query": "label_values(mysql_global_status_duckdb_enabled, service_name)",
                   "refId": "svc"},
         "definition": "label_values(mysql_global_status_duckdb_enabled, service_name)",
         "refresh": 2, "multi": True, "includeAll": True,
         "current": {"text": "All", "value": "$__all"}, "sort": 1, "hide": 0},
    ]},
    "annotations": {"list": []},
    "panels": panels,
}

out = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                   "duckdb_pmm_dashboard.json")
with open(out, "w") as f:
    json.dump(dashboard, f, indent=2)
    f.write("\n")
print(f"wrote {out}: {len(panels)} panels")
