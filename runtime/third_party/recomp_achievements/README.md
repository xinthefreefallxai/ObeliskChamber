# Recomp Achievements (events part)

From [github.com/elripalda/RecompAchievements](https://github.com/elripalda/RecompAchievements) by Ripalda, commit
3b95f14d195a56e24cc12608d52b408398bd561a (Dec 11 2026), library version 1.2. Only what an events list needs is kept:
`include/rl_achievements.h`, `src/rl_achievements.c`, `src/rl_internal.h`, cJSON and rcheevos' `include`, `src/runtime` and
`src/util`. The RetroAchievements part (`rl_ra.c`, `rl_ra_http.c`, rcheevos' client, api and hash code) is left out. Files are unchanged; `src/rl_ra_stub.c` is ours: the two empty hooks of the left-out part that
`rl_achievements.c` calls.

Licences: `LICENSE` (Recomp Achievements License 1.0: free for any game; open-source games may use it under their own licence),
`third_party/cjson/LICENSE` (MIT), `third_party/rcheevos/LICENSE` (MIT, RetroAchievements; version in `third_party/rcheevos/VERSION`).

Built by `runtime/games/ObeliskChamber/CMakeLists.txt` into the `recomp_achievements` library; used by
`runtime/games/ObeliskChamber/ObeliskChamber_achieve.cpp`.
