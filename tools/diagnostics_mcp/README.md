# Local diagnostics MCP server

This server reads existing NHL24 diagnostic logs and reports, identifies emulator processes and executables, inspects existing Windows user-mode dumps, and can briefly attach CDB to capture live native stacks. Live capture interrupts gameplay and must not be used for performance measurements. The server does not create dumps or start performance captures.

From the repository root, create a virtual environment and install the dependency:

```powershell
py -m venv build/mcp-venv
& build/mcp-venv/Scripts/python.exe -m pip install -r tools/diagnostics_mcp/requirements.txt
```

Configure a local MCP client to start `build/mcp-venv/Scripts/python.exe` with the absolute path to `tools/diagnostics_mcp/server.py` as its argument. The server uses stdio. Restart the client after changing its configuration.

For the local Codex installation, the server is registered as `nhl24_diagnostics` in the user's Codex configuration. Start a new Codex session to pick up the registration. The Python environment is under the ignored build directory; recreate it if that directory is removed.

Diagnostic capture must be enabled before launching the emulator by setting `NHLPORT_DIAG=1`. Existing reports read `release/user/log`; use the report scripts directly for other directories. Optional command-thread sampling needs `NHLPORT_CP_SAMPLE=1` and the map file from the exact build. Instrumentation can affect timing.

Dump analysis requires the x64 Windows Debugging Tools (`cdb.exe`). If CDB is not on PATH or at the standard Windows SDK location, set `NHLPORT_CDB` to its full path. Supply a symbol path containing the matching executable's PDB and any desired system symbol cache. A nearby PDB or map alone does not prove a match.

Dump files and diagnostic logs can contain private process and system data. Review them before sharing.
