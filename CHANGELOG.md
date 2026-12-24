# Versions

## 0.5.0
- Window: group by program, game or type; sort by clicking a column; search, also inside the details (Ctrl+F, Esc clears).
- Causes inside the game are now specific: loading data, using the whole CPU, or which of its threads was suddenly busy. If none of these fits, it says "Not clear" instead of blaming the game.
- Windows' own disk work and very short driver activity are no longer blamed.
- Games are shown with their window title.
- Logs: free RAM every minute, the largest programs when RAM is almost full, the game's busiest threads, disk reads and writes, and who started a new program.

## 0.4.0
- Same as 0.3.0, built with a new number.

## 0.3.0
- One script to build the setup file: `build-installer.ps1`.
- Version number in the setup file name, the window title, file properties and Windows' list of installed apps.
- Setup recognises an older, equal or newer installed version and never leaves two copies.
- Opening the window twice shows the existing window.

## 0.2.0
- Gamepad icon.
- Setup program with an entry in Windows' list of installed apps.

## 0.1.0
- First version: finds stutters, freezes and FPS drops and their likely cause.
