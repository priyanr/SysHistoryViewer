# SysHistoryViewer v1

## Goal
Record system and per-process CPU and memory to a file, then drag through time to see what was busy at any moment. One small exe in plain C + Win32 + GDI, built the same way as DiffViewer.

## Affected existing features
None (new app; the repo is empty).

## Questions for you (my pick is what I build unless you comment)
1. **Sample interval?** Pick: 1 second, fixed. Faster catches short spikes but makes bigger files.
2. **When is the file written?** Decided: continuously while recording, on its own writer thread, so a slow disk never delays capture. Stop finalises the file; a crash or power cut loses about a minute at most.
3. **Where does it go?** Decided: clicking Record opens a Save dialog, and recording starts once you choose a location. It suggests `Documents\SysHistory\2026-12-22_18-30-05.syshist`. Analyze gets a matching Open button, and also takes a file dropped on it or given on the command line.
   - Cost: the Windows file dialog needs `comdlg32` and loads extra DLLs, so memory may go over 4 MB once it has been opened. The perf gate measures startup, before any dialog; I will report the number after one too.
4. **What counts as hot?** Decided: the slider is itself a graph. Height shows the percentage, and so does colour, running smoothly from green (low) through yellow to red (high). 80% or more counts as a "hot spot" you can jump to.
5. **Which process memory number?** Pick: private working set, the one Task Manager shows by default. CPU is % of the whole machine (100% = all cores).
6. **Group processes by name** (all `chrome.exe` as one row)? Pick: not in v1; one row per PID.
7. **Same budget as DiffViewer?** Decided: as small as possible, not a hard limit. The gate starts at DiffViewer's numbers (private memory ≤ 4 MB, first paint ≤ 100 ms), with a target of under 1% CPU while recording. If a feature really needs more, I stop, show you the measured cost and ask before raising the limit.
   - Perf impact: a few extra MB should not slow the app. What costs speed is the work done per sample and per redraw, so those stay small either way.
8. **Link `ntdll`?** Your rules require asking. Pick: yes. One call, `NtQuerySystemInformation`, returns every process, including protected ones, without admin rights. It is only partly documented by Microsoft; the documented route opens each process and misses protected ones.
9. **Copy the GitHub build workflow and LICENSE too?** Pick: yes, with the names changed.

## File format: own compressed binary, `.syshist`
- Header (version, start time, core count, total RAM), then one block per 60 samples, then an index.
- Each block starts with every process in full; later samples store only the processes that changed. Any moment is found by reading one block.
- Each block is compressed on the writer thread with Windows' built-in XPRESS Huffman (`RtlCompressBuffer` in `ntdll`, already approved), so no extra library is needed and capture is not slowed. Analyze unpacks only the block it is showing.
- The index holds overall CPU and memory for every sample, so the timeline draws without reading the blocks. If it is missing after a crash, it is rebuilt from the blocks.
- Size: about 1.1 MB an hour with about 390 processes, measured in stage 2.
- Why not CSV or SQLite: CSV is many times larger and slow to seek; SQLite adds a library. CSV export can come later.

## Stages
### Stage 0: copy your AI rules
- Copy from DiffViewer: `.claude/rules`, `.claude/hooks`, `.claude/skills/rules-review`, `settings.json`, `done-check.json`, `.gitignore`, `LICENSE`. Write a new `CLAUDE.md` in the same shape.
- Change only what is specific to DiffViewer: exe name, git and diff rules (replaced by sampling and file rules), and the perf command (`--perf` with no repo folder).
- Save this plan as `docs/plans/sys-history-viewer.md`.
- How to check: compare both folders; only those lines differ.
- [x] done

### Stage 1: window, two tabs, live sampling
- Behaviour: Record and Analyze tabs, dark/light theme, DPI aware. Record shows live overall CPU and memory and a process list sorted by CPU. `--perf` works.
- How to check: numbers are close to Task Manager's; the perf gate passes.
- New files: `build.bat`, `app.rc`, `app.manifest` (build, as in DiffViewer); `.github/workflows/build.yml` (copied from DiffViewer with the names and perf command changed); `src/main.c` (window and drawing); `src/sample.c` (sampling thread); `src/app.h` (types they share).
- Result: 17 KB exe. `--perf`: private 1.8-1.9 MB, startup 53-56 ms, one sample 6 ms for 372 processes. About 0.1% CPU while running.
  Checked: one busy core of 16 shows as 6.2% on the right PID; process memory matches Windows' counters; GDI objects and handles stay flat; clicking the tabs.
  Not checked: dark theme, scrolling, moving between screens with different DPI.
