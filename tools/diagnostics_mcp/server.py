#!/usr/bin/env python3
"""Local MCP access to emulator diagnostics and Windows debugging tools."""

import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

from mcp.server.mcpserver import MCPServer

ROOT = Path(__file__).resolve().parents[2]
LOG_DIR = ROOT / "release" / "user" / "log"
mcp = MCPServer("nhl24-diagnostics")


def command(args, timeout=120):
    result = subprocess.run(args, capture_output=True, text=True, errors="replace", timeout=timeout)
    return {"exit_code": result.returncode, "stdout": result.stdout[-100000:],
            "stderr": result.stderr[-20000:], "stdout_truncated": len(result.stdout) > 100000,
            "stderr_truncated": len(result.stderr) > 20000}


def find_cdb():
    configured = os.environ.get("NHLPORT_CDB")
    if configured and Path(configured).is_file():
        return configured
    found = shutil.which("cdb.exe")
    if found:
        return found
    kits = Path(os.environ.get("ProgramFiles(x86)", "C:/Program Files (x86)")) / "Windows Kits/10/Debuggers/x64/cdb.exe"
    if kits.is_file():
        return str(kits)
    result = command(["powershell.exe", "-NoProfile", "-NonInteractive", "-Command",
                      "(Get-AppxPackage -Name Microsoft.WinDbg).InstallLocation"], 15)
    for location in result["stdout"].splitlines():
        candidate = Path(location.strip()) / "amd64" / "cdb.exe"
        if candidate.is_file():
            return str(candidate)
    return None


@mcp.tool()
def capabilities() -> dict:
    """Report available diagnostic files and local tool paths."""
    return {"repository": str(ROOT), "log_directory": str(LOG_DIR),
            "frame_log_exists": (LOG_DIR / "nhl24_frames.csv").is_file(),
            "cdb": find_cdb(), "wpr": shutil.which("wpr.exe"),
            "presentmon": shutil.which("PresentMon.exe"),
            "debugger_note": "CDB and matching executable/PDB are required for symbolized native stacks."}


@mcp.tool()
def list_processes() -> list[dict]:
    """List running NHL24 and shadPS4 emulator processes and their executable paths."""
    script = ("Get-CimInstance Win32_Process | Where-Object { $_.Name -in "
              "@('nhl24.exe','shadps4.exe') } | Select-Object ProcessId,Name,ExecutablePath,CreationDate | ConvertTo-Json -Compress")
    result = command(["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", script], 30)
    if result["exit_code"]:
        raise RuntimeError(result["stderr"])
    if not result["stdout"].strip():
        return []
    items = json.loads(result["stdout"])
    return items if isinstance(items, list) else [items]


@mcp.tool()
def executable_identity(path: str) -> dict:
    """Return a local executable's SHA-256 and adjacent symbol-file candidates."""
    exe = Path(path).resolve(strict=True)
    if exe.suffix.lower() != ".exe":
        raise ValueError("Expected an executable file")
    digest = hashlib.sha256()
    with exe.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return {"path": str(exe), "sha256": digest.hexdigest(), "size": exe.stat().st_size,
            "pdb_candidates": [str(p) for p in exe.parent.glob("*.pdb")],
            "note": "A nearby PDB is only a candidate; debugger symbol loading must verify its identity."}


@mcp.tool()
def process_metrics(pid: int) -> dict:
    """Read current host memory, cumulative CPU time and thread count without a debugger attach."""
    processes = [process for process in list_processes() if process["ProcessId"] == pid]
    if not processes:
        raise ValueError("PID is not a running nhl24.exe or shadps4.exe process")
    script = (f"Get-Process -Id {int(pid)} -ErrorAction Stop | "
              "Select-Object Id,ProcessName,CPU,WorkingSet64,PrivateMemorySize64,"
              "VirtualMemorySize64,HandleCount,@{Name='ThreadCount';Expression={$_.Threads.Count}} | "
              "ConvertTo-Json -Compress")
    result = command(["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", script], 30)
    if result["exit_code"]:
        raise RuntimeError(result["stderr"])
    return {"process": processes[0], "metrics": json.loads(result["stdout"]),
            "note": "CPU is cumulative process seconds, not instantaneous utilization."}


@mcp.tool()
def list_sessions() -> dict:
    """List sessions recorded by the existing emulator diagnostic logs."""
    return command([sys.executable, str(ROOT / "tools/perf_report.py"), str(LOG_DIR), "--list-sessions"])


@mcp.tool()
def performance_report(session: str = "latest", transitions: bool = False) -> dict:
    """Summarize an existing diagnostics session; optionally include transition windows."""
    args = [sys.executable, str(ROOT / "tools/perf_report.py"), str(LOG_DIR), "--session", session]
    if transitions:
        args.append("--transitions")
    return command(args)


@mcp.tool()
def command_thread_report(session: str = "latest", map_path: str = "") -> dict:
    """Summarize existing command-thread samples using the matching build's linker map."""
    args = [sys.executable, str(ROOT / "tools/cp_profile.py"), str(LOG_DIR), "--session", session]
    if map_path:
        args.extend(["--map", map_path])
    result = command(args)
    result["note"] = "Use the map from the exact sampled executable; matching is not verified."
    return result


@mcp.tool()
def inspect_dump(path: str, symbol_path: str = "") -> dict:
    """Use CDB to inspect an existing local user-mode dump and its thread stacks."""
    cdb = find_cdb()
    if not cdb:
        raise RuntimeError("CDB not found. Install Windows Debugging Tools or set NHLPORT_CDB.")
    dump = Path(path).resolve(strict=True)
    if dump.suffix.lower() != ".dmp":
        raise ValueError("Expected a .dmp file")
    args = [cdb, "-z", str(dump)]
    if symbol_path:
        args.extend(["-y", symbol_path])
    args.extend(["-c", ".reload; lm; !analyze -v; ~* k; q"])
    return command(args, 180)


@mcp.tool()
def capture_live_stacks(pid: int, symbol_path: str = "") -> dict:
    """Temporarily attach CDB to the selected emulator PID, capture stacks, and detach. This pauses gameplay and is unsuitable for performance measurements."""
    cdb = find_cdb()
    if not cdb:
        raise RuntimeError("CDB not found. Install Windows Debugging Tools or set NHLPORT_CDB.")
    processes = [process for process in list_processes() if process["ProcessId"] == pid]
    if not processes:
        raise ValueError("PID is not a running nhl24.exe or shadps4.exe process")
    args = [cdb, "-pd", "-p", str(pid)]
    if symbol_path:
        args.extend(["-y", symbol_path])
    args.extend(["-c", ".reload; lm; ~* kb; .detach; q"])
    result = command(args, 180)
    result["process"] = processes[0]
    result["note"] = "Attach interrupts execution. Verify symbol loading and executable identity in CDB output."
    return result


if __name__ == "__main__":
    mcp.run(transport="stdio")
