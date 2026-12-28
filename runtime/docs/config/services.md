# Console identity and services

Part of the [configuration reference](../CONFIG.md), which has the lookup order, the ini and environment variable rules, and what the Kind column means. A key keeps its ini section whatever topic it is listed under.

What the game is told about the console, the user and the title. Defaults match the game; there is rarely a reason to change them.

| Section | Key | Kind | Default | Environment variable | Read by | Meaning |
|---|---|---|---|---|---|---|
| `account` | `nickname` | Setting | `Player` | `NXRT_ACCOUNT_NICKNAME` | `src/services/common.cpp` | Nickname of the local user. |
| `account` | `uid` | Setting | the game's (Fortune's Weave: `00000000000000014645465752636d70`) | `NXRT_ACCOUNT_UID` | `src/services/common.cpp` | Local user id as 32 hex digits. Anything that is not 32 hex digits keeps the default. |
| `am` | `graphics_scale` | Setting | `10` | `NXRT_AM_GRAPHICS_SCALE` | `src/services/am.cpp` | Switch 2 graphics scaling answer (`GetGraphicsScalingParameters`): `10` is scale level 0, the console's full-quality one; `20` and `30` are levels 1 and 2. Pokopia's dynamic resolution tops out at 1920x1080 at level 0 docked, 1728x972 at level 1 and 1664x936 at level 2. Fortune's Weave renders smaller at `20` and `30`, and leaves out its early depth pass docked at `30` and handheld at both; with `[gfx] own_renderer` on it keeps that pass, as our renderer reads each scene there; the game's own renderer then draws it too after F7. |
| `am` | `operation_mode` | Setting | `docked` | `NXRT_AM_OPERATION_MODE` | `src/services/common.cpp` | `handheld` sets handheld mode. Any other value is docked. |
| `am` | `resolution` | Setting | empty (docked 1920x1080, handheld 1280x720) | `NXRT_AM_RESOLUTION` | `src/services/am.cpp` | Output size as `WIDTHxHEIGHT`, e.g. `1280x720`. Empty or not parseable: the default for the operation mode. |
| `boot` | `link` | Setting | `rtld` | `NXRT_BOOT_LINK` | `game-build/src/mpr_main.cpp` | `rtld`: the game's own loader relocates every module, as on the console. `host`: the runtime's linker does it instead, as a cross-check. |
| `boot` | `nvn` | Setting | `true` | `NXRT_BOOT_NVN` | `game-build/src/mpr_main.cpp` | `true`: the NVN front end and the graphics device are created. `false` (or `--no-nvn`): neither is. |
| `net` | `offline` | Setting | `true` | `NXRT_NET_OFFLINE` | `src/services/network.cpp` | `true`: no connection, no friends and no BCAT data (the start-up log line says so). |
| `process` | `entropy_seed` | Setting | `0x1234567890ABCDEF` | `NXRT_PROCESS_ENTROPY_SEED` | `src/kernel/svc_info.cpp` | Seed for GetInfo RandomEntropy, subtypes 0 to 3. |
| `process` | `pid` | Setting | `0x51` | `NXRT_PROCESS_PID` | `src/kernel/svc_info.cpp` | Process id returned by GetProcessId. The InitialProcessIdRange query uses the built-in `0x51` and ignores this key. |
| `process` | `program_id` | Setting | `0` | `NXRT_PROCESS_PROGRAM_ID` | `src/kernel/svc_info.cpp` | Value returned by GetInfo ProgramId. |
| `process` | `system_resource_size` | Setting | `0` | `NXRT_PROCESS_SYSTEM_RESOURCE_SIZE` | `src/kernel/svc_info.cpp` | Value returned by GetInfo SystemResourceSize. |
| `system` | `firmware` | Setting | `12.1.0` (Fortune's Weave `23.0.0`) | `NXRT_SYSTEM_FIRMWARE` | `src/services/common.cpp` | Firmware version that `set:sys` GetFirmwareVersion reports. |
| `system` | `language` | Setting | `auto` | `NXRT_SYSTEM_LANGUAGE` | `src/services/common.cpp` | Console language by name, e.g. `Japanese`. `auto` or empty: the player's pick in controls.ini (`[tweaks] language`, set in the launcher), else the Windows display language. A language the title lacks falls to its nearest sibling (British for American English, and so on), else American English. The log says which language was used and where it came from. |
| `system` | `nickname` | Setting | `nxrt` | `NXRT_SYSTEM_NICKNAME` | `src/services/common.cpp` | Console nickname. |
| `system` | `region` | Setting | empty (USA, 1) | `NXRT_SYSTEM_REGION` | `src/services/common.cpp` | Region by name (`Japan`, `USA`, `Europe`, `Australia`, `HongKongTaiwanKorea`, `China`) or number (Japan 0 to China 5). Empty: USA. |
| `time` | `zone` | Setting | `host` | `NXRT_TIME_ZONE` | `src/services/time.cpp` | `utc` (any case) sets UTC. Any other value uses the host time zone. |
| `title` | `account_save_journal` | Setting | `0` (Fortune's Weave 64 MiB) | `NXRT_TITLE_ACCOUNT_SAVE_JOURNAL` | `src/services/common.cpp` | Account save data journal size, in bytes. |
| `title` | `account_save_size` | Setting | `0` (Fortune's Weave 64 MiB) | `NXRT_TITLE_ACCOUNT_SAVE_SIZE` | `src/services/common.cpp` | Account save data size, in bytes. |
| `title` | `cache_save_journal` | Setting | `0` | `NXRT_TITLE_CACHE_SAVE_JOURNAL` | `src/services/common.cpp` | Cache save data journal size, in bytes. `0`: none. |
| `title` | `cache_save_size` | Setting | `0` | `NXRT_TITLE_CACHE_SAVE_SIZE` | `src/services/common.cpp` | Cache save data size, in bytes. `0`: none. |
| `title` | `device_save_journal` | Setting | `0` (Fortune's Weave 64 MiB) | `NXRT_TITLE_DEVICE_SAVE_JOURNAL` | `src/services/common.cpp` | Device save data journal size, in bytes. `0`: none. |
| `title` | `device_save_size` | Setting | `0` (Fortune's Weave 64 MiB) | `NXRT_TITLE_DEVICE_SAVE_SIZE` | `src/services/common.cpp` | Device save data size, in bytes. `0`: none. |
| `title` | `display_version` | Setting | the game's version (main's update: `131072` or `1.2.0`) | `NXRT_TITLE_DISPLAY_VERSION` | `src/services/common.cpp` | Display version string in the control data (GetDisplayVersion). Unset, ObeliskChamber.exe sets it from main's build ID at start-up. |
| `title` | `main_thread_core` | Setting | `0` | `NXRT_TITLE_MAIN_THREAD_CORE` | `src/services/common.cpp` | Main thread processor number (main.npdm). |
| `title` | `main_thread_priority` | Setting | `44` | `NXRT_TITLE_MAIN_THREAD_PRIORITY` | `src/services/common.cpp` | Main thread priority (main.npdm). |
| `title` | `main_thread_stack` | Setting | `1048576` (0x100000) | `NXRT_TITLE_MAIN_THREAD_STACK` | `src/services/common.cpp` | Main thread stack size, in bytes (main.npdm). |
| `title` | `name` | Setting | the game's title | `NXRT_TITLE_NAME` | `src/services/common.cpp` | Title name in the control data. |
| `title` | `program_id` | Setting | the game's (Fortune's Weave: `0x04007EF01F8AE000`) | `NXRT_TITLE_PROGRAM_ID` | `src/services/common.cpp` | Title id of the game. `[process] program_id`, when set, overrides it. Also the default for `save_owner_id`. |
| `title` | `save_owner_id` | Setting | the effective program id | `NXRT_TITLE_SAVE_OWNER_ID` | `src/services/common.cpp` | Owner id of the title's save data. Unset, it follows the program id. |
| `title` | `supported_languages` | Setting | empty (the 13 retail languages) | `NXRT_TITLE_SUPPORTED_LANGUAGES` | `src/services/common.cpp` | Comma list of language names (e.g. `AmericanEnglish,Japanese`), or a hex or decimal mask. Empty, or a list that names no language: the default. |
| `title` | `system_resource_size` | Setting | `0` (Fortune's Weave) | `NXRT_TITLE_SYSTEM_RESOURCE_SIZE` | `src/services/common.cpp` | SystemResourceSize the title reports (main.npdm). Fortune's Weave uses 0 so the SDK takes the heap path the runtime supports. |
