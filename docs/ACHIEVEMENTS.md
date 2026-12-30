# Achievements (work in progress)

Status: planning. This page tracks the achievements work while the draft PR is open.

## Goal

Achievements for the PC port: unlocked while playing and shown in game, with a list
in the launcher. They are built into the port, so no extra installs are needed, and they
work the same on Windows, native Linux and the Steam Deck.

## Plan

1. **List.** A data file (JSON) with every achievement: id, name, description, icon and
   the condition that unlocks it. Text lives in `locales/`, so it can be translated.
2. **Detection.** Read the game's own progress (chapter clears, recruits, support ranks,
   battle results and similar) at a few hooked points. Never poll every frame, and never
   change gameplay. Every condition comes from reverse engineering the game's state, not
   from guessing.
3. **Storage.** Unlocks are saved per save slot, next to the saves. One file keeps the
   global unlocks. Writes are atomic, like the save journal.
4. **In game.** A short toast when one unlocks, drawn by the port's overlay. A switch
   turns the toasts off.
5. **Launcher.** An Achievements page with unlocked and locked rows (hidden ones stay
   hidden) and the unlock dates.
6. **Retroactive unlocks.** When the game loads an existing save, unlock what that save
   has already reached.

## Switches

- `[achievements] enabled` (default on): the whole feature.
- `[achievements] toasts` (default on): the in-game popups.

## Open questions

- Which progress fields are safe to read at each hook (found by reverse engineering).
- Whether the Steam overlay should get its own hook for players who add the game to Steam.
