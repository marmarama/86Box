#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""86Box Automated Full-System Dynarec Benchmarking Harness.

Runs guest DOS benchmarks under 86Box headlessly, captures real-time output
redirected through COM1 (serial) to a host log file, and compares old vs. new dynarec.
"""

from __future__ import annotations

import argparse
import configparser
import json
import os
from pathlib import Path
import re
import resource
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
from typing import Any, Dict, List, Optional


COLOR_RESET = "\033[0m"
COLOR_BOLD = "\033[1m"
COLOR_GREEN = "\033[32m"
COLOR_RED = "\033[31m"
COLOR_CYAN = "\033[36m"
COLOR_YELLOW = "\033[33m"

COMPLETION_MARKER = "=== BENCHMARK SUITE COMPLETE ==="


def format_delta(old_val: float, new_val: float, higher_is_better: bool = True) -> str:
    """Format a percentage delta with color indication."""
    if old_val == 0:
        return "N/A"
    diff = ((new_val - old_val) / old_val) * 100.0
    improved = diff > 0 if higher_is_better else diff < 0
    color = COLOR_GREEN if improved else (COLOR_RED if abs(diff) > 1.0 else COLOR_YELLOW)
    sign = "+" if diff > 0 else ""
    return f"{color}{sign}{diff:.1f}%{COLOR_RESET}"


def get_quake_log_len(vm_dir: Optional[Path]) -> int:
    """Get the current character length of QCONSOLE.LOG in the VHD."""
    if not vm_dir:
        return 0
    vhd_path = vm_dir / "benchmark-c.vhd"
    if not vhd_path.exists():
        return 0
    try:
        out = subprocess.check_output(
            ["7z", "e", "-so", str(vhd_path), "bench/quake/ID1/QCONSOLE.LOG"],
            stderr=subprocess.DEVNULL,
            timeout=2,
        ).decode("latin1", errors="replace")
        return len(out)
    except Exception:
        return 0


def check_quake_log(vm_dir: Optional[Path], min_offset: int = 0) -> Optional[Dict[str, Any]]:
    """Inspect QCONSOLE.LOG from the VHD image if available."""
    if not vm_dir:
        return None
    vhd_path = vm_dir / "benchmark-c.vhd"
    if not vhd_path.exists():
        return None
    try:
        out = subprocess.check_output(
            ["7z", "e", "-so", str(vhd_path), "bench/quake/ID1/QCONSOLE.LOG"],
            stderr=subprocess.DEVNULL,
            timeout=2,
        ).decode("latin1", errors="replace")
        target_text = out[min_offset:] if min_offset > 0 else out
        matches = list(re.finditer(r"(\d+)\s+frames\s+([0-9.]+)\s+seconds\s+([0-9.]+)\s+fps", target_text, re.IGNORECASE))
        if matches:
            m = matches[-1]
            return {
                "quake_frames": int(m.group(1)),
                "quake_seconds": float(m.group(2)),
                "quake_fps": float(m.group(3)),
            }
    except Exception:
        pass
    return None


def parse_serial_log(log_path: Path, vm_dir: Optional[Path] = None, min_quake_offset: int = 0) -> Dict[str, Any]:
    """Parse benchmark scores from the guest serial (COM1) output log."""
    if not log_path.exists():
        return {}

    content = log_path.read_text(encoding="latin1", errors="replace").strip()
    if not content:
        return {}

    results: Dict[str, Any] = {}

    # Extract test sections if present
    sections: Dict[str, str] = {}
    tokens = re.split(r"\[START\]\s+([A-Za-z0-9_]+)", content, flags=re.IGNORECASE)
    for i in range(1, len(tokens), 2):
        sec_name = tokens[i].lower()
        sec_body = tokens[i + 1] if i + 1 < len(tokens) else ""
        tkey = "doom" if "doom" in sec_name else ("quake" if "quake" in sec_name else ("pcpbench" if "pcp" in sec_name else ("dhrystone" if "dhry" in sec_name else sec_name)))
        sections[tkey] = sec_body

    # 1. Quake Timedemo (e.g. "3692 frames 42.1 seconds 87.7 fps")
    quake_text = sections.get("quake", content)
    quake_matches = list(re.finditer(r"(\d+)\s+frames\s+([0-9.]+)\s+seconds\s+([0-9.]+)\s+fps", quake_text, re.IGNORECASE))
    if quake_matches:
        qm = quake_matches[-1]
        results["quake_frames"] = int(qm.group(1))
        results["quake_seconds"] = float(qm.group(2))
        results["quake_fps"] = float(qm.group(3))
    elif vm_dir and min_quake_offset > 0:
        q_disk = check_quake_log(vm_dir, min_offset=min_quake_offset)
        if q_disk:
            results.update(q_disk)

    # 2. Doom Timedemo (e.g. "timed 2134 gametics in 1234 realtics" or "realtics = 1234")
    doom_text = sections.get("doom", content)
    doom_match = re.search(r"timed\s+(\d+)\s+gametics\s+in\s+(\d+)\s+realtics", doom_text, re.IGNORECASE)
    if doom_match:
        gametics = int(doom_match.group(1))
        realtics = int(doom_match.group(2))
        fps = (gametics * 35.0) / realtics if realtics > 0 else 0.0
        results["doom_gametics"] = gametics
        results["doom_fps"] = round(fps, 2)
        results["doom_realtics"] = realtics
    else:
        realtics_match = re.search(r"realtics\s*=\s*(\d+)", doom_text, re.IGNORECASE)
        if realtics_match:
            realtics = int(realtics_match.group(1))
            fps = (2134 * 35.0) / realtics if realtics > 0 else 0.0
            results["doom_gametics"] = 2134
            results["doom_fps"] = round(fps, 2)
            results["doom_realtics"] = realtics

    # 3. PCPBench (e.g. "Frame rate: 58.3 fps" or "58.3 fps")
    pcp_text = sections.get("pcpbench", content)
    pcp_match = re.search(r"([0-9.]+)\s*(?:fps|frames/sec)", pcp_text, re.IGNORECASE)
    if pcp_match and "quake_fps" not in pcp_text:
        results["pcpbench_fps"] = float(pcp_match.group(1))

    # 4. Dhrystone 2.1 (e.g. "Dhrystones per Second: 450000" or "VAX MIPS rating = 256.1")
    dhry_text = sections.get("dhrystone", content)
    dhry_match = re.search(r"Dhrystones\s+(?:per\s+Second|/\s*second):\s*([0-9.]+)", dhry_text, re.IGNORECASE)
    if dhry_match:
        results["dhrystones_per_sec"] = float(dhry_match.group(1))
    vax_match = re.search(r"VAX\s+MIPS\s*(?:rating)?\s*[=:]\s*([0-9.]+)", dhry_text, re.IGNORECASE)
    if vax_match:
        results["dhrystone_vax_mips"] = float(vax_match.group(1))

    results["completed"] = (COMPLETION_MARKER in content)
    return results


def parse_perf_stat(output: str) -> Dict[str, float]:
    """Parse hardware counter metrics from perf stat stderr output."""
    metrics: Dict[str, float] = {}
    patterns = {
        "instructions": r"^([0-9,]+)\s+instructions(?:\s|$|:)",
        "cycles": r"^([0-9,]+)\s+cycles(?:\s|$|:)",
        "l1_icache_misses": r"^([0-9,]+)\s+L1-icache-load-misses",
        "l1_dcache_misses": r"^([0-9,]+)\s+L1-dcache-load-misses",
        "branch_misses": r"^([0-9,]+)\s+branch-misses",
        "itlb_misses": r"^([0-9,]+)\s+iTLB-load-misses",
    }
    for raw_line in output.splitlines():
        line = raw_line.strip()
        if not line or "<not" in line:
            continue
        for key, pat in patterns.items():
            m = re.match(pat, line)
            if m:
                metrics[key] = float(m.group(1).replace(",", ""))
                break
    if metrics.get("instructions") and metrics.get("cycles"):
        metrics["ipc"] = round(metrics["instructions"] / metrics["cycles"], 3)
    return metrics


def _ipc_call(sock_path: Path, method: str, params: Optional[Dict[str, Any]] = None, timeout: float = 3.0) -> Optional[Dict[str, Any]]:
    """Send a single JSON-RPC request to an 86Box Unix IPC socket."""
    if not sock_path.exists():
        return None
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.settimeout(timeout)
            s.connect(str(sock_path))
            payload = {"jsonrpc": "2.0", "id": 1, "method": method}
            if params is not None:
                payload["params"] = params
            s.sendall((json.dumps(payload) + "\n").encode("utf-8"))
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
        resp = json.loads(bytes(buf).split(b"\n", 1)[0].decode("utf-8"))
        return resp.get("result")
    except Exception:
        return None


def _finish_vm_process(proc: subprocess.Popen, ipc_sock: Optional[Path], wait_self_exit: float = 2.0) -> None:
    """Wait briefly for clean guest shutdown; otherwise quit cleanly via IPC stop so atexit flushes stats."""
    deadline = time.monotonic() + wait_self_exit
    while proc.poll() is None and time.monotonic() < deadline:
        time.sleep(0.1)
    if proc.poll() is not None:
        return
    if ipc_sock and ipc_sock.exists():
        _ipc_call(ipc_sock, "stop")
        deadline = time.monotonic() + 3.0
        while proc.poll() is None and time.monotonic() < deadline:
            time.sleep(0.1)
    if proc.poll() is None:
        proc.terminate()


def capture_screenshot(out_path: Path) -> bool:
    """Capture a host screen/window screenshot using spectacle or similar tool."""
    out_path.parent.mkdir(parents=True, exist_ok=True)
    try:
        if shutil.which("spectacle"):
            res = subprocess.run(
                ["spectacle", "-b", "-n", "-o", str(out_path)],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=5,
            )
            return res.returncode == 0
    except Exception:
        pass
    return False


def handle_breakpoint(
    proc: subprocess.Popen,
    breakpoint_type: str,
    test_name: str,
    results_file: Path,
    interactive: bool = False,
    screenshot_dir: Optional[Path] = None,
) -> bool:
    """Pause emulator with SIGSTOP, display telemetry, take screenshot, and prompt if interactive.
    Returns True to resume with SIGCONT, False to terminate the VM.
    """
    try:
        proc.send_signal(signal.SIGSTOP)
    except Exception as e:
        print(f"  {COLOR_RED}Failed to send SIGSTOP: {e}{COLOR_RESET}")

    timestamp = time.strftime("%Y%m%d_%H%M%S")
    print("\n" + "=" * 76)
    print(f"{COLOR_YELLOW}{COLOR_BOLD}[BREAKPOINT TRIGGERED]{COLOR_RESET} Phase: {COLOR_BOLD}{breakpoint_type.upper()}{COLOR_RESET} | Test: {COLOR_CYAN}{COLOR_BOLD}{test_name.upper()}{COLOR_RESET}")
    print(f"Emulator process (PID {proc.pid}) paused ({COLOR_BOLD}SIGSTOP{COLOR_RESET}).")

    if screenshot_dir:
        clean_type = breakpoint_type.replace(" ", "_").replace("(", "").replace(")", "").replace("/", "_")
        ss_path = screenshot_dir / f"bp_{test_name}_{clean_type}_{timestamp}.png"
        if capture_screenshot(ss_path):
            print(f"Screenshot captured: {COLOR_GREEN}{ss_path}{COLOR_RESET}")

    if results_file.exists():
        lines = [l for l in results_file.read_text(encoding="latin1", errors="replace").splitlines() if l.strip()]
        tail = lines[-10:] if len(lines) > 10 else lines
        print("-" * 76)
        print("Recent Serial Telemetry:")
        for l in tail:
            print(f"  {COLOR_CYAN}|{COLOR_RESET} {l}")
        print("-" * 76)

    should_continue = True
    if interactive:
        while True:
            try:
                ans = input(f"{COLOR_BOLD}[c]ontinue, [s]creenshot, [t]ail log, [q]uit & collect results? {COLOR_RESET}").strip().lower()
            except (EOFError, KeyboardInterrupt):
                ans = 'q'

            if ans in ('c', ''):
                should_continue = True
                break
            elif ans == 's':
                if screenshot_dir:
                    new_ss = screenshot_dir / f"bp_{test_name}_{time.strftime('%Y%m%d_%H%M%S')}.png"
                    if capture_screenshot(new_ss):
                        print(f"New screenshot saved: {new_ss}")
            elif ans == 't':
                if results_file.exists():
                    print("\n--- Full Serial Log ---")
                    print(results_file.read_text(encoding="latin1", errors="replace"))
                    print("-----------------------\n")
            elif ans == 'q':
                should_continue = False
                break
            else:
                print("Options: 'c' to continue, 's' to screenshot, 't' to tail, 'q' to quit.")
    else:
        print("Non-interactive mode: resuming execution after breakpoint logging...")
        time.sleep(1.0)

    if should_continue:
        print(f"Resuming emulator ({COLOR_GREEN}SIGCONT{COLOR_RESET})...\n")
        try:
            proc.send_signal(signal.SIGCONT)
        except Exception:
            pass
        return True
    else:
        print(f"Stopping emulator run early on user request...")
        return False


def run_instance(
    emulator_bin: Path,
    vm_dir: Path,
    results_file: Path,
    timeout: float = 180.0,
    roms_dir: Optional[Path] = None,
    use_perf: bool = False,
    perf_record_path: Optional[Path] = None,
    use_stats: bool = False,
    headless: bool = True,
    break_before: Optional[List[str]] = None,
    break_after: Optional[List[str]] = None,
    stop_after: Optional[str] = None,
    per_test_timeout: float = 60.0,
    interactive: bool = False,
    screenshot_dir: Optional[Path] = None,
    fast_forward: bool = False,
) -> Dict[str, Any]:
    """Execute a single run of 86Box with real-time telemetry, breakpoints, and hang detection."""
    if results_file.exists():
        results_file.unlink()

    env = dict(os.environ)
    if headless:
        env["QT_QPA_PLATFORM"] = "offscreen"
        env["ALSOFT_DRIVERS"] = "null"

    stats_json_file: Optional[Path] = None
    ipc_sock_path: Optional[Path] = None
    if use_stats:
        stats_json_file = Path(tempfile.gettempdir()) / f"86box-bench-stats-{os.getpid()}.json"
        ipc_sock_path = Path(tempfile.gettempdir()) / f"86box-bench-ipc-{os.getpid()}.sock"
        for p in (stats_json_file, ipc_sock_path):
            if p.exists():
                p.unlink()
        env["BOX86_STATS_JSON"] = str(stats_json_file)
        env["BOX86_IPC_SOCKET"] = str(ipc_sock_path)

    if perf_record_path:
        env["BOX86_PERF_MAP"] = "1"

    cmd: List[str] = []
    if perf_record_path:
        cmd.extend([
            "perf", "record",
            "-g", "-k", "1", "-F", "999",
            "-o", str(perf_record_path),
            "--",
        ])
    elif use_perf:
        # Check whether hardware PMU events are permitted (perf_event_paranoid <= 2).
        probe = subprocess.run(
            ["perf", "stat", "-e", "instructions,cycles", "true"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        if probe.returncode == 0:
            cmd.extend([
                "perf", "stat",
                "-e", "instructions,cycles,L1-icache-load-misses,L1-dcache-load-misses,branch-misses,iTLB-load-misses",
            ])
        else:
            print(f"  {COLOR_YELLOW}Warning: 'perf stat' hardware PMU events blocked by host kernel (perf_event_paranoid); running with rusage/wall-clock + dynarec_stats only.{COLOR_RESET}")
            use_perf = False

    cmd.append(str(emulator_bin))
    cmd.extend(["-P", str(vm_dir)])
    if roms_dir:
        cmd.extend(["-R", str(roms_dir)])
    if fast_forward:
        cmd.append("--fast-forward")

    log_path = vm_dir / "86box_run.log"
    cmd.extend(["-L", str(log_path)])

    print(f"  {COLOR_CYAN}Running:{COLOR_RESET} {' '.join(cmd)}")
    ru_before = resource.getrusage(resource.RUSAGE_CHILDREN)
    start_time = time.monotonic()

    proc = subprocess.Popen(
        cmd,
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )

    break_before_set = {t.strip().lower() for t in (break_before or []) if t.strip()}
    break_after_set = {t.strip().lower() for t in (break_after or []) if t.strip()}
    stop_after_target = stop_after.strip().lower() if stop_after else None

    started_tests = set()
    finished_tests = set()
    test_starts: Dict[str, float] = {}
    test_host_seconds: Dict[str, float] = {}
    current_test: Optional[str] = None
    current_test_start: Optional[float] = None
    completed = False
    quake_log_start_len = get_quake_log_len(vm_dir)
    dynarec_stats: Dict[str, Any] = {}

    processed_lines = 0
    should_terminate = False

    def _capture_ipc_stats() -> None:
        nonlocal dynarec_stats
        if ipc_sock_path and ipc_sock_path.exists():
            res = _ipc_call(ipc_sock_path, "dynarec_get_stats")
            if res and isinstance(res.get("stats"), dict):
                dynarec_stats = res["stats"]

    try:
        while proc.poll() is None:
            now = time.monotonic()
            if now - start_time > timeout:
                print(f"  {COLOR_RED}Timeout reached ({timeout}s)! Terminating...{COLOR_RESET}")
                _capture_ipc_stats()
                _finish_vm_process(proc, ipc_sock_path, wait_self_exit=0.1)
                break

            # Poll results file for test lifecycle and completion
            if results_file.exists():
                text = results_file.read_text(encoding="latin1", errors="replace")

                all_lines = text.splitlines()
                new_lines = all_lines[processed_lines:]
                processed_lines = len(all_lines)

                for line in new_lines:
                    # Match [START] <test>
                    start_match = re.search(r"\[START\]\s+([A-Za-z0-9_]+)", line, re.IGNORECASE)
                    if start_match:
                        raw_name = start_match.group(1).lower()
                        tname = "doom" if "doom" in raw_name else ("quake" if "quake" in raw_name else ("pcpbench" if "pcp" in raw_name else ("dhrystone" if "dhry" in raw_name else raw_name)))

                        # Check for unexpected reboot
                        if tname in finished_tests:
                            print(f"\n  {COLOR_RED}{COLOR_BOLD}[REBOOT / TRIPLE FAULT DETECTED]{COLOR_RESET} Test '{tname}' re-executed after completion!")
                            cont = handle_breakpoint(proc, "reboot_detected", tname, results_file, interactive, screenshot_dir)
                            if not cont:
                                _capture_ipc_stats()
                                _finish_vm_process(proc, ipc_sock_path, wait_self_exit=0.1)
                                should_terminate = True
                                break

                        if tname not in started_tests:
                            started_tests.add(tname)
                            current_test = tname
                            current_test_start = now
                            test_starts[tname] = now
                            print(f"  [{COLOR_CYAN}START{COLOR_RESET}] {tname.upper()}")
                            if tname == "quake":
                                quake_log_start_len = get_quake_log_len(vm_dir)
                            if tname in break_before_set:
                                cont = handle_breakpoint(proc, "before", tname, results_file, interactive, screenshot_dir)
                                if not cont:
                                    _capture_ipc_stats()
                                    _finish_vm_process(proc, ipc_sock_path, wait_self_exit=0.1)
                                    should_terminate = True
                                    break
                                resume_t = time.monotonic()
                                current_test_start = resume_t
                                test_starts[tname] = resume_t

                    # Match [FINISH] <test>
                    finish_match = re.search(r"\[FINISH\]\s+([A-Za-z0-9_]+)", line, re.IGNORECASE)
                    if finish_match:
                        raw_name = finish_match.group(1).lower()
                        tname = "doom" if "doom" in raw_name else ("quake" if "quake" in raw_name else ("pcpbench" if "pcp" in raw_name else ("dhrystone" if "dhry" in raw_name else raw_name)))
                        if tname not in finished_tests:
                            finished_tests.add(tname)
                            if tname in test_starts:
                                dur = round(now - test_starts[tname], 3)
                                test_host_seconds[tname] = dur
                                print(f"  [{COLOR_GREEN}FINISH{COLOR_RESET}] {tname.upper()} ({dur:.2f}s host)")
                            else:
                                print(f"  [{COLOR_GREEN}FINISH{COLOR_RESET}] {tname.upper()}")
                            if current_test == tname:
                                current_test = None
                                current_test_start = None

                            if stop_after_target and tname == stop_after_target:
                                print(f"\n  {COLOR_GREEN}{COLOR_BOLD}[STOP-AFTER HIT]{COLOR_RESET} Finished target test '{tname}'. Stopping run.")
                                completed = True
                                _capture_ipc_stats()
                                _finish_vm_process(proc, ipc_sock_path, wait_self_exit=1.5)
                                should_terminate = True
                                break

                            if tname in break_after_set:
                                cont = handle_breakpoint(proc, "after", tname, results_file, interactive, screenshot_dir)
                                if not cont:
                                    _capture_ipc_stats()
                                    _finish_vm_process(proc, ipc_sock_path, wait_self_exit=0.1)
                                    should_terminate = True
                                    break

                if should_terminate:
                    break

                # Check completion marker after processing new lines in this poll batch
                if COMPLETION_MARKER in text:
                    completed = True
                    _capture_ipc_stats()
                    _finish_vm_process(proc, ipc_sock_path, wait_self_exit=2.5)
                    break

            # Quake special handling: poll QCONSOLE.LOG since Quake loops demos without exiting
            if current_test == "quake":
                q_res = check_quake_log(vm_dir, min_offset=quake_log_start_len)
                if q_res:
                    if "quake" in test_starts:
                        test_host_seconds["quake"] = round(now - test_starts["quake"], 3)
                    print(f"\n  {COLOR_GREEN}{COLOR_BOLD}[QUAKE TIMEDEMO COMPLETED]{COLOR_RESET} {q_res['quake_frames']} frames in {q_res['quake_seconds']}s = {COLOR_CYAN}{COLOR_BOLD}{q_res['quake_fps']} FPS{COLOR_RESET}")
                    finished_tests.add("quake")
                    current_test = None
                    current_test_start = None
                    completed = True
                    _capture_ipc_stats()
                    _finish_vm_process(proc, ipc_sock_path, wait_self_exit=1.0)
                    break

            # Hang detection: check per-test timeout
            if current_test and current_test_start and per_test_timeout > 0:
                if (now - current_test_start) > per_test_timeout:
                    print(f"\n  {COLOR_RED}{COLOR_BOLD}[PER-TEST TIMEOUT]{COLOR_RESET} Test '{current_test}' exceeded {per_test_timeout}s without completing!")
                    cont = handle_breakpoint(proc, f"timeout ({per_test_timeout}s)", current_test, results_file, interactive, screenshot_dir)
                    if not cont or not interactive:
                        _capture_ipc_stats()
                        _finish_vm_process(proc, ipc_sock_path, wait_self_exit=0.1)
                        break
                    else:
                        current_test_start = time.monotonic()

            time.sleep(0.1)

        try:
            stdout, stderr = proc.communicate(timeout=2)
        except subprocess.TimeoutExpired:
            proc.kill()
            stdout, stderr = proc.communicate(timeout=2)
    except Exception as e:
        proc.kill()
        stdout, stderr = proc.communicate()
        print(f"  {COLOR_RED}Error during execution: {e}{COLOR_RESET}")

    wall_clock = time.monotonic() - start_time
    ru_after = resource.getrusage(resource.RUSAGE_CHILDREN)
    host_user_s = round(max(0.0, ru_after.ru_utime - ru_before.ru_utime), 3)
    host_sys_s = round(max(0.0, ru_after.ru_stime - ru_before.ru_stime), 3)

    if proc.returncode and not completed and stderr:
        tail = "\n".join(stderr.strip().splitlines()[-10:])
        print(f"  {COLOR_RED}Emulator exited with code {proc.returncode}. Last stderr:{COLOR_RESET}\n{tail}")

    if stats_json_file and stats_json_file.exists():
        try:
            dynarec_stats = json.loads(stats_json_file.read_text(encoding="utf-8"))
        except Exception:
            pass
    for tmp_p in (stats_json_file, ipc_sock_path):
        if tmp_p and tmp_p.exists():
            try:
                tmp_p.unlink()
            except Exception:
                pass

    perf_data = parse_perf_stat(stderr) if use_perf else {}
    guest_results = parse_serial_log(results_file, vm_dir, min_quake_offset=quake_log_start_len)

    host_metrics: Dict[str, Any] = {f"{k}_host_s": v for k, v in test_host_seconds.items()}
    host_metrics["host_user_s"] = host_user_s
    host_metrics["host_sys_s"] = host_sys_s
    if test_host_seconds.get("doom", 0) > 0:
        gametics = guest_results.get("doom_gametics", 2134)
        host_metrics["doom_host_fps"] = round(gametics / test_host_seconds["doom"], 2)
    if test_host_seconds.get("quake", 0) > 0 and guest_results.get("quake_frames"):
        host_metrics["quake_host_fps"] = round(guest_results["quake_frames"] / test_host_seconds["quake"], 2)

    return {
        "wall_clock_seconds": round(wall_clock, 3),
        "return_code": proc.returncode,
        "guest_results": guest_results,
        "host_metrics": host_metrics,
        "perf_data": perf_data,
        "dynarec_stats": dynarec_stats,
        "perf_record_path": str(perf_record_path) if perf_record_path else None,
        "completed": completed or guest_results.get("completed", False),
    }


def inject_guest_files(disk_image: Path, script_dir: Path) -> bool:
    """Inject AUTOEXEC.BAT and POWEROFF.COM into a FAT virtual disk using mtools."""
    if not shutil.which("mcopy"):
        print(f"{COLOR_YELLOW}mcopy not found in PATH; skipping disk injection.{COLOR_RESET}")
        return False

    autoexec = script_dir / "AUTOEXEC.BAT"
    poweroff = script_dir / "POWEROFF.COM"

    if not autoexec.exists() or not poweroff.exists():
        print(f"{COLOR_RED}AUTOEXEC.BAT or POWEROFF.COM missing from {script_dir}{COLOR_RESET}")
        return False

    try:
        # Copy to root of disk image (both AUTOEXEC.BAT and FDAUTO.BAT for MS-DOS / FreeDOS compatibility)
        subprocess.run(["mcopy", "-o", "-i", str(disk_image), str(autoexec), "::AUTOEXEC.BAT"], check=True)
        subprocess.run(["mcopy", "-o", "-i", str(disk_image), str(autoexec), "::FDAUTO.BAT"], check=True)
        subprocess.run(["mcopy", "-o", "-i", str(disk_image), str(poweroff), "::POWEROFF.COM"], check=True)
        print(f"{COLOR_GREEN}Successfully injected AUTOEXEC.BAT, FDAUTO.BAT, and POWEROFF.COM into {disk_image.name}{COLOR_RESET}")
        return True
    except subprocess.CalledProcessError as e:
        print(f"{COLOR_RED}Failed to inject files into disk: {e}{COLOR_RESET}")
        return False


def _print_row(metric: str, old_v: float, new_v: float, fmt: str = ".2f", higher_is_better: bool = True):
    s_old = format(old_v, fmt) if old_v is not None else "-"
    s_new = format(new_v, fmt) if new_v is not None else "-"
    delta = format_delta(old_v or 0.0, new_v or 0.0, higher_is_better)
    print(f"{metric:<34} | {s_old:<15} | {s_new:<15} | {delta:<10}")


def print_single_summary(label: str, res: Dict[str, Any]):
    """Print detailed host, perf, and zero-perturbation dynarec summary for a single run."""
    g = res.get("guest_results", {})
    h = res.get("host_metrics", {})
    p = res.get("perf_data", {})
    s = res.get("dynarec_stats", {})

    print("\n" + "=" * 80)
    print(f"{COLOR_BOLD}86Box Benchmark Telemetry Summary ({label}){COLOR_RESET}")
    print("=" * 80)
    print(f"  Total Wall-Clock : {res.get('wall_clock_seconds', 0):.3f}s | Guest Scores: {g}")
    if h:
        parts = [f"{k}={v}" for k, v in sorted(h.items())]
        print(f"  Host Splits/Rate : {', '.join(parts)}")
    if p:
        p_parts = []
        for k in ("instructions", "cycles", "ipc", "l1_icache_misses", "l1_dcache_misses", "branch_misses", "itlb_misses"):
            if k in p:
                val = p[k]
                p_parts.append(f"{k}={val:.3f}" if k == "ipc" else f"{k}={int(val):,}")
        print(f"  Perf Counters    : {' | '.join(p_parts)}")
    if s:
        comp = max(1, s.get("compiles_total", 0))
        gins = max(1, s.get("guest_insns_compiled", 0))
        rb_el = s.get("uops_rebuild_c_elided", 0)
        rb_tot = rb_el + s.get("uops_rebuild_c_emitted", 0)
        print(
            f"  Cache & Churn    : compiles={s.get('compiles_total', 0)} "
            f"(fresh={s.get('compiles_fresh', 0)}, smc={s.get('compiles_smc_dirty', 0)}, "
            f"page_inv={s.get('invalidates_smc_page', 0)}, byte_inv={s.get('invalidates_smc_byte', 0)}, "
            f"evict={s.get('evictions_random', 0)+s.get('evictions_overflow', 0)})"
        )
        print(
            f"  Compiler Quality : uops/blk={s.get('uops_initial', 0)/comp:.1f}->{s.get('uops_active_final', 0)/comp:.1f} | "
            f"peephole={s.get('uops_peephole_folded', 0):,} dse={s.get('uops_dse_killed', 0):,} "
            f"reg_dead={s.get('uops_reg_dead_killed', 0):,} rebuild_c_elide={rb_el}/{rb_tot} "
            f"({(100.0*rb_el/rb_tot) if rb_tot else 0.0:.1f}%) host_B/insn={s.get('host_bytes_emitted', 0)/gins:.2f}"
        )
        print(
            f"  RegAlloc/Cold    : reloads={s.get('reg_reloads', 0):,} wb={s.get('reg_writebacks', 0):,} "
            f"victim_spills={s.get('reg_victim_dirty_spills', 0):,} "
            f"mem_cold={s.get('mem_cold_deferred', 0):,} (eager={s.get('mem_cold_eager', 0):,})"
        )
        print(
            f"  Dispatch/Fallbks : stub_misses={s.get('c_dispatch_entries', 0):,} "
            f"(hits={s.get('c_dispatch_hits', 0):,} miss={s.get('c_dispatch_misses', 0):,}) | "
            f"jit_ev={s.get('jit_event_entries', 0):,} slow_mem={s.get('slow_mem_loads', 0)+s.get('slow_mem_stores', 0):,} "
            f"interp_calls={s.get('interp_fallback_calls', 0):,}"
        )
        sb = s.get("stub_miss_breakdown", {})
        if sb:
            tot_sb = max(1, s.get("c_dispatch_entries", 0))
            parts = []
            for k, v in sorted(sb.items(), key=lambda kv: kv[1].get("total", 0), reverse=True):
                t = v.get("total", 0)
                h = v.get("c_hit", 0)
                parts.append(f"{k}={t:,}({100.0*t/tot_sb:.1f}%,hit={h:,})")
            print(f"  Stub Misses      : {' | '.join(parts)}")
    if res.get("perf_record_path"):
        print(f"  Perf Sample Data : {res['perf_record_path']} (analyze with: perf report -i {res['perf_record_path']})")
    print("=" * 80 + "\n")


def print_comparison_table(old_res: Dict[str, Any], new_res: Dict[str, Any], old_label: str = "Baseline (A)", new_label: str = "Candidate (B)"):
    """Print a clean comparison report across guest scores, host timings, perf counters, and dynarec stats."""
    old_g = old_res.get("guest_results", {})
    new_g = new_res.get("guest_results", {})
    old_h = old_res.get("host_metrics", {})
    new_h = new_res.get("host_metrics", {})
    old_p = old_res.get("perf_data", {})
    new_p = new_res.get("perf_data", {})
    old_s = old_res.get("dynarec_stats", {})
    new_s = new_res.get("dynarec_stats", {})

    print("\n" + "=" * 84)
    print(f"{COLOR_BOLD}86Box Dynarec Full-System Benchmark Comparison{COLOR_RESET}")
    print("=" * 84)
    print(f"{'Metric':<34} | {old_label[:15]:<15} | {new_label[:15]:<15} | {'Delta':<10}")
    print("-" * 84)

    # 1. Guest Metrics
    if "quake_fps" in old_g or "quake_fps" in new_g:
        _print_row("Quake 1 (demo1) Guest FPS", old_g.get("quake_fps", 0.0), new_g.get("quake_fps", 0.0), ".2f", True)
    if "doom_fps" in old_g or "doom_fps" in new_g:
        _print_row("Doom (demo3) Guest FPS", old_g.get("doom_fps", 0.0), new_g.get("doom_fps", 0.0), ".2f", True)
    if "pcpbench_fps" in old_g or "pcpbench_fps" in new_g:
        _print_row("PCPBench (vga) Guest FPS", old_g.get("pcpbench_fps", 0.0), new_g.get("pcpbench_fps", 0.0), ".2f", True)
    if "dhrystones_per_sec" in old_g or "dhrystones_per_sec" in new_g:
        _print_row("Dhrystone Guest Ops/sec", old_g.get("dhrystones_per_sec", 0.0), new_g.get("dhrystones_per_sec", 0.0), ".0f", True)

    print("-" * 84)

    # 2. Host Wall Clock Splits & Throughput
    _print_row("Total Host Wall-Clock (s)", old_res.get("wall_clock_seconds", 0.0), new_res.get("wall_clock_seconds", 0.0), ".2f", False)
    for key, title, hb in [
        ("doom_host_s", "Doom Host Wall-Clock (s)", False),
        ("doom_host_fps", "Doom Host Real FPS", True),
        ("pcpbench_host_s", "PCPBench Host Wall-Clock (s)", False),
        ("dhrystone_host_s", "Dhrystone Host Wall-Clock (s)", False),
        ("quake_host_s", "Quake Host Wall-Clock (s)", False),
        ("quake_host_fps", "Quake Host Real FPS", True),
    ]:
        if key in old_h or key in new_h:
            _print_row(title, old_h.get(key, 0.0), new_h.get(key, 0.0), ".2f", hb)

    # 3. Host Perf Stats (if available)
    if old_p or new_p:
        print("-" * 84)
        for key, title, fmt, hb in [
            ("instructions", "Host Instructions Retired", ".3e", False),
            ("cycles", "Host CPU Cycles", ".3e", False),
            ("ipc", "Host IPC (Insn / Cycle)", ".3f", True),
            ("l1_icache_misses", "Host L1-I Cache Misses", ".3e", False),
            ("l1_dcache_misses", "Host L1-D Cache Misses", ".3e", False),
            ("branch_misses", "Host Branch Misses", ".3e", False),
            ("itlb_misses", "Host iTLB Load Misses", ".3e", False),
        ]:
            if key in old_p or key in new_p:
                _print_row(title, old_p.get(key, 0.0), new_p.get(key, 0.0), fmt, hb)

    # 4. Dynarec Internal Telemetry (if available)
    if old_s or new_s:
        print("-" * 84)
        stat_rows = [
            ("compiles_total", "Dynarec Compiles Total", ",d", False),
            ("compiles_smc_dirty", "Dynarec SMC Recompiles", ",d", False),
            ("invalidates_smc_page", "SMC Page Invalidations", ",d", False),
            ("host_bytes_emitted", "Host Code Emitted (Bytes)", ",d", False),
            ("uops_active_final", "Final IR uOps Compiled", ",d", False),
            ("reg_reloads", "RegAlloc Reloads", ",d", False),
            ("reg_victim_dirty_spills", "RegAlloc Victim Spills", ",d", False),
            ("c_dispatch_entries", "JIT->C Dispatch Stub Misses", ",d", False),
            ("c_dispatch_misses", "C Dispatch Cache Misses", ",d", False),
            ("slow_mem_loads", "Cold Slowpath Mem Loads", ",d", False),
            ("slow_mem_stores", "Cold Slowpath Mem Stores", ",d", False),
            ("interp_fallback_calls", "Interpreter Fallback Calls", ",d", False),
        ]
        for key, title, fmt, hb in stat_rows:
            if key in old_s or key in new_s:
                _print_row(title, old_s.get(key, 0), new_s.get(key, 0), fmt, hb)

    print("=" * 84 + "\n")


def _extract_run_result(data: Dict[str, Any]) -> Dict[str, Any]:
    """Unwrap either a raw run dict or the combined benchmark JSON saved by --output-json."""
    if "new_dynarec" in data and data["new_dynarec"]:
        return data["new_dynarec"]
    if "old_dynarec" in data and data["old_dynarec"]:
        return data["old_dynarec"]
    return data


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--old-emu", type=Path, default=Path("build/regular/src/86Box"), help="Path to old dynarec 86Box binary")
    parser.add_argument("--new-emu", type=Path, default=Path("build/new_dynarec_dev_debug/src/86Box"), help="Path to new dynarec 86Box binary")
    parser.add_argument("--vm-dir", type=Path, default=Path("benchmarks/vm"), help="Path to VM directory containing 86box.cfg")
    parser.add_argument("--roms", type=Path, default=None, help="Path to 86Box ROMs directory (optional)")
    parser.add_argument("--disk-image", type=Path, default=None, help="Virtual disk image to inject AUTOEXEC.BAT into (optional)")
    parser.add_argument("--timeout", type=float, default=180.0, help="Per-run timeout in seconds (default: 180s)")
    parser.add_argument("--perf", action="store_true", help="Record hardware performance counters using linux 'perf stat'")
    parser.add_argument("--perf-record", type=Path, default=None, help="Run under 'perf record -g -k 1 -F 999' with BOX86_PERF_MAP=1 (no dump prologue distortion)")
    parser.add_argument("--no-stats", action="store_true", help="Disable zero-perturbation dynarec internal telemetry collection for new dynarec")
    parser.add_argument("--compare", nargs=2, type=Path, metavar=("BASE_JSON", "NEW_JSON"), help="Compare two saved --output-json benchmark runs and exit")
    parser.add_argument("--no-headless", action="store_true", help="Display GUI window instead of running offscreen")
    parser.add_argument("--output-json", type=Path, default=None, help="Save structured results to JSON file")
    parser.add_argument("--only", choices=["old", "new"], default=None, help="Only run old or new dynarec")
    parser.add_argument("--results-file", type=Path, default=None, help="Path to COM1/LPT1 results log file")
    parser.add_argument("--break-before", type=str, default="", help="Comma-separated test names to break before (e.g. quake, pcpbench)")
    parser.add_argument("--break-after", type=str, default="", help="Comma-separated test names to break after (e.g. doom, quake)")
    parser.add_argument("--stop-after", type=str, default="", help="Stop execution immediately after a specific test (e.g. doom)")
    parser.add_argument("--per-test-timeout", type=float, default=120.0, help="Per-test timeout in seconds before triggering a hang breakpoint (default: 120s)")
    parser.add_argument("--interactive", action="store_true", help="Prompt interactive continue/screenshot/quit on breakpoint")
    parser.add_argument("--screenshot-dir", type=Path, default=Path("scratch"), help="Directory to save breakpoint screenshots")
    parser.add_argument("--fast-forward", action="store_true", help="Disable real-time pacing (--fast-forward)")

    args = parser.parse_args()
    script_dir = Path(__file__).resolve().parent

    if args.compare:
        a_path, b_path = args.compare
        if not a_path.exists() or not b_path.exists():
            sys.exit(f"Error: Both comparison JSON files must exist ({a_path}, {b_path}).")
        res_a = _extract_run_result(json.loads(a_path.read_text(encoding="utf-8")))
        res_b = _extract_run_result(json.loads(b_path.read_text(encoding="utf-8")))
        print_comparison_table(res_a, res_b, a_path.stem, b_path.stem)
        return

    # Breakpoint and filtering configuration
    break_before_list = [x.strip().lower() for x in args.break_before.split(",") if x.strip()]
    break_after_list = [x.strip().lower() for x in args.break_after.split(",") if x.strip()]
    stop_after_target = args.stop_after.strip().lower() if args.stop_after else None

    # Check if disk injection requested
    if args.disk_image:
        inject_guest_files(args.disk_image, script_dir)

    # Validate VM directory
    cfg_file = args.vm_dir / "86box.cfg"
    if not cfg_file.exists():
        sys.exit(f"Error: {cfg_file} not found. Please provide a valid --vm-dir.")

    # Determine results file (written via COM1 redirection or 86box.cfg)
    if args.results_file:
        results_file = args.results_file
    else:
        results_file = args.vm_dir / "benchmark_results.log"
        cfg = configparser.ConfigParser(interpolation=None, strict=False)
        try:
            cfg.read(cfg_file)
            for sec in ["File (COM) #1", "File (COM 1)", "File (LPT 1)", "File (LPT) #1"]:
                if cfg.has_section(sec) and cfg.has_option(sec, "path"):
                    p = Path(cfg.get(sec, "path"))
                    results_file = p if p.is_absolute() else (args.vm_dir / p)
                    break
        except Exception:
            pass

    old_res: Dict[str, Any] = {}
    new_res: Dict[str, Any] = {}

    headless = not args.no_headless

    if args.only in (None, "old"):
        if not args.old_emu.exists():
            print(f"{COLOR_YELLOW}Warning: Old dynarec binary {args.old_emu} not found. Skipping old run.{COLOR_RESET}")
        else:
            print(f"\n{COLOR_BOLD}=== Running Old Dynarec (codegen) ==={COLOR_RESET}")
            old_res = run_instance(
                args.old_emu,
                args.vm_dir,
                results_file,
                timeout=args.timeout,
                roms_dir=args.roms,
                use_perf=args.perf,
                headless=headless,
                break_before=break_before_list,
                break_after=break_after_list,
                stop_after=stop_after_target,
                per_test_timeout=args.per_test_timeout,
                interactive=args.interactive,
                screenshot_dir=args.screenshot_dir,
                fast_forward=args.fast_forward,
            )

    if args.only in (None, "new"):
        if not args.new_emu.exists():
            # Check alternative preset
            alt = Path("build/new_dynarec/src/86Box")
            if alt.exists():
                args.new_emu = alt
            else:
                sys.exit(f"Error: New dynarec binary {args.new_emu} not found. Run 'cmake --build --preset new_dynarec_dev_debug' first.")

        print(f"\n{COLOR_BOLD}=== Running New Dynarec (codegen_new) ==={COLOR_RESET}")
        new_res = run_instance(
            args.new_emu,
            args.vm_dir,
            results_file,
            timeout=args.timeout,
            roms_dir=args.roms,
            use_perf=args.perf,
            perf_record_path=args.perf_record,
            use_stats=not args.no_stats,
            headless=headless,
            break_before=break_before_list,
            break_after=break_after_list,
            stop_after=stop_after_target,
            per_test_timeout=args.per_test_timeout,
            interactive=args.interactive,
            screenshot_dir=args.screenshot_dir,
            fast_forward=args.fast_forward,
        )

    # Output comparison or detailed summary
    if old_res and new_res:
        print_comparison_table(old_res, new_res, "Old Dynarec", "New Dynarec")
    elif old_res:
        print_single_summary("Old Dynarec", old_res)
    elif new_res:
        print_single_summary("New Dynarec", new_res)

    if args.output_json:
        data = {"old_dynarec": old_res, "new_dynarec": new_res}
        args.output_json.write_text(json.dumps(data, indent=2))
        print(f"Results saved to {args.output_json}")


if __name__ == "__main__":
    main()
