/* SPDX-License-Identifier: GPL-3.0-or-later
 * Code mods as DLLs: the interface between the runtime and a mod (services/mods_dll.cpp loads them).
 *
 * A mod is a folder under [fs] mods in the layout emulators use. Its exefs/ (where an emulator mod keeps IPS patches, which are not
 * applied here because the game code is compiled ahead of time) may also hold DLLs: every *.dll there (Linux: *.so, shared objects built
 * with -fPIC; the game executable exports the runtime symbols a mod links against) is loaded when play mode starts,
 * in the order of the mods (sorted by name, as for RomFS), and its export
 *
 *     extern "C" NXMOD_EXPORT int nxmod_init(const NxModApi* api, const char* mod_dir);   (NXMOD_EXPORT is __declspec(dllexport) on Windows)
 *
 * is called once at the game's first frame boundary, on the main thread, with mod_dir = the mod's folder (UTF-8). By then the game's
 * modules are mapped and relocated, so nxmod_init can check the game's code and data (e.g. a signature check of the build it targets).
 * Nonzero = the mod declines (wrong game build, ...): its hooks are removed and it gets no frame calls. So one mod folder can carry both an emulator's IPS and this runtime's DLL.
 *
 * Plain C, so a mod can be built with any compiler. The table only grows: a mod checks api->version >= the version it was written for, and
 * api->size before reading a field added later. Guest state is the lifted code's Ctx (recomp/include/nxrecomp/ctx.h).
 *
 * What a mod can do:
 *   - attach to the hook sites the game was lifted with (recomp/games/<game>/main.sites): inline, midhook and entry hooks, the same as
 *     the runtime's own features (nxrt/hooks.h). A site that is not in that list is never reached. A mod that needs sites of its
 *     own lists them beside its DLL in exefs/<any name>.sites, in the syntax of main.sites with only the kinds inline, midhook and
 *     entryhook, plus a line `@nsobid <main build ID>` (sites for another version are left out):
 *
 *         @nsobid DB93B0125F4850601D61C3EDDE012F8EB2ECFE77
 *         midhook 0x7100e1d03c      # comment
 *
 *     Set up lifts the game with main.sites plus the sites of the installed mods, so after installing, updating or removing such a
 *     mod the game is built again (the Play page says the build is out of date). A mod switched off in mod.ini keeps its sites (a
 *     site with no hook attached only passes through), so switching it on or off needs only the next start. Set up writes the list
 *     main was lifted with next to ObeliskChamber.exe (ObeliskChamber.sites); the runtime checks hook_inline / hook_mid /
 *     hook_entry in main against it (a warning in the log for a site this build lacks) and, at start, the installed mods' .sites
 *     files: a mod whose sites are missing is named on screen and marked "needs Set up" in the game's Mods menu.
 *     The condition flags (NZCV) are kept inside each lifted function, not in the Ctx: a hook must not read or set c->N, c->Z,
 *     c->C or c->V. A midhook that runs the rest of the function itself (call_guest at its own site) starts it with stale flags,
 *     so such a site must be where the flags are set again before they are read, e.g. right after a call or at a cmp / tst,
 *     never between a compare and the branch or csel that uses it. The full rule is in nxrt/hooks.h.
 *   - call any lifted guest function (call_guest) from a hook or the frame callback, on the thread and Ctx it was given.
 *   - read and write guest memory directly: guest addresses are host addresses (main is at main_base); is_mapped checks a range first.
 *   - run once per presented frame (on_frame), on the main thread with its Ctx.
 *   - (version 2) give the game a function of its own to call (make_function): an address that works wherever the game keeps a
 *     function pointer, such as a slot of a vtable copy or a callback. With make_writable, which lifts the write protection of
 *     the game's read-only data, a mod can add entries to the game's own menus without a hook site.
 *
 *   - (version 3) change the game's data files as the game's file system is set up (edit_file): the mod is handed a file's bytes,
 *     the game's or an installed RomFS mod's, and may replace them; several mods can edit the same file in turn, so two mods adding
 *     rows to one table no longer overwrite each other. Because the file system is set up before nxmod_init runs, a mod that edits
 *     files also exports
 *
 *         extern "C" NXMOD_EXPORT int nxmod_early(const NxModApi* api, const char* mod_dir);
 *
 *     which is called as soon as the DLL is loaded. The game is not in memory yet: only log, edit_file and the version 3 helpers
 *     (mod folders, host files, zstd, memory) may be used there. Nonzero = the mod declines, as for nxmod_init.
 *
 *   - (version 4) show a screen of rows in the game's own style, where the game module offers one (open_list): a label and a value
 *     per row, a help line, up to three tabs; left / right and the confirm button are the mod's to answer. For settings that are
 *     numbers or choices, which a plain menu of the game cannot change in place.
 *
 *   - (version 5) a panel of the mod's own settings in the overlay's Mods window ([gfx] mods_key, default F8) and on the menu's Mods
 *     tab (add_panel, panel_visible), drawn with simple widgets (NxModUi). The same calls, at the same places in NxModApi, as
 *     EmblemWeave's mod API version 4, so a mod written for either runtime's panels works in both: see "Two version 4s" below.
 *
 *   - (version 6) ask for a named interface table (get_interface): a lookup by name and version, so a feature is discovered
 *     instead of inferred from the API version. Interface tables start with size and version and grow only at the end; names are
 *     ASCII, case-sensitive and owned by a project prefix. This runtime answers "nxp.nxmod" (version 1: this table itself, so a
 *     plugin built on a shared layer such as Trinity reaches hooks, guest calls, memory and file edits) and "obeliskchamber.list"
 *     (version 1, NxModListApi: open_list). Version 6 is the one the three ports agreed in fefw-recomp issue #165, with the same
 *     member at the same place as EmblemWeave's version 6. Rules: docs/MOD_INTERFACES.md.
 *
 *   - (version 7) on-screen notices (notice): a short message the runtime shows over the game and removes by itself, at the same
 *     place as EmblemWeave's and Trinity's version 7 (offset 208, sizeof 216). From this version get_interface also answers the
 *     shared NXP interfaces "nxp.host" (game language and host details), "nxp.notice", "nxp.input", "nxp.capture", "nxp.render"
 *     (picture controls only) and "nxp.graphics", declared in nxrt/mod_nxp.h. Ported from EmblemWeave by XiØN (commit 2edf96c,
 *     GPL-3.0-or-later). Rules: docs/MOD_INTERFACES.md.
 *
 * Two version 4s. EmblemWeave's runtime (the same lineage) also has a version 4, whose first new member, add_panel, sits where ours has
 * open_list. Both take three arguments and answer an int, and the runtime tells the two apart by the first argument: open_list is
 * given the Ctx of the calling game thread, add_panel a title, which can never be that Ctx. So in this header the member is a union
 * of the two names, and version 5 adds panel_visible where EmblemWeave has it. A mod that needs open_list checks version >= 4 and
 * that the runtime is this one (a game module that offers no list screen answers 0); a mod that needs panels checks version >= 4
 * (EmblemWeave) or >= 5 (this runtime): both work in both. From version 6 a mod asks for open_list by name instead
 * (get_interface(api, "obeliskchamber.list", 1)), which is NULL on the other ports: the shared member stays for mods built before.
 *
 * Loading can be turned off with [fs] dll_mods = false. A DLL runs with the same rights as the game: install only mods you trust.
 */
