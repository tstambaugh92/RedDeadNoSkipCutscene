# PauseToSkip

A drop-in RedHook plugin (`PauseToSkip.red`) for Red Dead Redemption 1 on PC (Steam, run through Proton).

## Goals

During a cutscene:

1. **A never skips. At all.** No exceptions for scenes with their own skip code.
2. **Pause still pauses**, as in the stock game.
3. **Holding A for 1 second on the pause screen skips the cutscene.**
4. **No minimum wait.** The stock game refuses to skip in a cutscene's first 1.5 seconds. Remove that; the hold is the safeguard.
5. Bonus: a small circle fills up during the hold, around the game's own A or Enter icon, whichever device is in use.
6. The prompt is translated into every language the base game supports.

## Constraints

- Works with any controller. The user has a Steam Controller. Use the game's `@UI.ACCEPT` action, never raw pad input.
- Install by dropping one file next to `RDR.exe`. Uninstall by deleting it.
- A outside cutscenes (menus, prompts, minigames) must be unaffected.
- If the game version isn't recognised, turn the mod off and leave the game stock.

## Working with the user

- Post a short thought between big steps.
- Come back when there is something to test. Say plainly what has not been tested in the live game.

## Build and install

`./build.sh` (needs mingw-w64), then copy `PauseToSkip.red` next to `RDR.exe` in the Steam library's
`steamapps/common/Red Dead Redemption/`. The mod logs to `RedHook.Log` there, prefixed `[PauseToSkip]`.

## Things learned the hard way

- Scripts, including RedHook's script loop, are frozen while a cutscene is paused. Only UI code runs, so the
  mod works from the pause screen's update function.
- RedHook hands queued draws to its renderer when the game's `content/main` script ticks. On the pause screen
  nothing drawn appears unless we do that hand-over ourselves (`HandOver`).
- The game still presents frames while paused. The picture looks frozen because the scene is.
- Buttons added to the game's own `Cutscene_PausedPrompt` never show up. The prompt is drawn through RedHook.
- Scripts can ignore or miss a single "pressed" answer, so the skip is offered until it takes.
- Button icons are read at run time from the game's own `$/fonts/packed` sheets. Never commit game art.
- The prompt font is the game's "RDR2 Narrow", also read at run time from `game/flash.rpf`: letter shapes from
  `flash/sdf/<lang>/fonttexdict.wtd`, positions from `flash/<lang>/popup.wsf`. Both are zstd-compressed, hence
  `third_party/zstd` (v1.5.7, decoder only). Japanese, Korean and Chinese use system fonts.
- **Never read `.wsf`, `.wtd` or other "RSC" resources with the game's own file functions.** They assume zlib, and the game
  deliberately crashes (int3 on its file thread) when it meets zstd. This crashed every save load once. The mod opens the
  archive itself. The `.dds` icon sheets are fine.
- A build is only "tested" if the game was started after it was installed. Check the time of `RedHook.Log`.
- `IS_USING_KEYBOARD_AND_MOUSE` says which icon to show. It is checked every update, so the prompt switches live.
