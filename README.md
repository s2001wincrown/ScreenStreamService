# ScreenStream

ScreenStream runs as a desktop process in the signed-in user's interactive Windows session, so DXGI Desktop Duplication can capture that user's display. It is no longer started through the Windows Service Control Manager.

## Commands

Run these from an interactive user session:

- `ScreenStream.exe --install` registers the watchdog to start when the current user signs in. Administrator rights are not required.
- `ScreenStream.exe --uninstall` removes that startup entry and requests the running watchdog to stop.
- `ScreenStream.exe --start` starts the watchdog and its desktop worker.
- `ScreenStream.exe --stop` stops the watchdog and worker.
- Launching `ScreenStream.exe` without arguments starts the watchdog.

The watchdog restarts the worker if it exits or crashes, with a five-second delay between attempts. Startup logs include the watchdog and worker PIDs and executable paths; worker exit logs include its PID and exit code. The GUI-subsystem app does not open a console at sign-in; command-line management commands attach to the calling console when available. The worker and watchdog write diagnostics to `%LOCALAPPDATA%\ScreenStream\ScreenStream.log`; first-chance access violations are recorded with module offsets in `%LOCALAPPDATA%\ScreenStream\ScreenStream-crash.log`. A minidump is saved there when an exception is unhandled.

The HTTP preview page is at `http://127.0.0.1:8888/`. It refreshes finite JPEG snapshots so the browser page can finish loading. JPEG encoding is requested on demand by active preview clients and is skipped when no preview client is connected. `/stream` remains available for clients that want a continuous MJPEG response, which intentionally stays open and may show a loading indicator in a browser tab. To diagnose preview crashes, temporarily set `diagnostics=true` in the `[preview]` section of `Config.ini`, reproduce once, then send `ScreenStream.log`, `ScreenStream-crash.log`, and any `ScreenStream-crash-<pid>.dmp` from `%LOCALAPPDATA%\ScreenStream`. Minidumps may contain fragments of captured screen or other process memory; review them before sharing.

To capture every display attached to the desktop, set `monitor=-1` in the `[capture]` section of `Config.ini`; this works whether one or multiple displays are attached. To select specific displays instead, set `monitor` or `monitors` to a comma-separated list of zero-based DXGI indices, such as `monitor=0,1` or `monitors=0,1`. If both are present, `monitors` takes precedence; otherwise, `monitor=0` selects one display. Each selected display is captured and pushed to its own RTMP stream in sequence; with multiple selected displays, the configured RTMP URL receives a `/1`, `/2`, etc. suffix in configured capture order. Preview the first and second configured captures at `http://127.0.0.1:8888/1` and `http://127.0.0.1:8888/2`; `/1/stream` and `/2/stream` provide the corresponding continuous MJPEG streams. `/` previews the first configured display. If only one display is configured, any numeric display path (for example `/1`) aliases that display. Numeric paths refer to the order in the configured monitor list, not the DXGI output index.

On NVIDIA displays, NVENC registers the reusable D3D11 capture texture as a DirectX input resource and maps it for encoding; this avoids capture-side staging readback and CPU pixel copies. A GPU-to-GPU copy from the transient Desktop Duplication frame into the reusable texture remains necessary so the duplication frame can be released promptly. Intel Media SDK and x264 currently use a CPU-readable NV12 path, so they still require readback and format conversion; Intel D3D11/video-memory input is possible with a D3D-aware Media SDK session and allocator, but is a separate implementation and is not enabled by this change. A software encoder cannot consume a GPU texture directly without a readback or a GPU conversion/transfer step.

`Config.ini` must remain beside the executable. If a previous version was installed as a Windows service, remove the legacy `ScreenStreamSvc` from an elevated terminal so it cannot launch in Session 0:

```powershell
sc.exe stop ScreenStreamSvc
sc.exe delete ScreenStreamSvc
```

This per-user desktop app does not modify existing service registrations.
