# SysHistoryViewer

[![build](https://github.com/priyanr/SysHistoryViewer/actions/workflows/build.yml/badge.svg)](https://github.com/priyanr/SysHistoryViewer/actions/workflows/build.yml)

A very low-memory system history recorder and viewer for Windows, written in plain C against Win32 and GDI. One small
exe, no runtime, no installer. Record while something is slow, then drag through time to see what was busy.

![SysHistoryViewer's Analyze tab: a CPU and a memory graph over time with a hot spot selected, and the processes at that moment](screenshot.png)

- **Record:** overall CPU and memory, and CPU and memory of every process, once a second.
- **Analyze:** a CPU graph and a memory graph over time, coloured from green to red. Drag along them and the process list
  shows that moment.
- Small files: about 1.1 MB an hour with 390 processes. A crash or power cut loses about the last minute.
- No admin rights needed. Processes are only read, never opened or changed.
- Dark/light theme follows Windows; per-monitor DPI aware.

**Budget:** private memory (Task Manager's number) ≤ 4 MB, start to first paint ≤ 100 ms, under 1% CPU while recording.
Today it uses about 2 MB, 3 MB with an 8-hour recording open, paints in about 45 ms and records at under 0.1% CPU. After
a file dialog has been open it is 7-11 MB, because Windows' own dialog loads the shell.

## Download

Get `SysHistoryViewer.exe` from the [Releases page](https://github.com/priyanr/SysHistoryViewer/releases):

- **Versioned releases** (`v1.0.0`, ...) are the stable builds.
- **Latest build** is a pre-release rebuilt from every push to `main`.

Each release lists the exe's SHA-256. Needs 64-bit Windows 10 or later.

## Use

```
SysHistoryViewer.exe [recording.syshist]
```

| What | How |
| --- | --- |
| Record | Record tab, `Record`, choose where to save; `Stop` or closing the app finishes the file |
| Open a recording | Analyze tab, `Open…`; or drop the file on the window; also works while recording |
| Move in time | click or drag on the graphs; `Left` / `Right` for one sample |
| Next / previous hot spot | the two `Hot spot` buttons: the peak of each stretch at 80% or more, CPU or memory |
| Follow one process | Analyze tab, click it in the list: its CPU and memory are drawn as lines, each scaled to its own peak (shown at the left); click it again to remove them |
| Sort | click a column header |
| Scroll the list | wheel, arrows, PgUp/PgDn, Home/End |
| Switch tabs | `Ctrl+Tab` |

Good to know:

- Process CPU is % of the whole machine: one busy core of 16 is 6.2%. Memory is the private working set, as in Task Manager.
- A grey line in the graphs is a gap: the PC slept.
- Recordings hold process names and times. Keep that in mind before sharing one.
- Saving into a folder synced by OneDrive can make OneDrive and Explorer busy, which then shows up in the recording.

## Build

Needs [llvm-mingw](https://github.com/mstorsjo/llvm-mingw/releases) (the `ucrt-x86_64` zip). Either put its `bin` on PATH
or point `LLVM_MINGW` at the folder you unzipped:

```
set LLVM_MINGW=C:\tools\llvm-mingw
build.bat
build\SysHistoryViewer.exe
```

`build.bat` is the only build: one `clang` call, warnings are errors, no C runtime (own entry point, system DLLs only).
`build\SysHistoryViewer.exe --perf` takes two samples, paints, prints `private_kb=… peak_ws_kb=… startup_ms=…` and exits.
CI runs it and fails over 4 MB of private memory.

To publish a version, tag a commit on `main` and push the tag; CI builds it and creates the release:

```
git tag v1.0.0
git push origin v1.0.0
```

## Code

| File | Job |
| --- | --- |
| `src/main.c` | entry point, windows, layout, painting, graph slider, theme, DPI, `--perf` |
| `src/sample.c` | takes a sample of the system every second on its own thread |
| `src/history.c` | writes recordings on a writer thread and reads them back; the file format is described at its top |
| `src/app.h` | the few structs and functions the files share |

The rules the code follows are in `.claude/rules/`, the plan in `docs/plans/`.

## Contributing

Issues and pull requests are welcome. Keep changes small and inside the budget: CI must stay green, and a change
that raises private memory or startup time needs a reason. The project is developed with
[Claude Code](https://claude.com/claude-code), and the setup below is part of the repo. You don't need it to
contribute, but it holds the same rules.

### Claude Code setup

| File | Purpose |
| --- | --- |
| `.claude/rules/coding-guideline.md` | C/Win32 style, memory and speed rules, project layout, naming |
| `.claude/rules/development-guideline.md` | Confirm before changing an existing feature's behaviour |
| `.claude/rules/workflow-guideline.md` | Clarify → plan in vertical-slice stages → build stage by stage → fresh-session review → retro |
| `.claude/hooks/guard_edits.py` | Denies C++ files and MFC/ATL/WinRT/Direct2D/.NET headers; asks before edits to `build.bat`, the manifest, the hooks, package installs, and new `*helper*`/`*utils*`/`*manager*` files |
| `.claude/hooks/done_check.py` | When the agent tries to finish: runs `build.bat` (warnings as errors) and the `--perf` budget check (private memory, startup time), sends it back while either fails; makes it justify each new file when a change adds more than 6 |
| `.claude/skills/rules-review` | Fresh-session review of plan + diff against the rules, ending with a retro table |

The hooks need **Python 3** and **git** on PATH. An optional, git-ignored `.claude/done-check.json` overrides the
defaults, for example to set `LLVM_MINGW` for the hook's build:

```json
{
  "build": "set LLVM_MINGW=C:\\tools\\llvm-mingw&& .\\build.bat",
  "perf": "build\\SysHistoryViewer.exe --perf",
  "maxPrivateKB": 4096,
  "maxStartupMs": 100,
  "maxNewFiles": 6,
  "maxAttempts": 3
}
```

## License

[MIT](LICENSE)
