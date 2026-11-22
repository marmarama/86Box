#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host CPU PMU & Pipeline Profiler for 86Box (codegen_new).

Measures hardware performance counters (IPC, Op-Cache / DSB hit rate, L1i/L1d
misses, 2M vs 4K iTLB hits/misses, branch/indirect/RET mispredictions, STLI
stalls, SMC probes) with BOX86_PERF_MAP=1 and BOX86_DUMP_PROFILE=0 so JIT code
runs without rdtsc/dumper instrumentation distortion.

Also inspects /proc/<pid>/smaps for JIT RWX arena hugepage (THP) backing even
when kernel.perf_event_paranoid blocks hardware PMU counters.
"""

from __future__ import annotations

import argparse
import configparser
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
from collections import defaultdict
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple


DEFAULT_EMU = Path("build/new_dynarec/src/86Box")
DEFAULT_BENCH_VM = Path("/home/marm/Emulation/86Box/benchmark")
DEFAULT_ROMS = Path("/home/marm/Emulation/86Box/roms")
COMPLETION_MARKER = "=== BENCHMARK SUITE COMPLETE ==="

# Event groups verified for zero-multiplexing (100% active) on 5-available-PMC AMD Zen 3 cores.
AMD_ZEN3_GROUPS: Dict[str, List[str]] = {
    "overview": [
        "instructions",
        "cycles",
        "L1-icache-load-misses",
        "L1-dcache-load-misses",
        "branch-misses",
    ],
    "opcache": [
        "instructions",
        "cycles",
        "op_cache_hit_miss.all_op_cache_accesses",
        "op_cache_hit_miss.op_cache_hit",
        "ic_oc_mode_switch.oc_ic_mode_switch",
    ],
    "icache": [
        "instructions",
        "cycles",
        "ic_tag_hit_miss.all_instruction_cache_accesses",
        "ic_tag_hit_miss.instruction_cache_miss",
        "ic_fw32_miss",
    ],
    "icache_fill": [
        "instructions",
        "cycles",
        "ic_fw32",
        "ic_cache_fill_l2",
        "ic_fetch_stall.ic_stall_any",
    ],
    "itlb": [
        "instructions",
        "cycles",
        "bp_l1_tlb_fetch_hit.if2m",
        "bp_l1_tlb_fetch_hit.if4k",
        "bp_l1_tlb_miss_l2_tlb_hit",
    ],
    "itlb2": [
        "instructions",
        "cycles",
        "iTLB-load-misses",
        "bp_l1_tlb_miss_l2_tlb_miss",
        "dTLB-load-misses",
    ],
    "branch": [
        "instructions",
        "cycles",
        "ex_ret_brn",
        "ex_ret_brn_misp",
        "ex_ret_brn_ind_misp",
    ],
    "branch2": [
        "instructions",
        "cycles",
        "ex_ret_near_ret",
        "ex_ret_near_ret_mispred",
        "bp_de_redirect",
    ],
    "dcache": [
        "instructions",
        "cycles",
        "ls_dc_accesses",
        "L1-dcache-load-misses",
        "ls_bad_status2.stli_other",
    ],
    "smc": [
        "instructions",
        "cycles",
        "l2_request_g2.smc_inval",
        "ic_cache_fill_sys",
    ],
}

GENERIC_GROUPS: Dict[str, List[str]] = {
    "overview": [
        "instructions",
        "cycles",
        "L1-icache-load-misses",
        "L1-dcache-load-misses",
        "branch-misses",
    ],
    "branch": [
        "instructions",
        "cycles",
        "branch-instructions",
        "branch-misses",
        "iTLB-load-misses",
    ],
}


def read_perf_paranoid() -> Optional[int]:
    p = Path("/proc/sys/kernel/perf_event_paranoid")
    try:
        return int(p.read_text(encoding="utf-8").strip())
    except Exception:
        return None


def detect_cpu_info() -> Dict[str, str]:
    info: Dict[str, str] = {"vendor": "", "model_name": ""}
    try:
        for line in Path("/proc/cpuinfo").read_text(encoding="utf-8", errors="replace").splitlines():
            if ":" not in line:
                continue
            k, v = [x.strip() for x in line.split(":", 1)]
            if k == "vendor_id" and not info["vendor"]:
                info["vendor"] = v
            elif k == "model name" and not info["model_name"]:
                info["model_name"] = v
            if info["vendor"] and info["model_name"]:
                break
    except Exception:
        pass
    return info


def available_pmu_events() -> set[str]:
    if not shutil.which("perf"):
        return set()
    try:
        res = subprocess.run(
            ["perf", "list", "hw", "cache", "pmu"],
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
            timeout=5,
        )
        events = set()
        for line in res.stdout.splitlines():
            line = line.strip()
            if not line or line.startswith("[") or line.endswith(":"):
                continue
            tok = line.split()[0]
            events.add(tok)
        return events
    except Exception:
        return set()


def probe_perf_events(events: List[str], user_only: bool = False) -> Tuple[bool, str]:
    if not shutil.which("perf"):
        return False, "'perf' binary not found in PATH."
    ev_arg = ",".join(f"{e}:u" if (user_only and ":" not in e) else e for e in events)
    res = subprocess.run(
        ["perf", "stat", "-x,", "-e", ev_arg, "--", "true"],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        text=True,
    )
    if res.returncode == 0:
        return True, ""
    return False, res.stderr.strip()


def select_event_groups(group_names: List[str], supported: set[str], cpu: Dict[str, str]) -> Dict[str, List[str]]:
    is_amd = "AMD" in cpu.get("vendor", "")
    table = AMD_ZEN3_GROUPS if is_amd else GENERIC_GROUPS

    selected: Dict[str, List[str]] = {}
    if group_names == ["all"]:
        chosen_names = list(table.keys())
    else:
        chosen_names = group_names

    for name in chosen_names:
        if name not in table:
            if name in GENERIC_GROUPS:
                evs = list(GENERIC_GROUPS[name])
            else:
                raise SystemExit(f"Unknown group '{name}'. Valid groups: {', '.join(list(table.keys()) + ['all'])}")
        else:
            evs = list(table[name])

        if supported:
            filtered = []
            for e in evs:
                if e in ("instructions", "cycles", "branch-instructions", "branch-misses",
                         "L1-icache-load-misses", "L1-dcache-load-misses", "iTLB-load-misses", "dTLB-load-misses"):
                    filtered.append(e)
                elif e in supported:
                    filtered.append(e)
            evs = filtered
        if len(evs) >= 2:
            selected[name] = evs
    return selected


def sample_jit_smaps(pid: int) -> Optional[Dict[str, Any]]:
    """Inspect /proc/<pid>/smaps for the JIT RWX code-cache arena(s)."""
    smaps_path = Path(f"/proc/{pid}/smaps")
    if not smaps_path.exists():
        return None
    try:
        text = smaps_path.read_text(encoding="utf-8", errors="replace")
    except Exception:
        return None

    arenas: List[Dict[str, Any]] = []
    cur: Optional[Dict[str, Any]] = None
    header_re = re.compile(r"^([0-9a-f]+)-([0-9a-f]+)\s+(\S+)\s+[0-9a-f]+\s+\S+\s+\d+(?:\s+(.*))?$")

    def _flush(entry: Optional[Dict[str, Any]]) -> None:
        if entry and entry.get("size_kb", 0) >= 65536 and "x" in entry.get("perms", ""):
            arenas.append(entry)

    for line in text.splitlines():
        m = header_re.match(line)
        if m:
            _flush(cur)
            cur = {
                "range": f"{m.group(1)}-{m.group(2)}",
                "perms": m.group(3),
                "path": (m.group(4) or "[anon]").strip(),
                "size_kb": 0,
                "rss_kb": 0,
                "anon_huge_kb": 0,
                "vm_flags": "",
            }
            continue
        if not cur or ":" not in line:
            continue
        k, v = [x.strip() for x in line.split(":", 1)]
        if k == "Size":
            cur["size_kb"] = int(v.split()[0])
        elif k == "Rss":
            cur["rss_kb"] = int(v.split()[0])
        elif k == "AnonHugePages":
            cur["anon_huge_kb"] = int(v.split()[0])
        elif k == "VmFlags":
            cur["vm_flags"] = v
    _flush(cur)

    if not arenas:
        return None
    total_size = sum(a["size_kb"] for a in arenas)
    total_rss = sum(a["rss_kb"] for a in arenas)
    total_thp = sum(a["anon_huge_kb"] for a in arenas)
    thp_pct = round((100.0 * total_thp / total_rss), 2) if total_rss > 0 else 0.0
    return {
        "arena_count": len(arenas),
        "total_size_mb": round(total_size / 1024.0, 2),
        "total_rss_mb": round(total_rss / 1024.0, 2),
        "anon_huge_mb": round(total_thp / 1024.0, 2),
        "thp_backing_pct": thp_pct,
        "arenas": arenas,
    }


def _ipc_call(sock_path: Path, method: str, timeout: float = 3.0) -> Optional[Dict[str, Any]]:
    if not sock_path.exists():
        return None
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.settimeout(timeout)
            s.connect(str(sock_path))
            s.sendall((json.dumps({"jsonrpc": "2.0", "id": 1, "method": method}) + "\n").encode("utf-8"))
            buf = bytearray()
            while True:
                chunk = s.recv(4096)
                if not chunk:
                    break
                buf.extend(chunk)
                if b"\n" in buf:
                    break
        if not buf:
            return None
        return json.loads(bytes(buf).split(b"\n", 1)[0].decode("utf-8")).get("result")
    except Exception:
        return None


def _stop_vm_cleanly(proc: subprocess.Popen, ipc_sock: Optional[Path]) -> None:
    if proc.poll() is not None:
        return
    if ipc_sock and ipc_sock.exists():
        _ipc_call(ipc_sock, "stop")
        deadline = time.monotonic() + 3.0
        while proc.poll() is None and time.monotonic() < deadline:
            time.sleep(0.1)
    if proc.poll() is None:
        try:
            os.killpg(proc.pid, signal.SIGTERM)
        except Exception:
            proc.terminate()
        try:
            proc.wait(timeout=2.5)
        except subprocess.TimeoutExpired:
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except Exception:
                proc.kill()
            proc.wait(timeout=2.0)


def _detect_results_log(vm_dir: Path) -> Optional[Path]:
    cfg_file = vm_dir / "86box.cfg"
    if not cfg_file.exists():
        return None
    cfg = configparser.ConfigParser(interpolation=None, strict=False)
    try:
        cfg.read(cfg_file)
        for sec in ("File (COM) #1", "File (COM 1)", "File (LPT 1)", "File (LPT) #1"):
            if cfg.has_section(sec) and cfg.has_option(sec, "path"):
                p = Path(cfg.get(sec, "path"))
                return p if p.is_absolute() else (vm_dir / p)
    except Exception:
        pass
    cand = vm_dir / "benchmark_results.log"
    return cand if cand.exists() else None


def parse_perf_stat_csv(stderr_text: str) -> Dict[str, Dict[str, float]]:
    """Parse 'perf stat -x,' output into {event_name: {'val': float, 'pct': float}}."""
    results: Dict[str, Dict[str, float]] = {}
    for raw in stderr_text.splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split(",")
        if len(parts) < 3:
            continue
        raw_val = parts[0].strip()
        if not raw_val or raw_val.startswith("<"):
            continue
        try:
            val = float(raw_val)
        except ValueError:
            continue
        ev_name = parts[2].strip().split(":")[0]
        pct = 100.0
        if len(parts) >= 5 and parts[4].strip():
            try:
                pct = float(parts[4].strip())
            except ValueError:
                pass
        if ev_name in results:
            results[ev_name]["val"] += val
            results[ev_name]["pct"] = min(results[ev_name]["pct"], pct)
        else:
            results[ev_name] = {"val": val, "pct": pct}
    return results


def compute_derived_metrics(counters: Dict[str, Dict[str, float]]) -> Dict[str, float]:
    def _v(name: str) -> Optional[float]:
        entry = counters.get(name)
        return entry["val"] if entry else None

    d: Dict[str, float] = {}
    insns = _v("instructions")
    cycles = _v("cycles")
    if insns and cycles:
        d["ipc"] = round(insns / cycles, 3)

    if insns and insns > 0:
        k_insns = insns / 1000.0
        for ev, key in (
            ("L1-icache-load-misses", "l1i_mpki"),
            ("L1-dcache-load-misses", "l1d_mpki"),
            ("iTLB-load-misses", "itlb_mpki"),
            ("dTLB-load-misses", "dtlb_mpki"),
            ("branch-misses", "branch_mpki"),
            ("ic_oc_mode_switch.oc_ic_mode_switch", "oc_ic_switch_per_ki"),
            ("ic_fw32_miss", "fw32_miss_mpki"),
            ("ic_cache_fill_l2", "ic_fill_l2_mpki"),
            ("ic_cache_fill_sys", "ic_fill_sys_mpki"),
            ("ic_fetch_stall.ic_stall_any", "ic_stall_cyc_pct_approx"),
            ("bp_l1_tlb_miss_l2_tlb_hit", "itlb_l1_miss_l2_hit_mpki"),
            ("bp_l1_tlb_miss_l2_tlb_miss", "itlb_pagewalk_mpki"),
            ("ex_ret_brn_ind_misp", "ind_br_misp_mpki"),
            ("ex_ret_near_ret_mispred", "near_ret_misp_mpki"),
            ("bp_de_redirect", "bp_de_redirect_mpki"),
            ("ls_bad_status2.stli_other", "stli_stall_mpki"),
            ("l2_request_g2.smc_inval", "smc_inval_per_ki"),
        ):
            val = _v(ev)
            if val is not None:
                if key == "ic_stall_cyc_pct_approx" and cycles:
                    d["ic_stall_pct_cycles"] = round(100.0 * val / cycles, 2)
                else:
                    d[key] = round(val / k_insns, 3)

    oc_acc = _v("op_cache_hit_miss.all_op_cache_accesses")
    oc_hit = _v("op_cache_hit_miss.op_cache_hit")
    if oc_acc and oc_hit is not None and oc_acc > 0:
        d["opcache_hit_pct"] = round(100.0 * oc_hit / oc_acc, 2)

    ic_acc = _v("ic_tag_hit_miss.all_instruction_cache_accesses")
    ic_miss = _v("ic_tag_hit_miss.instruction_cache_miss")
    if ic_acc and ic_miss is not None and ic_acc > 0:
        d["l1i_hit_pct"] = round(100.0 * (ic_acc - ic_miss) / ic_acc, 2)

    fw32 = _v("ic_fw32")
    fw32_miss = _v("ic_fw32_miss")
    if fw32 and fw32_miss is not None and fw32 > 0:
        d["fw32_miss_pct"] = round(100.0 * fw32_miss / fw32, 2)

    hit2m = _v("bp_l1_tlb_fetch_hit.if2m")
    hit4k = _v("bp_l1_tlb_fetch_hit.if4k")
    if hit2m is not None and hit4k is not None and (hit2m + hit4k) > 0:
        d["itlb_2m_fetch_share_pct"] = round(100.0 * hit2m / (hit2m + hit4k), 2)

    br_tot = _v("ex_ret_brn") or _v("branch-instructions")
    br_misp = _v("ex_ret_brn_misp") or _v("branch-misses")
    if br_tot and br_misp is not None and br_tot > 0:
        d["branch_mispred_pct"] = round(100.0 * br_misp / br_tot, 2)

    ret_tot = _v("ex_ret_near_ret")
    ret_misp = _v("ex_ret_near_ret_mispred")
    if ret_tot and ret_misp is not None and ret_tot > 0:
        d["near_ret_mispred_pct"] = round(100.0 * ret_misp / ret_tot, 2)

    return d


def build_86box_cmd(args: argparse.Namespace) -> Tuple[List[str], Optional[Path], Optional[Path]]:
    vm_dir = args.vm_dir
    roms_dir = args.roms
    cmd = [str(args.emu), "--noconfirm", "-P", str(vm_dir)]
    if roms_dir and roms_dir.exists():
        cmd.extend(["-R", str(roms_dir)])
    if getattr(args, "fast_forward", False):
        cmd.append("--fast-forward")
    log_path = vm_dir / "86box_pmu_run.log"
    cmd.extend(["-L", str(log_path)])

    results_log = _detect_results_log(vm_dir) if getattr(args, "bench", False) else None
    if results_log and results_log.exists():
        results_log.unlink()
    return cmd, results_log, log_path


def run_wrapped_86box(
    perf_mode: Optional[str],
    perf_args: List[str],
    perf_out_path: Optional[Path],
    args: argparse.Namespace,
    duration: Optional[float],
    stop_after: Optional[str],
    capture_stats: bool = True,
) -> Dict[str, Any]:
    emu_cmd, results_log, _ = build_86box_cmd(args)

    env = dict(os.environ)
    for k in ("BOX86_DUMP_BLOCKS", "BOX86_DUMP_PROFILE", "BOX86_HANG_DETECT"):
        env.pop(k, None)
    env["BOX86_PERF_MAP"] = "1"
    if not getattr(args, "no_headless", False):
        env["QT_QPA_PLATFORM"] = "offscreen"
        env["ALSOFT_DRIVERS"] = "null"

    stats_json_file: Optional[Path] = None
    ipc_sock_path: Optional[Path] = None
    if capture_stats:
        stats_json_file = Path(tempfile.gettempdir()) / f"86box-pmu-stats-{os.getpid()}.json"
        ipc_sock_path = Path(tempfile.gettempdir()) / f"86box-pmu-ipc-{os.getpid()}.sock"
        for p in (stats_json_file, ipc_sock_path):
            if p.exists():
                p.unlink()
        env["BOX86_STATS_JSON"] = str(stats_json_file)
        env["BOX86_IPC_SOCKET"] = str(ipc_sock_path)

    warmup_s = max(0.0, float(getattr(args, "warmup", 0.0) or 0.0))
    t0 = time.monotonic()
    emu_proc = subprocess.Popen(
        emu_cmd,
        env=env,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        start_new_session=True,
    )

    perf_proc: Optional[subprocess.Popen] = None
    perf_attach_time: Optional[float] = None
    perf_stderr_text = ""

    def _start_perf() -> None:
        nonlocal perf_proc, perf_attach_time
        if not perf_mode or perf_proc is not None or perf_out_path is None:
            return
        cmd = ["perf", perf_mode, *perf_args, "-p", str(emu_proc.pid), "-o", str(perf_out_path)]
        perf_proc = subprocess.Popen(
            cmd,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            text=True,
        )
        perf_attach_time = time.monotonic()

    if warmup_s == 0.0:
        _start_perf()

    smaps_info: Optional[Dict[str, Any]] = None
    completed_marker = False
    dynarec_stats: Dict[str, Any] = {}
    stop_target = stop_after.strip().lower() if stop_after else None

    def _capture_ipc_stats() -> None:
        nonlocal dynarec_stats
        if ipc_sock_path and ipc_sock_path.exists():
            res = _ipc_call(ipc_sock_path, "dynarec_get_stats")
            if res and isinstance(res.get("stats"), dict):
                dynarec_stats = res["stats"]

    def _stop_perf() -> None:
        nonlocal perf_stderr_text
        if perf_proc is None:
            return
        if perf_proc.poll() is None:
            perf_proc.send_signal(signal.SIGINT)
        try:
            _, perr = perf_proc.communicate(timeout=8.0)
            perf_stderr_text = perr or ""
        except subprocess.TimeoutExpired:
            perf_proc.kill()
            _, perr = perf_proc.communicate(timeout=2.0)
            perf_stderr_text = perr or ""

    try:
        while emu_proc.poll() is None:
            now = time.monotonic()
            elapsed = now - t0

            if perf_proc is None and perf_mode and elapsed >= warmup_s:
                _start_perf()

            if smaps_info is None and elapsed > max(3.0, warmup_s + 1.0):
                smaps_info = sample_jit_smaps(emu_proc.pid)

            perf_elapsed = (now - perf_attach_time) if perf_attach_time else 0.0
            if duration and perf_attach_time and perf_elapsed >= duration:
                _capture_ipc_stats()
                smaps_info = sample_jit_smaps(emu_proc.pid) or smaps_info
                _stop_perf()
                _stop_vm_cleanly(emu_proc, ipc_sock_path)
                break

            if results_log and results_log.exists():
                txt = results_log.read_text(encoding="latin1", errors="replace")
                if stop_target and re.search(rf"\[FINISH\]\s+{re.escape(stop_target)}", txt, re.IGNORECASE):
                    completed_marker = True
                    _capture_ipc_stats()
                    smaps_info = sample_jit_smaps(emu_proc.pid) or smaps_info
                    _stop_perf()
                    _stop_vm_cleanly(emu_proc, ipc_sock_path)
                    break
                if COMPLETION_MARKER in txt:
                    completed_marker = True
                    _capture_ipc_stats()
                    smaps_info = sample_jit_smaps(emu_proc.pid) or smaps_info
                    _stop_perf()
                    _stop_vm_cleanly(emu_proc, ipc_sock_path)
                    break

            if args.timeout and elapsed >= args.timeout:
                _capture_ipc_stats()
                smaps_info = sample_jit_smaps(emu_proc.pid) or smaps_info
                _stop_perf()
                _stop_vm_cleanly(emu_proc, ipc_sock_path)
                break

            time.sleep(0.15)
    finally:
        _stop_perf()
        _stop_vm_cleanly(emu_proc, ipc_sock_path)

    wall_s = round(time.monotonic() - t0, 3)

    if stats_json_file and stats_json_file.exists():
        try:
            dynarec_stats = json.loads(stats_json_file.read_text(encoding="utf-8"))
        except Exception:
            pass
    for p in (stats_json_file, ipc_sock_path):
        if p and p.exists():
            try:
                p.unlink()
            except Exception:
                pass

    perf_output_text = perf_stderr_text
    if perf_mode == "stat" and perf_out_path and perf_out_path.exists():
        try:
            perf_output_text = perf_out_path.read_text(encoding="utf-8", errors="replace")
        except Exception:
            pass

    return {
        "wall_clock_s": wall_s,
        "return_code": emu_proc.returncode,
        "completed_marker": completed_marker,
        "perf_output": perf_output_text,
        "smaps": smaps_info,
        "dynarec_stats": dynarec_stats,
    }


def cmd_stat(args: argparse.Namespace) -> None:
    cpu = detect_cpu_info()
    paranoid = read_perf_paranoid()
    supported = available_pmu_events()
    groups = select_event_groups(args.groups, supported, cpu)

    print("=" * 84)
    print(f"86Box Host PMU Pipeline Profiler | CPU: {cpu.get('model_name', 'Unknown')}")
    print(f"kernel.perf_event_paranoid = {paranoid} | Zero-perturbation mode (BOX86_PERF_MAP=1, DUMP_PROFILE=0)")
    print("=" * 84)

    first_group = next(iter(groups.values()))
    pmu_ok, pmu_err = probe_perf_events(first_group, user_only=args.user_only)
    if not pmu_ok:
        print(f"\n[!] Hardware PMU counters blocked by kernel (perf_event_paranoid={paranoid}).")
        print(f"    Detail: {pmu_err.splitlines()[-1] if pmu_err else 'EACCES'}")
        print("    Fix cleanly with: sudo sysctl -w kernel.perf_event_paranoid=1  (or -1 for full sampling)")
        if not args.allow_no_pmu:
            sys.exit(2)
        print("    Continuing with --allow-no-pmu (collecting JIT smaps THP + BOX86_STATS only)...\n")

    all_counters: Dict[str, Dict[str, float]] = {}
    pass_derived: Dict[str, float] = {}
    last_run: Dict[str, Any] = {}

    if not pmu_ok:
        run_res = run_wrapped_86box(None, [], None, args, args.duration, args.stop_after)
        last_run = run_res
    elif args.multi_pass or len(groups) == 1:
        ipc_samples: List[float] = []
        for gname, evs in groups.items():
            ev_arg = ",".join(f"{e}:u" if (args.user_only and ":" not in e) else e for e in evs)
            csv_tmp = Path(tempfile.gettempdir()) / f"86box-pmu-stat-{os.getpid()}-{gname}.csv"
            if csv_tmp.exists():
                csv_tmp.unlink()
            print(f"  -> Pass [{gname}]: {ev_arg}")
            try:
                run_res = run_wrapped_86box("stat", ["-x,", "-e", ev_arg], csv_tmp, args, args.duration, args.stop_after)
            finally:
                if csv_tmp.exists():
                    csv_tmp.unlink()
            parsed = parse_perf_stat_csv(run_res["perf_output"])
            local_derived = compute_derived_metrics(parsed)
            if "ipc" in local_derived:
                ipc_samples.append(local_derived["ipc"])
            for dk, dv in local_derived.items():
                if dk != "ipc":
                    pass_derived[dk] = dv
            for k, v in parsed.items():
                if k not in all_counters or (k not in ("instructions", "cycles")):
                    all_counters[k] = v
            last_run = run_res
        if ipc_samples:
            pass_derived["ipc"] = round(sum(ipc_samples) / len(ipc_samples), 3)
    else:
        flat_evs = []
        for evs in groups.values():
            for e in evs:
                if e not in flat_evs:
                    flat_evs.append(e)
        ev_arg = ",".join(f"{e}:u" if (args.user_only and ":" not in e) else e for e in flat_evs)
        csv_tmp = Path(tempfile.gettempdir()) / f"86box-pmu-stat-{os.getpid()}-mux.csv"
        if csv_tmp.exists():
            csv_tmp.unlink()
        print(f"  -> Multiplexed single pass ({len(flat_evs)} events)...")
        try:
            run_res = run_wrapped_86box("stat", ["-x,", "-e", ev_arg], csv_tmp, args, args.duration, args.stop_after)
        finally:
            if csv_tmp.exists():
                csv_tmp.unlink()
        all_counters = parse_perf_stat_csv(run_res["perf_output"])
        last_run = run_res

    derived = pass_derived if pass_derived else compute_derived_metrics(all_counters)
    smaps = last_run.get("smaps")
    dstats = last_run.get("dynarec_stats", {})

    print("\n--- JIT ARENA MEMORY & HUGEPAGE BACKING (/proc/<pid>/smaps) ---")
    if smaps:
        print(f"  RWX Arenas: {smaps['arena_count']} | Virtual: {smaps['total_size_mb']} MiB | "
              f"RSS: {smaps['total_rss_mb']} MiB | 2M AnonHugePages: {smaps['anon_huge_mb']} MiB "
              f"({smaps['thp_backing_pct']:.1f}% THP)")
    else:
        print("  (No >=64 MiB RWX JIT arena observed during sampling window)")

    if all_counters:
        print("\n--- RAW HOST PMU COUNTERS ---")
        for k in sorted(all_counters):
            entry = all_counters[k]
            print(f"  {k:<46} {int(entry['val']):>16,}  (active {entry['pct']:5.1f}%)")

        print("\n--- DERIVED HOST PIPELINE HEALTH RATIOS ---")
        order = [
            ("ipc", "IPC (Retired Insns / Cycle)", ".3f"),
            ("opcache_hit_pct", "Op Cache (uOp Cache) Hit Rate %", ".2f"),
            ("oc_ic_switch_per_ki", "OC -> IC Mode Switches / 1k Insns", ".3f"),
            ("l1i_hit_pct", "L1 Instruction Cache Hit Rate %", ".2f"),
            ("l1i_mpki", "L1-I Misses / 1k Insns (MPKI)", ".3f"),
            ("fw32_miss_pct", "32B Fetch Window L1-I Miss Rate %", ".2f"),
            ("fw32_miss_mpki", "32B Fetch Window Misses / 1k Insns", ".3f"),
            ("ic_fill_l2_mpki", "IC 64B Refills from L2 / 1k Insns", ".3f"),
            ("ic_fill_sys_mpki", "IC 64B Refills from Sys / 1k Insns", ".3f"),
            ("ic_stall_pct_cycles", "IC Fetch Pipe Stall (% of Cycles)", ".2f"),
            ("itlb_2m_fetch_share_pct", "L1 iTLB Fetch Hit 2M Hugepage Share %", ".2f"),
            ("itlb_mpki", "Generic iTLB Misses / 1k Insns (MPKI)", ".3f"),
            ("itlb_l1_miss_l2_hit_mpki", "L1 iTLB Miss -> L2 Hit / 1k Insns", ".3f"),
            ("itlb_pagewalk_mpki", "L1+L2 iTLB Miss PageWalk / 1k Insns", ".3f"),
            ("dtlb_mpki", "dTLB Load Misses / 1k Insns (MPKI)", ".3f"),
            ("branch_mispred_pct", "Branch Misprediction Rate %", ".2f"),
            ("branch_mpki", "Branch Mispredicts / 1k Insns (MPKI)", ".3f"),
            ("ind_br_misp_mpki", "Indirect Branch Mispredicts / 1k Insns", ".3f"),
            ("near_ret_mispred_pct", "Near RET Misprediction Rate %", ".2f"),
            ("near_ret_misp_mpki", "Near RET Mispredicts / 1k Insns", ".3f"),
            ("bp_de_redirect_mpki", "Decode Redirects / 1k Insns", ".3f"),
            ("l1d_mpki", "L1-D Cache Misses / 1k Insns (MPKI)", ".3f"),
            ("stli_stall_mpki", "Store-to-Load STLI Stalls / 1k Insns", ".3f"),
            ("smc_inval_per_ki", "L2 SMC Invalidation Probes / 1k Insns", ".4f"),
        ]
        for key, label, fmt in order:
            if key in derived:
                print(f"  {label:<44}: {format(derived[key], fmt)}")

    if dstats:
        print("\n--- DYNAREC SOFTWARE CONTEXT (BOX86_STATS) ---")
        gins = max(1, dstats.get("guest_insns_compiled", 0))
        print(f"  Wall clock: {last_run.get('wall_clock_s', 0):.2f}s | Compiles: {dstats.get('compiles_total', 0):,} | "
              f"Chunk overflows (>960B): {dstats.get('block_chunk_overflows', 0):,} | "
              f"Evictions: {dstats.get('evictions_random', 0) + dstats.get('evictions_overflow', 0):,}")
        print(f"  Host B/guest insn: {dstats.get('host_bytes_emitted', 0) / gins:.2f} | "
              f"Dispatch entries: {dstats.get('c_dispatch_entries', 0):,} "
              f"(misses={dstats.get('c_dispatch_misses', 0):,})")

    if args.output_json:
        payload = {
            "cpu": cpu,
            "paranoid": paranoid,
            "wall_clock_s": last_run.get("wall_clock_s"),
            "smaps": smaps,
            "counters": all_counters,
            "derived": derived,
            "dynarec_stats": dstats,
        }
        args.output_json.write_text(json.dumps(payload, indent=2), encoding="utf-8")
        print(f"\nSaved JSON report to {args.output_json}")


def parse_perf_report_breakdown(perf_data: Path, top_n: int = 20) -> Dict[str, Any]:
    res = subprocess.run(
        ["perf", "report", "--stdio", "--no-children", "-n", "-i", str(perf_data)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    if res.returncode != 0:
        raise RuntimeError(f"perf report failed: {res.stderr}")

    buckets: Dict[str, float] = defaultdict(float)
    threads: Dict[str, float] = defaultdict(float)
    top_symbols: List[Dict[str, Any]] = []
    top_jit_blocks: List[Dict[str, Any]] = []

    row_re = re.compile(r"^\s*([0-9.]+)%\s+(\d+)\s+(\S+)\s+(.+?)\s+\[\S+\]\s+(.+?)\s*$")
    for line in res.stdout.splitlines():
        m = row_re.match(line)
        if not m:
            continue
        pct = float(m.group(1))
        samples = int(m.group(2))
        comm = m.group(3)
        dso = m.group(4).strip()
        sym = m.group(5)

        if sym.startswith("jit_b"):
            cat = "JIT Compiled Blocks"
            if len(top_jit_blocks) < top_n:
                top_jit_blocks.append({"pct": pct, "samples": samples, "symbol": sym})
        elif sym.startswith("jit_") or dso.startswith("[JIT]"):
            cat = "JIT Runtime Stubs"
        elif dso == "86Box" or dso.endswith("/86Box"):
            cat = "86Box C Binary"
        elif dso.startswith("[kernel"):
            cat = "Linux Kernel"
        else:
            cat = "Host Shared Libraries"

        buckets[cat] += pct
        threads[comm] += pct
        if len(top_symbols) < top_n:
            top_symbols.append({"pct": pct, "samples": samples, "comm": comm, "category": cat, "dso": dso, "symbol": sym})

    return {"buckets": dict(buckets), "threads": dict(threads), "top_symbols": top_symbols, "top_jit_blocks": top_jit_blocks}


def cmd_record(args: argparse.Namespace) -> None:
    paranoid = read_perf_paranoid()
    perf_out = args.out or Path(tempfile.gettempdir()) / f"86box-{args.event.replace('.', '_')}.perf.data"
    rec_args = ["-k", "1"]
    if args.period:
        rec_args.extend(["-c", str(args.period)])
    else:
        rec_args.extend(["-F", str(args.freq)])
    if not args.no_callgraph:
        rec_args.append("-g")
    rec_args.extend(["-e", args.event])

    ok, err = probe_perf_events([args.event], user_only=False)
    if not ok:
        print(f"[!] Cannot sample '{args.event}' (perf_event_paranoid={paranoid}): {err.splitlines()[-1] if err else 'EACCES'}")
        print("    Fix cleanly with: sudo sysctl -w kernel.perf_event_paranoid=-1")
        sys.exit(2)

    print(f"Recording '{args.event}' -> {perf_out} (BOX86_PERF_MAP=1, DUMP_PROFILE=0)...")
    run_res = run_wrapped_86box("record", rec_args, perf_out, args, args.duration, args.stop_after, capture_stats=True)
    rep = parse_perf_report_breakdown(perf_out, top_n=args.top)

    print("\n--- SAMPLE ATTRIBUTION BY EXECUTION LAYER ---")
    for k, pct in sorted(rep["buckets"].items(), key=lambda kv: kv[1], reverse=True):
        print(f"  {k:<26}: {pct:6.2f}%")

    if rep.get("threads"):
        print("\n--- SAMPLE ATTRIBUTION BY THREAD ---")
        for k, pct in sorted(rep["threads"].items(), key=lambda kv: kv[1], reverse=True):
            print(f"  {k:<26}: {pct:6.2f}%")

    print(f"\n--- TOP {args.top} SYMBOLS ({args.event}) ---")
    for i, item in enumerate(rep["top_symbols"], 1):
        print(f"  #{i:<2} {item['pct']:6.2f}% ({item['samples']:>7,} samples)  [{item['category']:<20}] {item['symbol']}")

    if rep["top_jit_blocks"]:
        print(f"\n--- TOP {min(args.top, len(rep['top_jit_blocks']))} JIT BLOCKS ({args.event}) ---")
        for i, item in enumerate(rep["top_jit_blocks"], 1):
            print(f"  #{i:<2} {item['pct']:6.2f}% ({item['samples']:>7,} samples)  {item['symbol']}")

    if args.output_json:
        payload = {
            "event": args.event,
            "perf_data": str(perf_out),
            "wall_clock_s": run_res.get("wall_clock_s"),
            "smaps": run_res.get("smaps"),
            "report": rep,
        }
        args.output_json.write_text(json.dumps(payload, indent=2), encoding="utf-8")
        print(f"\nSaved record summary JSON to {args.output_json}")


def cmd_compare(args: argparse.Namespace) -> None:
    a = json.loads(args.base.read_text(encoding="utf-8"))
    b = json.loads(args.cand.read_text(encoding="utf-8"))
    da = a.get("derived", {})
    db = b.get("derived", {})

    print("=" * 84)
    print(f"86Box Host PMU Comparison: {args.base.name} vs {args.cand.name}")
    print("=" * 84)
    print(f"{'Metric':<42} | {'Baseline':>12} | {'Candidate':>12} | {'Delta':>10}")
    print("-" * 84)

    all_keys = sorted(set(da.keys()) | set(db.keys()))
    for k in all_keys:
        va = da.get(k)
        vb = db.get(k)
        sa = f"{va:.3f}" if va is not None else "-"
        sb = f"{vb:.3f}" if vb is not None else "-"
        if va and vb is not None and va != 0:
            pct = 100.0 * (vb - va) / va
            sdelta = f"{pct:+.1f}%"
        else:
            sdelta = "-"
        print(f"{k:<42} | {sa:>12} | {sb:>12} | {sdelta:>10}")


def add_common_vm_args(p: argparse.ArgumentParser) -> None:
    p.add_argument("--emu", type=Path, default=DEFAULT_EMU, help="Path to 86Box binary")
    p.add_argument("--vm-dir", type=Path, default=DEFAULT_BENCH_VM, help="VM directory containing 86box.cfg")
    p.add_argument("--roms", type=Path, default=DEFAULT_ROMS, help="Path to 86Box ROMs directory")
    p.add_argument("--bench", action="store_true", help="Stop automatically when DOS benchmark completion marker appears")
    p.add_argument("--stop-after", type=str, default=None, help="Stop after a specific DOS benchmark [FINISH] tag (e.g. doom, quake)")
    p.add_argument("--warmup", type=float, default=0.0, help="Seconds to wait before attaching perf (e.g. skip BIOS boot)")
    p.add_argument("--duration", type=float, default=None, help="Run for N seconds (after warmup) then send clean IPC stop")
    p.add_argument("--timeout", type=float, default=120.0, help="Hard timeout in seconds (default: 120)")
    p.add_argument("--fast-forward", action="store_true", help="Pass --fast-forward to 86Box")
    p.add_argument("--no-headless", action="store_true", help="Disable QT_QPA_PLATFORM=offscreen")
    p.add_argument("--output-json", type=Path, default=None, help="Write JSON results")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_stat = sub.add_parser("stat", help="Measure host PMU counters & JIT THP backing cleanly")
    add_common_vm_args(p_stat)
    p_stat.add_argument(
        "--groups",
        nargs="+",
        default=["overview"],
        help="PMU groups: overview, opcache, icache, icache_fill, itlb, itlb2, branch, branch2, dcache, smc, all",
    )
    p_stat.add_argument("--multi-pass", action="store_true", help="Run each PMU group in a separate unmultiplexed pass")
    p_stat.add_argument("--user-only", action="store_true", help="Append :u modifier to events (user-space only)")
    p_stat.add_argument("--allow-no-pmu", action="store_true", help="Still collect JIT smaps + BOX86_STATS if PMU events are blocked")

    p_rec = sub.add_parser("record", help="Sample hot JIT blocks & C functions via perf record + BOX86_PERF_MAP=1")
    add_common_vm_args(p_rec)
    p_rec.add_argument("-e", "--event", default="cycles", help="PMU event to sample (e.g. cycles, ic_tag_hit_miss.instruction_cache_miss, op_cache_hit_miss.op_cache_miss, ex_ret_brn_misp)")
    p_rec.add_argument("-F", "--freq", type=int, default=999, help="Sampling frequency in Hz (default: 999)")
    p_rec.add_argument("-c", "--period", type=int, default=None, help="Sample every N events instead of -F")
    p_rec.add_argument("--no-callgraph", action="store_true", help="Disable DWARF/FP -g callgraph capture")
    p_rec.add_argument("-o", "--out", type=Path, default=None, help="Output perf.data path")
    p_rec.add_argument("--top", type=int, default=20, help="Top N symbols / JIT blocks to print")

    p_cmp = sub.add_parser("compare", help="Compare two saved stat JSON reports")
    p_cmp.add_argument("base", type=Path)
    p_cmp.add_argument("cand", type=Path)

    args = parser.parse_args()
    if args.cmd == "stat":
        cmd_stat(args)
    elif args.cmd == "record":
        cmd_record(args)
    elif args.cmd == "compare":
        cmd_compare(args)


if __name__ == "__main__":
    main()
