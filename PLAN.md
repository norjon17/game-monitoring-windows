# Game Monitor: plan

**Goal:** when a game stutters, drops frames or freezes, show which program or driver most likely caused it.

**Rules**

- C++20 with the classic Win32 UI. No frameworks and no extra runtimes.
- Runs on E-cores when the CPU has them, otherwise on the normal cores at lower priority.
- Targets: under 1% total CPU while a game runs, near 0% when idle, under 40 MB of RAM.
- Never injects into a game or reads its memory. It only listens to Windows' own event tracing (ETW).

## How it works

Two programs, so the window can stay closed while you play:

| Program | Job | Admin? |
|---|---|---|
| `GameMonitor.exe` | Tray icon. Detects the game, watches frames, finds causes, writes logs | Yes, Windows requires it for tracing |
| `GameMonitorUI.exe` | Shows the list of stutters. Only reads files | No |

1. **Idle:** only frame events are on. No kernel tracing.
2. **Game found:** the foreground program is drawing frames steadily. Kernel tracing starts and the last few seconds are kept in a fixed memory buffer.
3. **Bad frame:** the moments around it are checked for what held the game up.
4. **Game closed:** kernel tracing stops and the buffer is freed.

## Phases

| Phase | What | Checked by | Status |
|---|---|---|---|
| 1. Foundation | Logging, crash reports, config, E-core placement | Unit tests | Done |
| 2. Frames | Game detection, frame times, stutter / freeze / FPS drop detection | Unit tests, `run-test.ps1` | Done, tested live |
| 3. Causes | CPU stolen by other programs, drivers, disk, low memory, focus changes, GPU wait | Unit tests with made-up events, `run-test.ps1` | Done. First live run on 2026-12-24 worked, no events lost |
| 4. Window | Stutter list, details, most common causes, start / stop, grouping, sorting, search | Window driven by a script | Done |
| 5. Install and test | `build-installer.ps1`, the setup file, `run-test.ps1` with a fake game and a fake background program | Run on this PC | Installer done. `run-test.ps1` waits for its first run as administrator |
| 6. Real games | Play, read the logs, fix wrong or missed results, measure CPU and RAM | Logs from real sessions | Started: Wuthering Waves, 12 minutes. It used under 0.2% CPU and 31 MB. The rules for causes inside the game were too vague and were rewritten in 0.5.0. Next: check them in a new session |
| 7. Later | Detect other programs using the GPU, file names for slow disk reads, start with Windows, overlay | - | Later |

Phase 6 needs a real game, played with monitoring on.

## Known limits

- Another program using the **GPU** heavily is reported as "GPU could not keep up", without a name, until phase 7.
- Causes are ranked guesses with a confidence level. Trust one that repeats across many stutters.
- The kernel's own tracing cost is not included in the CPU figure in the log.

## Logs

| File | Contents |
|---|---|
| `monitor.log` | Startup checks, errors, game sessions, evidence for each stutter, own CPU and RAM use every minute |
| `stutters.tsv` | One line per stutter. Opens in Excel |
| `ui.log`, `setup.log`, `build.log`, `test-result.log` | Window, setup, build and test results |
| `crash-*.dmp` | Written only if a program crashes |