#ifndef NXRT_MOD_API_H
#define NXRT_MOD_API_H

#include <stdint.h>

#include <nxrecomp/ctx.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NXMOD_API_VERSION 7u

/* The export of a mod's entry points: __declspec(dllexport) on Windows (a *.dll in exefs/), default symbol visibility on Linux (a *.so
 * built with -fvisibility=hidden still exports these two). Put it before the return type: extern "C" NXMOD_EXPORT int nxmod_init(...). */
#ifndef NXMOD_EXPORT
#if defined(_WIN32)
#define NXMOD_EXPORT __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define NXMOD_EXPORT __attribute__((visibility("default")))
#else
#define NXMOD_EXPORT
#endif
#endif

typedef void (*NxModInlineFn)(Ctx* c, uint64_t addr, void* user);
typedef int (*NxModSiteFn)(Ctx* c, uint64_t addr, void* user);   /* midhook / entry hook: nonzero = handled (nxrt/hooks.h) */
typedef void (*NxModFrameFn)(Ctx* c, void* user);
typedef void (*NxModFunctionFn)(Ctx* c, void* user);   /* a function the game calls: arguments in c->x[0..7], the result goes in c->x[0] */
struct NxModApi;
/* (version 6) the interface table named `name`, or NULL: see NxModApi::get_interface */
typedef const void* (*NxModGetInterfaceFn)(const struct NxModApi* api, const char* name, uint32_t version);


