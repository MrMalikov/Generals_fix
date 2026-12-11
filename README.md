# Zero Hour Alt-Tab Fix (by Ibo)

Fixes the **"Technical Difficulties... serious error"** crash and the **black screen** that
C&C Generals - Zero Hour shows when you alt-tab (or minimize) out of fullscreen, plus the
fullscreen window that refuses to let go of your desktop.

**Download:** [ZH_AltTab_Fix_by_Ibo_v2.0.zip](ZH_AltTab_Fix_by_Ibo_v2.0.zip?raw=true) (click, the download starts). Then follow the install steps below.

> ## ⚠️ Disclaimer - read before installing
>
> This package changes the game camera so you can **zoom out much further** (max zoom 570 instead of 310).
> **In single-player (campaign) this can ruin the experience**, because the screen is zoomed out far beyond
> what the missions were designed for. **Please do not install this if you do not play Generals Zero Hour in
> skirmish mode.**
>
> The alt-tab fix itself does not touch the camera. If you only want the crash fix, install `dinput8.dll`
> and `ZH_Fix.ini` and **skip `Data\INI\GameData.ini`** (that file is the only thing that zooms the camera out).

**Fix by Ibo, who identified the cause and fixed the bugs** (built together with Claude).

- Works on the **Steam** build of Zero Hour (tested) and finds its patch sites by byte signature,
  so it does not depend on fixed addresses.
- `Game.dat` / `Generals.exe` on disk are **never modified**. The fix is a small `dinput8.dll`
  that patches the running game in memory. Delete the DLL and everything is back to stock.
- Shows a small **"Ibo fix"** label in the bottom-right corner (a list of what is active for the
  first 12 seconds, then just the label). Turn it off with `Overlay=0`.

## What you get

| Problem | Fix |
|---|---|
| Crash / "Technical Difficulties" when alt-tabbing | The game keeps drawing after it released its graphics resources. The fix pauses drawing while the window is not in the foreground. |
| Black screen after coming back | The focus-driven `Reset_Device` is deferred and re-run safely from the game thread once focus has been stable for ~0.35 s. |
| Random null-pointer crashes in the renderer | Two small null-pointer guards (texture touch, struct copy). |
| Fullscreen window "traps" you, alt-tab does not show other windows | The window is minimized on focus loss, like the original game did. |
| Optional extras (included files) | Intro videos skipped, max camera zoom raised to 570 (default view unchanged). |

## Install (from a fresh Steam install)

1. Install Zero Hour from Steam, **launch it once**, and quit.
2. Open the game folder: Steam -> right-click the game -> Manage -> Browse local files.
   (typically `...\steamapps\common\Command & Conquer Generals - Zero Hour`)
3. Copy **everything inside `game_folder\`** from this zip into that folder
   (keep the `Data\INI\GameData.ini` path). You are adding:
   - `dinput8.dll`  - the fix
   - `ZH_Fix.ini`   - settings
   - `Data\INI\GameData.ini` - *(optional, see below)* max camera zoom 570
4. Start the game from Steam. Alt-tab as much as you like.

### Optional steps

- **Skip the intro videos:** in `Data\English\Movies\` rename `EA_LOGO.BIK`, `EA_LOGO640.BIK`,
  `sizzle_review.bik`, `sizzle_review640.bik` by adding `.off` to each name.
- **Camera zoom:** skip the `GameData.ini` file if you do not want it. It is the stock file with a
  single change, `MaxCameraHeight = 310.0` -> `570.0` (the default view is untouched; scroll wheel zooms further out).
- **Anti-aliasing:** if you still see black screens, set `AntiAliasing = 0` in
  `Documents\Command and Conquer Generals Zero Hour Data\Options.ini`.

### Important: GenTool

GenTool (`d3d8.dll` in the game folder) **detects the in-memory patches and blanks the mission** (black
screen about 20 s after a game starts). Do not use the two together. If you have GenTool, rename
`d3d8.dll` and `d3d8.cfg` (for example to `d3d8.dll.off`) while you use this fix.

## Uninstall

Delete `dinput8.dll` (and `ZH_Fix.ini` / `Data\INI\GameData.ini` if you added them). To undo the
optional steps, remove the `.off` suffix from the movie files. Steam "Verify integrity" also restores the stock files.

## Settings (`ZH_Fix.ini`)

```
[Fix]
DrawGate=1          ; pause drawing while the window is not in front
SkipFocusReset=2    ; 2 = defer the focus reset and run it later from the draw step (recommended)
NullGuards=1        ; the two renderer null-pointer guards
WindowKick=1        ; bring the window to the top after a rebuild
RegainViaHandler=1  ; rebuild by re-running the game's own activate handler
HookReset=1
UseVEH=1            ; crash logger
FocusThread=1       ; focus/hang watchdog + log
Overlay=1           ; bottom-right "Ibo fix" label (0 = off)
```

## Troubleshooting

The fix writes `ZH_CrashCatcher.log` next to `Game.dat`. A healthy start looks like:

```
site Reset_Device found at 0x........   (6 sites in total)
patch A draw-gate ... applied
patch R Reset_Device filter: applied
patch B1 / B2 / C ... applied
patch sites found by signature: 6/6; applied: gate=1 reset-filter=1 guards=3/3
```

- A site says **NOT FOUND**: your `Game.dat` is a build the signatures do not match. That patch is skipped
  (nothing is changed). Open an issue and attach the log and your `Game.dat` size/SHA-256.
- Game never starts: make sure `dinput8.dll` is the 32-bit file from this zip and that no other
  `dinput8.dll`/`d3d8.dll` mod is in the folder.
- Game crash on your side: attach `ZH_CrashCatcher.log` (it records the crash address, registers and call chain).

## How it works (short)

On focus loss the game calls `Reset_Device(0)` (release D3D resources) from its window-activation handler, but
the main loop keeps calling `W3DDisplay::draw`, which then touches freed/null resources. On regain, the game's own
reset sometimes hangs or leaves a black frame. The DLL:

1. finds the functions in the loaded `Game.dat` by byte signature (`?` = wildcard), no hard-coded addresses;
2. replaces the `W3DDisplay::draw` vtable slot with a gate (skip while not foreground / minimized / rebuilding);
3. hooks `Reset_Device`, skips the focus-loss call coming from the activate handler and runs the release/rebuild pair
   itself from the draw step on the game thread, after focus has been stable;
4. adds null guards to two functions that dereference released resources;
5. optionally draws the label through `IDirect3DDevice8::Present` (state saved and restored around it).

Signatures live at the top of `source/zh_fix.c`. They were derived from the original 1.04 `Game.dat`
(6,883,376 bytes) and verified against the current Steam `Game.dat` (6,545,984 bytes, SHA-256 starting `420fba1d`).

## Build from source

See `source/BUILD.txt`. One command with `ziglang` or MinGW-w64 (32-bit).

## Known limits

- Fullscreen only is what was tested. Direct3D 8 (stock renderer); wrappers such as dgVoodoo are untested.
- No widescreen field-of-view fix is included (the default 4:3-based view is left as the game ships it).
- It does not work together with GenTool (see above).

## Credits

Fix by **Ibo**, who identified the cause and fixed the bugs. Code written together with Claude (Anthropic).
MIT licensed - see `LICENSE`. Not affiliated with EA. Command & Conquer and Generals are trademarks of Electronic Arts.
