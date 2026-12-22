# SysHistoryViewer

A very low-memory, fast system history recorder and viewer for Windows. The Record tab samples system and per-process
CPU and memory once a second; the Analyze tab loads a recording and shows what was busy at any moment.
Plain C + Win32 + GDI, one exe.

## Commands

- Build: `build.bat` → `build\SysHistoryViewer.exe` (llvm-mingw clang from `LLVM_MINGW` or PATH, warnings as errors;
  the local Stop hook sets `LLVM_MINGW` in the git-ignored `.claude/done-check.json`)
- Run: `build\SysHistoryViewer.exe [recording.syshist]`
- Perf gate: `build\SysHistoryViewer.exe --perf [recording.syshist]` → prints `private_kb=<n> peak_ws_kb=<n> startup_ms=<n> ...` and exits
- No unit tests. Check behaviour by running the app (`control-exe` skill for launch + screenshot).

## Budget

As small as possible. The Stop hook enforces private memory ≤ 4 MB and start to first paint ≤ 100 ms; recording should
cost under 1% CPU. The limits may be raised, but only by asking first with the measured cost. Peak working set is
reported only: it is mostly shared Windows DLLs any GUI window loads.

## Layout

Follows **Project layout** in `.claude/rules/coding-guideline.md`: everything in `src/`, split by job.

## Boundaries

- Processes are read-only to this app: it never opens, changes or ends one. All numbers come from
  `NtQuerySystemInformation`, `GetSystemTimes` and `GlobalMemoryStatusEx`, without admin rights.
- The only file it writes is the recording the user chose in the Save dialog. The `.syshist` format is described at the
  top of `src/history.c`.
- `comdlg32.dll` and `shell32.dll` are loaded on the first file dialog or drop, never linked: they would slow every start.
- Process CPU is % of the whole machine (100% = all cores). Process memory is the private working set, Task
  Manager's default number.

## Exceptions to the rules

<!-- Deliberate departures from the coding guideline in this repo, with the reason. -->

- One heap block per sample (`take_sample`, `history_read_or_null`) is allowed: the sampling thread hands it to the UI,
  which frees it. Sampling costs about 0.1% CPU, so rotating buffers would not pay off.
- Recordings are read on the UI thread. A slow network drive can therefore stall the window; accepted for v1.