/* A game data file being set up (version 3, edit_file). data/size is the content as it stands: the game's file, or the file an
 * installed RomFS mod put in its place, after the editors registered earlier. replace() hands back new content (copied before it
 * returns; calling it again replaces the earlier call's). Not calling it leaves the file as it is. */
typedef struct NxModFile {
    const char* path;            /* as registered: "GameData/Job.bin" */
    const uint8_t* data;
    uint64_t size;
    void (*replace)(const struct NxModFile* file, const void* data, uint64_t size);
} NxModFile;
typedef void (*NxModFileFn)(const NxModFile* file, void* user);

/* A list screen (version 4, open_list). Rows are numbered from 0. Texts are UTF-8, written into out (n bytes, terminator included):
 * keep labels and values short (under 64 bytes), help under 160. Functions left NULL are skipped. */
typedef struct NxModList {
    uint32_t size;               /* sizeof(NxModList) of the mod */
    int pages;                   /* tabs, 1 to 3 */
    const char* titles[3];       /* their names (under 23 bytes each); they must stay valid while the screen is open */
    int count;                   /* rows */
    void* user;
    int (*page)(int row, void* user);                                /* the row's tab; NULL: all on the first */
    void (*label)(int row, char* out, uint64_t n, void* user);
    void (*value)(int row, char* out, uint64_t n, void* user);
    void (*help)(int row, char* out, uint64_t n, void* user);
    /* the confirm button on a row: the answer goes to the game's menu (Fortune's Weave: 3 closes the list, 13 keeps it open and
     * draws the row's value again, 0 does nothing). NULL: the list closes. */
    uint32_t (*pick)(Ctx* c, int row, void* user);
    void (*back)(void* user);                                        /* the cancel button: the list is closing */
    /* left (dir -1) or right (dir +1) on a row: nonzero when the row's value changed (it is drawn again) */
    int (*side)(Ctx* c, int row, int dir, void* user);
} NxModList;

/* (version 5; EmblemWeave's version 4) A mod's panel in the Mods window ([gfx] mods_key, default F8) and on the menu's Mods tab. Each
 * mod's panel is a section that folds open; the panel function draws the section's contents with these widgets, each frame they
 * are on screen.
 *
 * The panel function runs on the thread that presents frames, NOT the game's main thread, while the game keeps running. It may read
 * guest memory (check is_mapped first) and change the mod's own variables, but it must not call call_guest or change game state that
 * the game could be using at that moment: set a flag and do the work in on_frame instead.
 *
 * Labels are UTF-8. Two widgets of one panel need different labels; text after "##" is not shown but makes a label unique
 * ("Go back##1"). The functions that return int answer 1 when the player changed the value or pressed the button this frame.
 * The layout is EmblemWeave's, member for member. */
typedef struct NxModUi {
    uint32_t size;                                            /* sizeof(NxModUi) of the runtime */
    void (*text)(const char* text);
    void (*text_disabled)(const char* text);                  /* greyed out: hints, units, state */
    void (*text_colored)(uint32_t rgba, const char* text);    /* 0xRRGGBBAA */
    int (*checkbox)(const char* label, int* value);           /* value 0 / 1 */
    int (*slider_float)(const char* label, float* value, float min, float max, const char* format);   /* format NULL = "%.2f" */
    int (*slider_int)(const char* label, int* value, int min, int max, const char* format);           /* format NULL = "%d" */
    int (*button)(const char* label);
    void (*same_line)(void);                                  /* the next widget goes on the same line */
    void (*separator)(const char* label);                     /* a line across, with the label in it; NULL = a plain line */
    void (*begin_disabled)(int disabled);                     /* widgets up to end_disabled are greyed out and ignore input */
    void (*end_disabled)(void);
    int (*tree_node)(const char* label, int default_open);    /* 1 = open: draw the children, then call tree_pop */
    void (*tree_pop)(void);
    void (*tooltip)(const char* text);                        /* shown while the mouse is on the widget drawn just before */
} NxModUi;
typedef void (*NxModPanelFn)(const NxModUi* ui, void* user);

