# fncheck: whole-function tests of the lifter

Runs real calls of guest functions twice, as lifted code (`runner.cpp`) and under Unicorn (`uc_replay.py`), from the same recorded entry state, and compares registers, flags and every writable page at the return. The single-instruction oracle (`../difftest`) and the end-to-end programs (`../e2e`) test code we write; fncheck tests the lifter on the game's own functions and data.

## Self-test (no game data)

`python fncheck.py selftest` builds the `../e2e` test programs, records the first calls of each of their functions under Unicorn, lifts each program, builds a runner and checks every call. Exit code 0 = no difference. On Linux (clang 18) 865 calls of 10 programs were equal; three planted lifter bugs (from `../difftest/mutation.py`) gave 84 differences.

## A game's functions

1. **Sites.** A function is recorded only where the build has an entry hook on it. List the functions in a mod's `exefs/<name>.sites` (`entryhook <address>` lines and `@nsobid <build ID>`, see `game-build/release/fefw_build.py`) in a test install and run Set up, which lifts main with those sites.
2. **Record.** Run the game with `[diag] fn_record` = a file of the same addresses (and `fn_record_calls`, `fn_record_dir`, `fn_record_depth`, `fn_record_pages`, `fn_record_below`, `fn_record_seeds`; `runtime/docs/CONFIG_DEV.md`). The folder gets `base.fnc` (main's pages and the other modules' data pages at the first recorded call, with the module list), `modules.fnc` (the other modules' code) and one file per call.
3. **Runner.** `cmake -S recomp/oracle/fncheck -B <dir> -G Ninja -DCMAKE_TOOLCHAIN_FILE=recomp/cmake/clang-cl.cmake -DFNC_MODULE_LIB=<build>/fefw_main.lib` and build `fncheck_runner` (`runner.cpp` plus `game_stubs.cpp`: no flat function table, and the HLE bodies run the lifted original). To follow imports (calls into the SDK, libm and the other modules), also link the other lifted modules: `-DFNC_EXTRA_MODULES="sdk;subsdk0;subsdk1;subsdk2;rtld" -DFNC_EXTRA_LIBS=<their libraries>`, all of the game's modules.
4. **Check.** `python fncheck.py check --base <dir>/base.fnc --cases <dir> --runner <runner exe>`. The report gives per function the calls that were equal, differ, incomplete (a page the recording lacks), leave the module (an SDK call, an SVC) or trap, then each difference. With `--modules <dir>/modules.fnc` (and a runner built with the other modules) a call into another module runs there on both sides instead of leaving: Unicorn's PLT slots are bound to the first module that defines the symbol, in load order, and the runner's host imports resolve the same way. A runner built with the other modules follows imports only with `--modules`, so it also serves checks without it. Calls whose only differences are registers a call may clobber (x1 to x18, v0 to v7, v16 to v31), after the lifted side followed an import, are reported as `import-regs`, not as a difference: the lifted sdk's string routines are native (`recomp/games/fefw/config.py` inline_replace) and leave those registers alone.
4b. **Native HLE bodies.** By default the runner's `nx_hle_*` run the lifted original. To test native ones, add `-DFNC_REAL_HLE=<names> -DFNC_HLE_SOURCES=<files>` (plus `FNC_HLE_INCLUDES` / `FNC_HLE_LIBS` if they need them) and set the body's switch in the environment of `check`, which the runner inherits. A function replaced inline cannot carry an entry hook itself, so record its callers.
5. **Fewer incomplete calls.** `python fncheck.py seeds --base <dir>/base.fnc --cases <dir> --out seeds.txt` finds, for each incomplete call, the global that points at the missing object, and writes them as seed slots. Record again with `[diag] fn_record_seeds = seeds.txt`; each round can reach one more step of a chain of globals and pointers.

Recorded files, site lists, runners linked with a game's module and reports are game data: keep them under `work\` on the PC that made them, never in the repository.

## Rules of the comparison

- Judged only when both sides return. A status that differs between the sides is a difference.
- Registers the ABI leaves undefined after a return are not compared when the lifter relies on that (`NXRECOMP_OPT`: `tregs` = x8 to x17, `flags` = NZCV), as in `../e2e`. FPSR is not compared (not modelled, `docs/GAPS.md`).
- Unicorn runs the `max` CPU model, as `../e2e` does.
- No verdict: Unicorn's step limit (`timeout`) and a runner that cannot map the recording on this PC (`unmappable`). A lifted timeout or crash where Unicorn returned is a difference.
- `check` skips case files of another recording run (the `rec` id in each header) left in the same folder.
- A function that reads the clock (CNTVCT) gets the host's time as lifted code and Unicorn's as reference, so it differs by design.