- [x] done

### Stage 2: record to a file
- Behaviour: Record asks where to save, then starts; Stop finalises the file. Shows elapsed time and file size. The sampling thread hands finished blocks to a writer thread, so capture continues during slow writes. Handles processes starting and exiting, reused PIDs, PC sleep (stored as a gap) and a full disk (stops and says so).
- How to check: record 10 minutes, then kill the app during a second recording; both files read back. Report file size and CPU cost.
- New files: `src/history.c` (writes and reads `.syshist`).
- Files touched: `src/main.c`, `src/sample.c`, `src/app.h`, `build.bat`, `CLAUDE.md`.
- Result: 25 KB exe. `--perf`: private 1.9 MB, startup 37-116 ms (one of three runs over 100). 10 minutes of about 390 processes: 182 KB (257 KB
  unpacked), so about 9 MB for 8 hours. 0.07% CPU while recording. Private memory after the Save dialog: 7-11 MB.
  Checked with a separate reader script: Stop, kill after 1 minute, closing the app while recording, a write that fails
  (file region locked by another process), recording again after that, and a real 3.5 minute PC sleep (stored as a gap).
  Not checked: a really full disk, Windows shutdown while recording.
  Known: while the PC is at 75-100% CPU, the processes can add up to about 5% more than the system total
  (23% in one sample just after waking), because Windows reports the two through separate calls.
- [x] done

### Stage 3: Analyze with the time slider
- Behaviour: open a recording; the slider is a CPU graph and a memory graph over time, coloured by percentage, with one marker line across both. Dragging anywhere on the graphs moves the marker and updates overall CPU and memory and the process list for that moment. Left/Right moves one sample.
- How to check: run a CPU load at a known time while recording; the hot area appears there with that process on top.
- Files touched: `src/main.c`, `src/history.c`, `src/app.h`. The file is read and unpacked one block at a time, so long recordings stay in budget.
- New structs: `Recording` (an open file and its unpacked block), `SampleSummary` (moved to `app.h`: the graph draws it),
  `GraphColumn` (highest values under one pixel, worked out once per width), `DecodedSlot` (a process while a block is decoded).
- The slider runs over samples, not clock time: PC sleep is a grey line, not an empty stretch. A pixel that covers several
  samples shows the highest, and clicking it selects that one.
- Changed from plan: the app no longer creates `Documents\SysHistory`; the dialogs start there only if it exists, else in
  Documents. Creating and removing it in a OneDrive-synced Documents kept Explorer at about 8 busy cores for over 40 s.
- Result: 38 KB exe. `--perf`: private 1.9 MB, startup 37-43 ms; with an 8-hour file (8.4 MB) open: 2.7 MB, 48-61 ms.
  Dragging across 8 hours: 1.7 ms a step.
  Checked: a CPU load at a known time shows up hot there with its processes, matching a separate reader script; arrow
  keys; Open; drop; a killed recording; analyzing while recording; dark theme; scrolling; 86 damaged files, every sample
  decoded under the address sanitizer.
  Not checked: moving between screens with different DPI; opening from a slow network drive (blocks are read on the UI thread).
- [x] done

### Stage 4: find the cause faster
- Behaviour: click a column to sort by CPU, memory, name or PID; Prev/Next hot spot buttons; select a process to draw its own CPU and memory line on the timeline.
- How to check: jump between two known spikes; the selected process's line matches its list values.
- Files touched: `src/main.c`, `src/history.c`, `README.md`.
- Files also touched: `src/app.h`. New struct: `ProcessPoint` (the selected process at one sample).
- The line is scaled to the process's own peak, shown at the left of each graph; on the 0-100% scale most would be flat.
  Hot spots count CPU and memory separately, so that memory staying above 80% doesn't hide CPU spikes.
- Result: 41 KB exe. `--perf`: private 1.9 MB, startup 38-45 ms (8-hour file: 2.7 MB, 62 ms). Selecting a process in an
  8-hour file: 55 ms, 3.0 MB.
  Checked: two known spikes 20 s apart found by both buttons; the line's data equals the list's values at every sample
  (8,655 compared, address sanitizer on, damaged files included); sorting by every column; clicking a process again removes its line.
- [x] done

After each stage I stop with the perf numbers so you can review and commit, as your workflow rules say.

## Suggestions for later (say if you want any in v1)
- Disk and network use; process path and command line (tells `svchost.exe` rows apart); timeline zoom; markers you drop while recording; tray icon; CSV export.

## Out of scope
Those suggestions, plus GPU use, remote PCs, running as a service, and ending processes.