typedef struct NxModApi {
    uint32_t version;            /* NXMOD_API_VERSION of the runtime */
    uint32_t size;               /* sizeof(NxModApi) of the runtime */
    const char* game_id;         /* the game module's id, e.g. "fefw" */
    uint64_t main_base;          /* guest address of main's image */

    /* a log line under the tag "mod", naming the mod: pass the api pointer the mod was given (each mod gets its own table).
     * level 0 error, 1 warning, 2 info, 3 debug */
    void (*log)(const struct NxModApi* api, int level, const char* text);

    /* hooks at lifted sites (absolute guest addresses); each returns an id, 0 on failure. All of a mod's hooks are removed if it declines. */
    uint32_t (*hook_inline)(uint64_t addr, NxModInlineFn fn, void* user);
    uint32_t (*hook_mid)(uint64_t addr, NxModSiteFn fn, void* user);
    uint32_t (*hook_entry)(uint64_t addr, NxModSiteFn fn, void* user);
    int (*hook_remove)(uint32_t id);

    /* Calls the lifted function at addr with x0..x7 = args[0..nargs-1] and returns x0. Every register of c is as it was afterwards (the
     * call runs below c's stack pointer). Only from a hook or on_frame, with the Ctx they were given. An address that is not a lifted
     * function (is_function) is not called: a warning is logged and 0 returned. The function must return normally: a guest C++
     * exception that escapes it is not caught here. */
    uint64_t (*call_guest)(Ctx* c, uint64_t addr, const uint64_t* args, int nargs);

    /* 1 when every byte of [addr, addr + size) is mapped */
    int (*is_mapped)(uint64_t addr, uint64_t size);

    /* fn(c, user) once per presented frame on the main thread (the game's frame boundary), in the order registered */
    void (*on_frame)(NxModFrameFn fn, void* user);

    /* 1 when addr is the entry of a lifted guest function (or a host import thunk), i.e. something call_guest can call */
    int (*is_function)(uint64_t addr);

    /* ---- version 2 (check api->version >= 2 before use) ---- */

    /* Makes fn callable by the game and returns its guest address, 0 on failure (the runtime has a fixed number of these). When the
     * game calls that address, fn(c, user) runs on the calling thread with the guest registers in c: the arguments are c->x[0..7],
     * the function answers by writing c->x[0] and returning. It may use call_guest. The address stays valid for the whole run; if the
     * mod declines in nxmod_init, calls to it do nothing and answer 0. */
    uint64_t (*make_function)(NxModFunctionFn fn, void* user);

    /* Lifts the write protection of the pages holding [addr, addr + size) of guest memory (the game's vtables and other constant
     * data are read-only). 1 on success, 0 when the range is not mapped or the protection cannot be changed. */
    int (*make_writable)(uint64_t addr, uint64_t size);

    /* ---- version 3 (check api->version >= 3 before use). All of these may be called from nxmod_early. ---- */

    /* fn(file, user) is called for the game data file at `path` when the game's file system is set up: once per start, before the
     * game reads anything, on the thread that sets it up. path is the file's path in the game's data ("GameData/Job.bin", '/'
     * separated, ASCII case ignored). A file that does not exist is not created, and files over 256 MiB are not offered. Editors run
     * in the order registered (mods in name order). Returns 1, or 0 when it is too late (the file system is already set up: call
     * this from nxmod_early) or an argument is missing. Compressed files (.zst) arrive compressed: see zstd_*. */
    int (*edit_file)(const char* path, NxModFileFn fn, void* user);

    /* The installed mods, in the order they are applied: mod_count() folders, mod_folder(i) = the folder of mod i (UTF-8, no trailing
     * separator; NULL past the end). For a mod that reads files other mods ship beside their romfs/ and exefs/. */
    uint32_t (*mod_count)(void);
    const char* (*mod_folder)(uint32_t index);

    /* Host files by UTF-8 path. read_file copies up to cap bytes into buf and returns the file's whole size (so a result over cap
     * means the buffer was too small; buf may be NULL with cap 0 to ask for the size), -1 when the file cannot be read.
     * write_file replaces the file (through a temporary file beside it) and returns 1, 0 on failure. */
    int64_t (*read_file)(const char* path, void* buf, uint64_t cap);
    int (*write_file)(const char* path, const void* data, uint64_t size);

    /* zstd, for the game's .zst files. zstd_decompress returns the decompressed size, or -1 (bad data, or dst too small); with dst
     * NULL it returns the size the frame declares (-1 when it declares none). zstd_compress returns the compressed size, or -1; with
     * dst NULL it returns the largest size the result can have. level 0 = the library's default. */
    int64_t (*zstd_decompress)(const void* src, uint64_t src_size, void* dst, uint64_t cap);
    int64_t (*zstd_compress)(const void* src, uint64_t src_size, void* dst, uint64_t cap, int level);

    /* Memory for mods built without a C runtime: alloc returns size zeroed bytes (NULL on failure), free_mem releases them. */
    void* (*alloc)(uint64_t size);
    void (*free_mem)(void* p);

    /* ---- version 4 (check api->version >= 4 before use) ---- */

    /* Opens a list screen from the confirm handler of a menu item of the game (item = that item; c = the Ctx the handler was given).
     * The list is copied; its functions are called on the game thread while the screen is open. Returns 1 when the screen was made,
     * 0 when the game module offers no such screen or it could not be made. The answer the item's handler should then give the game
     * is the game's own for "opened a screen" (Fire Emblem: Fortune's Weave: 9). One list is open at a time.
     *
     * add_panel (version 5 here, EmblemWeave's version 4: the same member, see "Two version 4s" above): adds a section titled `title`
     * to the Mods window and the menu's Mods tab (see NxModUi): fn(ui, user) draws its contents each frame they are on screen and
     * the section is unfolded. From nxmod_init or later (one added in nxmod_init shows once nxmod_init has returned 0). Returns 1,
     * 0 when an argument is missing. Without an overlay (headless runs, or the overlay switched off) the panel is never drawn. */
    union {
        int (*open_list)(Ctx* c, uint64_t item, const struct NxModList* list);
        int (*add_panel)(const char* title, NxModPanelFn fn, void* user);
    };

    /* ---- version 5 (check api->version >= 5 before use; EmblemWeave: version 4) ---- */

    /* 1 while a mod's panel is on screen (the Mods window, or the menu's Mods tab; the game gets no input meanwhile). Any thread. */
    int (*panel_visible)(void);

    /* ---- version 6 (check api->version >= 6 and api->size before use; the same member at the same place as EmblemWeave's) ---- */

    /* The interface table named `name` (docs/MOD_INTERFACES.md), or NULL. Version 0 asks for any compatible version; a version newer
     * than the table this runtime provides is NULL. `get_interface(api, name, 0) != NULL` is how a mod asks whether an interface
     * exists. "nxp.nxmod" (version 1) answers `api` itself; "obeliskchamber.list" (version 1) an NxModListApi. May be called from
     * nxmod_early and from any thread; a returned table stays valid for the run. */
    NxModGetInterfaceFn get_interface;

    /* ---- version 7 (check api->version >= 7 and api->size before use; the same member at the same place as EmblemWeave's and
     *      Trinity's NxModApi 7) ---- */

    /* Shows a short on-screen notice that goes away by itself after a few seconds. The runtime owns drawing, placement, queueing,
     * expiry and duplicates; a mod never draws anything itself. Text is UTF-8, copied and cleaned before this returns (the caller
     * may free the buffer at once); a null pointer is ignored. Any thread, including workers and nxmod_init; drawn later on the
     * presenting thread. `level`: 0 error, 1 warning, 2 info, 3 debug, 4 success; unknown values show as info. The
     * runtime caps length and line count, merges identical notices, drops excess ones and puts errors first. */
    void (*notice)(const struct NxModApi* api, int level, const char* text);
} NxModApi;

/* "obeliskchamber.list" (version 1): the list screen of version 4 (open_list), by name. size = sizeof(NxModListApi) of the runtime. */
#define NXMOD_LIST_INTERFACE "obeliskchamber.list"
typedef struct NxModListApi {
    uint32_t size;
    uint32_t version;
    int (*open_list)(Ctx* c, uint64_t item, const struct NxModList* list);   /* as NxModApi::open_list (version 4) */
} NxModListApi;

typedef int (*NxModInitFn)(const NxModApi* api, const char* mod_dir);
typedef int (*NxModEarlyFn)(const NxModApi* api, const char* mod_dir);   /* optional export nxmod_early (version 3) */

#ifdef __cplusplus
}
#endif

#endif /* NXRT_MOD_API_H */
