# SysHistoryViewer

A very low-memory system history recorder and viewer for Windows, written in plain C against Win32 and GDI. One small
exe, no runtime, no installer. Record while something is slow, then drag through time to see what was busy.

- **Record:** overall CPU and memory, and CPU and memory of every process, once a second.
- **Analyze:** a CPU graph and a memory graph over time, coloured from green to red. Drag along them and the process list
  shows that moment.
- Small files: about 1.1 MB an hour with 390 processes. A crash or power cut loses about the last minute.
- No admin rights needed. Processes are only read, never opened or changed.
- Dark/light theme follows Windows; per-monitor DPI aware.

**Budget:** private memory (Task Manager's number) ≤ 4 MB, start to first paint ≤ 100 ms, under 1% CPU while recording.
Today it uses about 2 MB, 3 MB with an 8-hour recording open, paints in about 45 ms and records at under 0.1% CPU. After
a file dialog has been open it is 7-11 MB, because Windows' own dialog loads the shell.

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

## Code

| File | Job |
| --- | --- |
| `src/main.c` | entry point, windows, layout, painting, graph slider, theme, DPI, `--perf` |
| `src/sample.c` | takes a sample of the system every second on its own thread |
| `src/history.c` | writes recordings on a writer thread and reads them back; the file format is described at its top |
| `src/app.h` | the few structs and functions the files share |

The rules the code follows are in `.claude/rules/`, the plan in `docs/plans/`. The Claude Code hooks in `.claude/hooks/`
need Python 3 and git on PATH.

## License

[MIT](LICENSE)
