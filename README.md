# Game Monitor

Shows which program or driver makes your game stutter, drop frames or freeze.

It runs in the background while you play. When a frame takes too long, it checks what Windows was doing at that moment and records the most likely cause. It is written in C++ with a plain Windows UI, uses very little CPU and RAM, and runs on your E-cores if your CPU has them.

It never injects into a game or reads its memory. It only listens to Windows' own event tracing.

## Install

Open the `dist` folder, double-click **`GameMonitorSetup-<version>.exe`** and click **Install**. It needs Windows 10 or 11 (64-bit) and nothing else.

To update, run a newer setup file the same way. It replaces the installed version, so there is never a second copy, and keeps your settings and results. If you run an older setup file by mistake, it warns you first.

The setup file is not digitally signed. If you copy it to another PC, Windows may show a SmartScreen warning there.

## Build the installer

Open PowerShell in this folder and run:

```powershell
powershell -ExecutionPolicy Bypass -File .\build-installer.ps1
```

This compiles the program, runs the unit tests and writes the setup file to the `dist` folder.

| Option | What it does |
|---|---|
| `-Version 0.6.0` | Sets a new version number first |
| `-Install` | Starts the setup file when it is ready |

It needs **Visual Studio 2022** with *Desktop development with C++* (the free Community edition or Build Tools), and tells you what to install if something is missing.

The version number is stored in the `VERSION` file. Changes are listed in [CHANGELOG.md](CHANGELOG.md).

## Use

1. Open **Game Monitor** from the Start menu.
2. Click **Start monitoring** and accept the Windows prompt. Windows only allows tracing with administrator rights.
3. Play. You can close the window; a gamepad icon stays in the tray (it may be behind the ^ arrow).
4. After a stutter, open the window and click a line to see the details.

| To | Do this |
|---|---|
| See which programs cause the most stutters | **Group by: Program / cause**, then **Open / close all** |
| Find the worst ones | Click the **Length** column. Click again to turn the order around |
| Find a program, driver, game or time | Type in the search box (Ctrl+F). It also looks inside the details. Esc clears it |

| Tray icon | Meaning |
|---|---|
| Grey | Waiting for a game |
| Green | Watching a game |
| Red | Problem. Hover over it to see what |

To stop, right-click the tray icon and choose **Stop and exit**.

**Reading the results:** one stutter proves little. Look for the same cause many times, close that program and play again.

| Cause | What to try |
|---|---|
| A program name | Close it, or stop it from starting with Windows |
| A driver such as `nvlddmkm.sys` | Update or reinstall that driver |
| GPU could not keep up | Lower the graphics settings or limit the FPS |
| Low memory | Close programs that use a lot of RAM |
| The game: using the whole CPU | Often shader compiling. Usually better on the second run |
| The game: loading data | Normal on loading screens. During play, close programs that use the disk or a lot of RAM |
| The game: a thread name + busy | The game's own work. Lower CPU-heavy settings such as crowds, shadows or view distance |
| Not clear | Nothing outside the game was in its way |

## Test

After installing, check that it works on this PC with a fake game that stutters on purpose (needs the `build` folder):

```powershell
powershell -ExecutionPolicy Bypass -File .\run-test.ps1
```

It takes about a minute, fills the screen, and prints PASS or FAIL for each planned stutter.

## Logs

On this PC, logs are in the `logs` folder of this project. On a PC where you only run the setup file, they are in `%LOCALAPPDATA%\GameMonitor\logs`. **Open logs folder** in the window always opens the right one.

| File | Contents |
|---|---|
| `monitor.log` | Startup checks, errors, games found, evidence for each stutter, own CPU and RAM use |
| `stutters.tsv` | One line per stutter. Opens in Excel |
| `test-result.log` | Result of the last test |
| `setup.log`, `build.log` | Output of the setup file and of `build-installer.ps1` |
| `ui.log`, `crash-*.dmp` | Window problems and crashes |

Logs contain program names, game window titles and times. They stay on your PC.

## Settings

Edit `%LOCALAPPDATA%\Programs\GameMonitor\config.ini`, then restart monitoring. You can name the game (`TargetExe`), ignore programs (`IgnoreExes`), and change how sensitive it is.

If a game is not found, look for `no game yet` in `monitor.log` to see which programs were drawing frames, then set `TargetExe`.

## Uninstall

Open Windows **Settings > Apps > Installed apps**, find **Game Monitor** and choose **Uninstall**. Your logs are kept.

## Limits

- If another program overloads the **GPU**, it says the GPU could not keep up but does not name the program yet.
- Some anti-cheat systems dislike any monitoring tool. Check your game's rules before using it online.

See [PLAN.md](PLAN.md) for the design and next phases. Event ids were checked against Intel's [PresentMon](https://github.com/GameTechDev/PresentMon) (MIT).
