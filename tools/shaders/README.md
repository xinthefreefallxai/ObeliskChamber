# tools/shaders: Ampere to SPIR-V shader translation

Offline translator that turns the game's Ampere (SM86, NVN2) shader machine code, and the DLSS CUDA kernels, into SPIR-V,
validates every output with `spirv-val` and writes the binding contract (`results.tsv`). It started as Ryujinx's Maxwell
translator (vendored, then replaced piece by piece by our code; History below) driven by a harness ported from
SuperMarioWonderRecomp. The Switch 1 (Maxwell) path is retired, the game being NVN2/Ampere only: the Maxwell decoder and
emitters, the stand-in Maxwell corpus (`corpus/sascha_dksh`), its oracle (`oracle/`) and smo-recomp's second translator
(`smo/`) are in git history. A block with a Switch 1 control section gets status `unsupported` (Switch 1 layout).

## Layout

| Path | What |
|---|---|
| `harness/` | C# console `spirv_harness` (single stage or `--batch`), `StaticGpuAccessor.cs` (answers the translator's GPU queries), the synthetic Ampere checks `--warp-tests` and `--self-tests` (`SelfTest*.cs`, expectations in `selftests_expected.tsv`) |
| `api/` | the translator's shared types (gpu accessor interface, graphics state, program info and descriptors, support and vertex info buffers, stage and texture enums; derived from the root of Ryujinx's `Ryujinx.Graphics.Shader`), compiled into the translator |
| `ast/` | the structured program's AST types (blocks, operations, operands, functions; derived from Ryujinx's `StructuredIr`), compiled into the translator |
| `backend/` | our SPIR-V back end (structured IR to SPIR-V; replaced Ryujinx's `CodeGen/Spirv`), compiled into the translator |
| `structure/` | our structurizer (IR basic blocks to the if/loop AST; replaced Ryujinx's StructuredProgram and goto elimination), compiled into the translator |
| `translate/` | the translator project (`NxShaderTranslator.csproj`, assembly `Nx.Shaders.Translator`, which compiles the folders here) and our translator driver and bookkeeping (emit, passes, back end; definitions, resources, emitter context, the decoded program and register types, the resource definitions and instruction type table; replaced Ryujinx's `Translation` folder, the types the front end needs from its `Decoders` and the definitions in `StructuredIr`), compiled into the translator |
| `ir/` | the translator's IR types (basic blocks, operations, operands, phis, instruction and storage enums; derived from Ryujinx's `IntermediateRepresentation`), compiled into the translator |
| `spirv/` | our SPIR-V module writer (`Nx.Shaders.Spirv`; replaced Ryujinx's `Spv.Generator`) |
| `scripts/` | `check_translator.sh` (translator check, below), `make_code_corpus.py`, `check_mufu_trig.py` |
| `licenses/` | licence texts of the borrowed code |
| `build/` | git-ignored: build output |

## Build

```powershell
dotnet build tools\shaders\harness\SpirvHarness.csproj -c Release   # first restore ~2 min (an unreachable NuGet feed times out), then seconds
```

Needs .NET SDK 10, the Vulkan SDK (`spirv-val`) and the project venv (`tools\.venv`) for the scripts.

## Use

Input is a corpus written by `ampere/extract_corpus.py` (`unique.tsv`, `code/<hash>.bin`, `ctrl/<hash>.bin`; `docs/AMPERE.md`
section 8): NVN2 control sections (docs/AMPERE.md section 3) and the CUDA kernel descriptors of the DLSS kernels. A folder in
Wonder's layout (`manifest.tsv` naming `code_<hash>.bin` and `ctrl_<hash>.bin`) is still read; its Switch 1 blocks come out
`unsupported` (Switch 1 layout).

```powershell
dotnet tools\shaders\build\bin\Release\net10.0\spirv_harness.dll --batch <corpus> --out <out> --jobs 8 [--host desktop|moltenvk] [--target-env vulkan1.3] [--no-retry]
dotnet tools\shaders\build\bin\Release\net10.0\spirv_harness.dll <code.bin> <ctrl.bin> -o x.spv
```

For GLSL text to read (the harness's own GLSL back end is gone): `spirv-cross --vulkan-semantics x.spv`.

Output: `<hash>.spv`, `results.tsv` (hash, group, stage, status, spirv-val result, bound resources in Maxwell and Vulkan
terms, translator messages, draw-time queries) and `summary.txt`. The binding scheme is Ryujinx's Vulkan one (set 0
uniform buffers with binding 0 reserved for the support buffer, set 1 storage buffers, set 2 textures, set 3 images; see
`refs\SuperMarioWonderRecomp\docs\nvn\TRANSLATOR.md`, which also explains the `ok-retry` status).

### Translator check

```bash
tools/shaders/scripts/check_translator.sh [out dir] [--no-build]   # build, --warp-tests, --self-tests, --fmz-check; exit 0 = pass (about 15 s)
```

`--self-tests <out dir> [--update] [--expected <tsv>] [--only <name part>] [flags]` translates about 3,300 synthetic Ampere programs
(warp ops, driver scenarios, every stage's attributes and system registers, memory and atomics, textures, LOP3/PLOP3, half ops,
control flow including BRX, fixed-seed random branchy programs, the emitter helpers through reflection) under 7 option sets (none,
`--no-float64`, `--host moltenvk`, `--no-divergent-barriers`, `--debug-mode`, `--native-iabs`, all combined) and compares the sha256
of each program's outputs (SPIR-V, plus messages, queries and any error text) with `harness/selftests_expected.tsv`. It
prints pass and fail counts and exits 1 on any difference; flags limit the run to one option set. `--update` rewrites the file: a
changed line is a changed translation, so review the diff before committing it. The programs are written in the harness; nothing
comes from a game. They reached every translator line the retired Maxwell stand-in corpus (`corpus/sascha_dksh`, in git history)
reached through Ampere code.

### FMZ (`--fmz`, off by default)

FMUL, FFMA, HMUL2 and HFMA2 can carry the FMZ mode (`.FMZ`; Ampere has no separate FMUL32I/FFMA32I, their immediate forms are
FMUL/FFMA, and no other op has the mode): on the hardware a zero factor makes the product 0 even times Inf or NaN, so FMUL gives 0
and FFMA gives its addend. By default the translator ignores the mode, as it always has (the product is IEEE: 0 * Inf = NaN), and
packed HMUL2/HFMA2 .FMZ stay `unsupported`. `--fmz` (any harness mode; `TranslationFlags.Fmz` for other callers) emits it: the
product is followed by a select on `a == 0 || b == 0` (FMUL and HMUL2: 0, FFMA and HFMA2: the addend; per half for the packed
forms, which then translate), before SAT. Technique and shape from our former `spirv-fmz` change to Ryujinx's Maxwell emitter
(SuperMarioWonderRecomp `tools/maxwell`, MIT, BelmanteGu; table below). Not measured in the game yet: it adds two compares, an
OR and a select per FMZ instruction, and changes only shaders with one; a switch to use it in the game would need a new
`SHADER_TRANSLATOR_VERSION` and an A/B.

- Census: `--batch` writes an `FMZ` line in `summary.txt` (blocks with an FMZ instruction, how many of them translated, the
  stages using them, and the instructions by mnemonic), with or without `--fmz`. `results.tsv` is unchanged.
- Check: `--self-tests <out dir> --fmz-check` (part of `check_translator.sh`) translates every self-test program under the default
  option set without and with `--fmz` and fails unless `--fmz` changes exactly the programs with an FMZ instruction (the
  `op.fmz_*` programs, whose expectations are for the seven default sets, without `--fmz`). `--self-tests <out dir> --fmz` runs
  the programs with it (a `custom` set with no expectations).

### Differences from Wonder's harness

- Host profile `--host desktop` (default): full precision, geometry shaders, float64. `--host moltenvk` reproduces Wonder's answers.
- `spirv-val` target defaults to `vulkan1.3`; the executable is found through `VULKAN_SDK` or `PATH`.
- Extra post-pass: `OpCapability MultiViewport` when a module decorates `ViewportIndex` without a capability (`docs/debug/001.md`).
- Integer abs (IABS and `|x|` operands) is emitted as `x * ((x >> 31) | 1)`, not `SAbs`: NVIDIA's shader compiler can hang the GPU on an integer abs of a small select (#121; technique from Mario Kart World Recomp's 0f7038e). `--native-iabs` emits `SAbs` again, for comparison.
- The translator is our own code in this folder, derived from Ryujinx's (History below; Wonder builds a Ryujinx checkout with patches).

## Provenance and licences

| Files | From | Licence |
|---|---|---|
| `harness/*`, the else-if change in `backend/SpirvBackend.cs` (formerly `spirv-else-if.patch`) | SuperMarioWonderRecomp `tools/maxwell/` | MIT, Copyright (c) 2026 BelmanteGu (`licenses/LICENSE.SuperMarioWonderRecomp.MIT`); modified as listed above |
| `api/`, `ir/`, `ast/`, `translate/`, `passes/`, `structure/`, `backend/` and `ampere/frontend/` files whose header names a Ryujinx origin (the translator; History below) | Ryubing, commit `a82350bb77` | MIT, Copyright (c) Ryujinx Team and Contributors (`licenses/LICENSE.Ryubing.MIT`) |
| `ampere/decoder/*.cs` (decode rules) | inverted from Mesa NAK `src/nouveau/compiler/nak/sm70_encode.rs` (no code copied); gaps filled by nvdisasm bit probing (`ampere/probe`) | MIT, Copyright © 2022 Collabora, Ltd. (`licenses/LICENSE.mesa-nak.MIT`) |

## Changes for the NVN back end (S4d)

- PIXLD (formerly the five `spirv-pixld-*.patch` files, now in `ir/` and `backend/`): PIXLD.MY_INDEX reads `gl_SampleID` (new `IoVariable.SampleId`), `gl_PerVertex` declares `ClipDistance[7]`. Before the patch 33,361 of 33,744 pixel blocks hit "Shader instruction Pixld is not implemented"; after it none do.
- `StaticGpuAccessor.cs`: the host profile reports no fragment shader interlock, so no module needs `SPV_EXT_fragment_shader_interlock`.
- `scripts/make_code_corpus.py <corpus> --out <dir> [--verify <results dir>]`: collapses the 67,506-block survey corpus to the 13,016 distinct code blocks, keyed by the first 16 hex digits of sha1(code). `--verify` checks that blocks sharing code gave identical SPIR-V (9,750 groups, 0 differ).

`spirv-nan.patch` was carried from Wonder but never applied (Wonder's published numbers were built without it); it was left out of the vendored translator (now our code) and stays in git history.

## Cache completeness (S40)

- `scripts/gap_corpus.py <romfs> --cache <spirv dir> --out <dir> [--programs programs.bin] [--all]`: scans the game files the way the
  setup tool does (MaterialArchive.arc and every pak MTRL asset, read from the paks, not from retrotool output) and writes the blocks
  the cache lacks as a `--batch` corpus plus `gap_report.json`. The survey corpus had missed 85 gun fragment blocks (328 programs)
  because retrotool stopped part way through `SamusGunMP1.pak`; see `docs/S40.md`.

## Fortune's Weave (nn::gfx, NVN2)

- `ampere/extract_corpus.py` also reads BNSH containers (`--romfs`, zstd), BNSH in `--main`, and DLSS CUDA kernels (`--exefs`);
  `docs/AMPERE.md` section 8. Results, commands and what the runtime needs: `notes/shaders.md` at the repo root.
- Translator changes (formerly patches, now in `translate/` and `passes/`): `ampere-resource-slots.patch` (32 constant banks and storage slots), `ampere-bindless-pool.patch` and
  `ampere-no-bindless-to-array.patch` (handles that are not one constant-buffer word index the texture and sampler pools),
  `ampere-bindless-offsets.patch` (offset emulation for pool-indexed textures).
- Harness: `--texture-pool N` / `--sampler-pool N` (pool array lengths, default 65536 / 4096), `--trace` (single block: stack of
  an exception), CUDA kernels through `CudaKernel.cs` (work group as specialization constants 0..2).

## Native fp16 and register questions (measurement tools)

Two questions decide whether native fp16 or other shader edits are worth building: how much of the hot shaders is half-precision math,
and how many registers our translation costs against the console's compiler. Nothing here holds or writes game data; the tools read the
player's own corpus and shader cache where they are and print counts.

- `sassdecode --census <corpus> --hashes 6385c299,ee541a5d,... [--out census.tsv]`: per console block, instruction classes (packed-half
  ALU, half packs and conversions, `.F16` texture results, fp32 ALU), the console's register count (control +0x4c, inferred) and the most
  frequent mnemonics. Corpus from `ampere/extract_corpus.py` (docs/AMPERE.md section 8).
- `fp16_census.py --hashes ... --spirv <cache>/spirv [--edited <cache>/edited] [--sass census.tsv]`: joins that with the translated
  SPIR-V (instructions, `UnpackHalf2x16` / `PackHalf2x16` calls the front end added) and marks shaders whose half share is 10% or more as
  candidates for a timing variant. `--self-test` checks the SPIR-V reader.
- `[nvn] pipeline_stats = <hash prefixes>|all` (runtime/docs/CONFIG_DEV.md) logs the driver's statistics of each pipeline with a listed
  shader (registers, instructions, as the driver names them) beside the console's register count; `pipeline_stats_report.py <log>` makes
  the table, `--compare A.log B.log` the differences between two runs (translated vs edited, a pass off vs on). `--self-test` checks the parser.

Which shaders a player's sessions have drawn with: `shader_usage.py --keys pipeline_keys.bin --results <cache>/results.tsv` joins the
prewarm key file (every graphics pipeline a draw created, with its shader hashes) and `<keys>.seen` (last session per key) with Set up's
`results.tsv`, and counts per stage how many translated shaders were drawn ever, in the last N sessions, and never. Compute and tessellated
shaders are not in the key file. `--used-out` lists the drawn hashes, most recent first. Reads files only.

Instruction forms only never-drawn shaders use: `sassdecode --forms <corpus> --out forms.tsv`, then `instruction_forms.py --forms forms.tsv
--used used.txt [--rare 3]` (used.txt from `shader_usage.py --used-out`). The translator works instruction by instruction, so checking the drawn
shaders covers their forms; a form only never-drawn shaders hold is the short list to check on purpose. Compute is left out unless
`--include-compute` (the key file does not record it).

## Shader verifier (`nxrt_shader_verify`, runtime/apps/shader_verify.cpp)

Runs two translations of the same shader on the GPU with identical seeded inputs and compares every output word (any NaN equals any NaN).
`--a` is the reference folder (the shader cache's `spirv`), `--b` the candidate (a new translator's output, a SPIR-V pass, `edited`); without
`--b` it runs A twice and reports shaders whose output is not deterministic. Bindings are matched by their NVN meaning from each folder's
`results.tsv`, so the two translations may number their bindings differently. Fragment shaders (second stage, not yet run on a GPU) are drawn as one
triangle over 32x32 float/int targets by our own vertex shader (runtime/apps/verify_stub_vs.h), which feeds every input seeded per-vertex values; the
targets compare like storage images. First stage: compute shaders with uniform and storage buffers
and 2D/3D/cube/array colour textures and storage images; other shapes are reported `unsupported`. Buffers compare bit for bit; float images
treat any NaN as equal to any NaN. Output, one line per shader:

| Status | Meaning |
|---|---|
| `pass` | every output word equal for every seed, and the shader wrote something (the detail counts the words; "native subgroup size" means the GPU could not run it 32 lanes wide) |
| `fail` | the first differing word, with the seed and how many words differ |
| `close` | only with `--tol-ulp`: not bit-equal, but every differing float word within the tolerance (the detail counts them, with the largest ulp and abs differences and how many were +0 against -0) |
| `untested` | no output word changed in any seed: the inputs never reached a store, so nothing was proven |
| `nondeterministic` | two runs of the same module differ (atomics, races): not comparable |
| `unsupported` | a shape this stage does not handle, or input bindings that do not match between A and B |
| `missing`, `error`, `not-run` | B lacks the module; a load or Vulkan failure; not run after a device loss |

A pass proves equality on the inputs tried, not on every input: branches that need particular constant values (light types, cascade counts)
are reached only with inputs captured from real draws (planned).

Real inputs: `[nvn] verify_capture = <hash prefixes>` (runtime/docs/CONFIG_DEV.md) makes a game session write the buffers and work-group
counts of the first few dispatches of those compute shaders to `verify_capture/<hash>/<n>/`; `--capture verify_capture` then runs each
captured dispatch (with every seed, which fills only what was not captured: textures, images). Without `--hashes`/`--all` it runs the
captured shaders. Random inputs rarely pass real guards (a particle count and each particle's age, a rectangle from c[0]): on the Dec 6
desktop run 87 of 150 compute shaders came out `untested`. A capture holds the game's data (constants, buffers), so it stays on the
tester's disk like `shader_replace_dir`'s files: never committed, never shipped. Pixel and vertex shaders would follow the same way.

    nxrt_shader_verify --a <cache>\spirv --b <candidate>\spirv --hashes ee541a5d,8ab94383 [--seeds 8] [--out verify.tsv]

Loop budget (`--loop-cap N`, default 262144, `0` turns it off): a seeded constant-buffer word that a loop reads as its count (a light
count, a skinning weight count) can make the loop run hundreds of millions of times, and the driver then resets the GPU (Dec 7 desktop
run: 3 of 3,688 shaders). The verifier gives every invocation one budget of loop-header passes, shared by all its loops
(`runtime/apps/verify_loopcap.h`), the same on both sides. A result's detail says how many loops were capped and how many could not
be (those can still hang). When A and B have different loop shapes the shader is reported `unsupported`, because their loops would stop
at different points. A pass under a cap that was reached covers only the capped run of the loop. The tool does not report whether the
budget ran out.

Tolerance (`--tol-ulp N [--tol-abs X]`): for a candidate that rounds differently on purpose (a rewrite that orders its maths its own
way), float words of storage images, colour targets and vertex outputs may differ by up to N ulps, or by up to X in value where at least
one side is a normal float (so small integers bitcast into float slots are not waved through). Inf and NaN never match a finite value.
Buffers stay exact, and so does the A-against-A determinism check. Such a shader reads `close`, never `pass`; whether the difference is
visible is for the screenshot comparison in game.

Chosen constants (`--cbuf-values file.tsv|dir`): writes listed constant-bank words over the seeded uniform buffers of A and B, so a check
can steer a shader down one path (a light kind, a cascade count, a box count within the game's limit) instead of whatever random words
pick. The TSV (tab-separated, UTF-8 with or without a byte-order mark) has a header with at least `bank` (the constant bank number, `3`, `c3`
or `cb3`), `word` (32-bit word index, decimal) and `first` (the value, hex); with a `constant` column only `yes` rows are used. A header
without those columns is an `error` for that shader, not a run on seeds alone. A folder holds `<hash>.tsv` (or `<hash>.baked.tsv`,
`cbuf_census_<hash>.tsv`) per shader, named with the full hash of the `.spv` file; a single file applies only to the
shader its name holds, and one whose name holds no hash is refused when several shaders are checked. The result's detail says how many
of the listed words were written into a bound bank; a word for a bank the shader doesn't bind, or past the bank's size, is not. The files hold values from the game
or chosen for it: they stay on the tester's disk.

Shaders the port never runs (`--not-used list.txt`, one hash prefix per line, `#` starts a comment): reported `not-used` and not run.
The console's NVIDIA DLSS module (subsdk0) carries 121 CUDA kernels that the translator turns into compute shaders. Our runtime
replaces that module, so none of them run in the port. Make the list on the tester's PC from the corpus (`cuda_kernels.tsv`) and keep
it there with the corpus. Shaders whose results legitimately change from run to run (`--may-vary h1,h2`), such as a float sum built
by atomics in completion order (ef6da91d) or a suspected race (77e4809e), are reported `varies` instead of `nondeterministic`.

### Rounding modes (translator 6)

`.RZ`, `.RM` and `.RP` on FADD, FMUL, FFMA, I2F/I2FP and conversions to half are honoured. Vulkan has no rounding mode per arithmetic
instruction, so `AmpereEmit.cs` takes the nearest result and moves it one unit when its exact error (fused multiply-add, or TwoSum)
says the mode wants the neighbour. The perspective pair `(input * w) * (1 / w)` is folded back to the input together with its rounding.
Known gaps: results below the smallest normal float (and FFMA products or results near it), and FFMA products that overflow before the
addend brings them back, can be one unit off; a GPU that flushes denormals can miss a step in some near-cancelling sums.
`nxrt_shader_verify` shows large differences against translator 5 on its huge seeded angles: one unit of the angle is another sine there.

### After a translator update

- **Lighting edit** (`lighting_edit.py`): the edit is reviewed against the TESTED SHA-256 of the translated module. When a translator
  change gives that shader a new SHA-256, the exact edits (`probes`, `fake_loops`) are redone on the new module and written only if
  `nxrt_shader_verify` (8 seeds with `--finite`: no inf/NaN or huge inputs, since the probes edit skips weight-0 probes where the plain shader computes 0 x inf; plain new module as A, edited as B) passes; `sun_shadows` (not exact) needs a new review and TESTED hash, so only the exact edits are written then (fake_loops changes the loops, which the verifier cannot compare; it stays tied to `_FAKE_LOOPS_SHA`, the one module its loop ids were read from). Otherwise the
  shader stays plain and `edit.json` names why under `left_alone`. The release package carries the checker in `tools/shaders/bin` when
  `make-release.ps1` finds `nxrt_shader_verify.exe` in the runtime DLL's build folder.
- **Every shader** (`translator_regress.py`): `--old` (the cache's `spirv` folder from the old translator) against `--new` (the same
  shaders from the new one). Byte-identical modules are skipped; changed ones go to the checker in batches, a lost GPU skips that shader
  and goes on. `--used` (from `shader_usage.py --used-out`) runs drawn shaders first; `--baseline` (an A-against-itself report of the
  old folder) separates regressions from shaders that never passed. Exit 1 on any regression. Local only: both folders are the
  player's own game.

`--stats` (needs VK_KHR_pipeline_executable_properties; NVIDIA offers it): each report line also gets the driver's register count and
binary size for A and B (`; A regs 167, binary N; B regs 128, binary M`), from the same pipelines the check makes. A register-count
experiment on an edited shader then needs no game run: `nxrt_shader_verify --a <plain> --b <edited> --hashes <h> --stats --finite`.

## History: from Ryujinx's translator to ours

The translator began as Ryujinx's (Ryubing, the community continuation of Ryujinx, `git.ryujinx.app/ryubing/ryujinx`, commit
`a82350bb774f70fcbd41c9987bf67a3775409963`; MIT, Copyright (c) Ryujinx Team and Contributors, `licenses/LICENSE.Ryubing.MIT`).
Set up and the release build first cloned it and applied our patches at build time; then it was vendored in `tools/shaders/translator`
with the patches applied in place, and replaced piece by piece. That folder is gone: every source file is now in our folders
(`api/`, `ir/`, `ast/`, `translate/`, `passes/`, `structure/`, `backend/`, `spirv/`, `ampere/frontend/`), and the project is
`translate/NxShaderTranslator.csproj` (assembly `Nx.Shaders.Translator`). Files derived from Ryujinx's name their origin in their
header (MIT, Copyright (c) Ryujinx Team and Contributors); the types keep Ryujinx's namespaces (`Ryujinx.Graphics.Shader.*`).

**Replaced, step by step:**
- Ryujinx's `Spv.Generator` (the SPIR-V module writer) is gone; our own writer is `spirv/` (`Nx.Shaders.Spirv`). The Khronos SPIR-V
  header it carried is `spirv/Khronos/spirv.cs`.
- Ryujinx's SPIR-V back end (`CodeGen/Spirv`: structured IR to SPIR-V) is gone; our own back end is `backend/` (`Nx.Shaders.Backend`),
  compiled into the translator assembly because it reads the translator's IR types. `translate/TranslatorContext.cs` calls it.
- Ryujinx's structurizer (`StructuredIr`: StructuredProgram, StructuredProgramContext, PhiFunctions, GotoElimination, GotoStatement, AstOptimizer;
  IR basic blocks to the if/loop AST) is gone; ours is `structure/` (`Nx.Shaders.Structure`), also compiled in. The AST node types
  and the resource definitions in `StructuredIr` were Ryujinx's until moved to `ast/` and `translate/` (below).
- Ryujinx's IR optimizations (`Translation/Optimizations`: Optimizer, Utils, ConstantFolding, Simplification, BranchElimination,
  DoubleToFloat, XmadOptimizer, GlobalToStorage, BindlessElimination, BindlessToArray) are gone; ours are `passes/` (`Nx.Shaders.Passes`),
  also compiled in. GlobalToStorage and the bindless passes were also compared on a scratch set
  of 101 synthetic programs under 6 setups, since the sample corpus reaches none of their helper or bindless paths.
- Ryujinx's transforms (`Translation/Transforms`: ITransformPass, TransformPasses, DrawParametersReplace, ForcePreciseEnable,
  VectorComponentSelect, TexturePass, SharedStoreSmallIntCas, SharedAtomicSignedCas, ShufflePass, VertexToCompute,
  GeometryToCompute) are gone; ours are also in `passes/`. They were also compared on
  a scratch set of 188 synthetic programs (Ampere and hand-encoded Maxwell: texture offsets, four-offset and bindless gathers,
  non-normalized coordinates, gather bias, SNORM buffers, vector indexing, draw parameters, small shared stores and signed shared
  atomics, vertex and geometry shaders as compute; 1,701 translations) under 7 host setups, since the sample corpus reaches few of
  their paths.
- Ryujinx's CFG and SSA construction and call handling (`Translation`: ControlFlowGraph, Dominance, Ssa, RegisterUsage, FunctionMatch (deleted with the Maxwell path),
  HelperFunctionManager) are gone; ours are also in `passes/`. They were also compared on a scratch set of 426 hand-encoded
  Maxwell programs (calls with branches, loops, conditional returns and predicate writes; the FSI helper patterns and near misses;
  unreachable blocks; doubles on a host without fp64; shuffles on 32-wide subgroups; 1,278 translations under 3 setups) and again on the earlier
  scratch sets, since the sample corpus has no calls and reaches few of their other paths.
- Ryujinx's translator driver and bookkeeping (all of `Translation`: Translator, TranslatorContext, TransformContext, EmitterContext,
  EmitterContextInsts, ResourceManager, ResourceReservations, ShaderDefinitions, ShaderHeader, AttributeUsage and the small enums
  and records) are gone; ours are `translate/`, also compiled in. Their types keep the namespace `Ryujinx.Graphics.Shader.Translation`
  and their names (the harness and the Ampere front end use the public ones). They were also compared on a scratch set of 51
  driver scenarios under 10 host and graphics-state setups (stage linking, VertexA/VertexB, the generated geometry and vertex
  passthrough shaders, transform feedback native and emulated, alpha test, alpha to coverage, BGRA swap, viewport and depth
  modes, tessellation, OpenGL and GLSL, vertex and geometry as compute; 510 runs), on every emitter helper called through
  reflection (161 overloads, 210 calls), and again on the earlier scratch sets (also with an extra descriptor set for arrays),
  since the sample corpus reaches few of these paths.
- Ryujinx's GLSL back end (`CodeGen/Glsl` with its helper functions, and `Ryujinx.Common`'s `EmbeddedResources` that loaded them) is
  gone, with no replacement (`TargetLanguage.Glsl` is gone too, below), and the harness has no `--glsl` any more. For
  GLSL text to read, run `spirv-cross --vulkan-semantics` on the SPIR-V. The self-tests' GLSL variants went with it (5,796 of the
  24,500 expectations); every other expectation is unchanged. The setups only they ran (driver `c` and `f`: TrianglesAdjacency,
  alpha test Equal and NotEqual; texture `g` and `gd`: their format and flag combinations; memory `ogl`: the OpenGL API) came
  back as SPIR-V variants `cv`, `fv`, `gv`, `gdv` and `spvgl` (4,347 expectations, made by the build before the GLSL removal).
- The Ampere front end no longer is a partial of Ryujinx's `InstEmit`: the Maxwell emitter helpers it used (constant-buffer,
  local and shared loads and stores, atomics, votes and ballots, float and integer comparisons, predicate logic, half
  immediates) and the decoder enums it names are our copies in `ampere/frontend/EmitHelpers.cs`, the LOP3 truth tables in
  `ampere/frontend/AmpereLop3.cs`, and `AttributeMap` (used by the driver) in `translate/AttributeMap.cs`. Ryujinx's
  Maxwell emitters kept their own originals until the Maxwell path went (below). ALD, AST, IPA, OUT and S2R no longer run Ryujinx's
  Maxwell emitters on a transcoded opcode (`RunMaxwell`, gone): `ampere/frontend/EmitAttributes.cs` has our copies of
  `InstEmitAttribute` and `InstEmitMove.S2r` (with the portable warp lowering), taking the decoded Ampere fields; the self-tests
  gained `attr.*.reg_edges` (expectations from the build before).
- Ryujinx's Maxwell path is gone (the game is NVN2/Ampere only): the decoder (`Decoders`) and the instruction emitters
  (`Instructions`), the Maxwell entry point (`Translator.CreateContext` and its graphics definitions from the Maxwell shader
  header) and the FSI function matching (`FunctionMatch`, which only ever matched Maxwell called functions; an Ampere
  program is one function, so it returned at once). The small types the driver and the Ampere front end still need are
  ours: `translate/DecodedProgram.cs` (the decoded program, its functions and blocks, the op record, the emitter
  delegate; only the Nop name the front end gives every op) and `translate/Register.cs` (registers, with the uniform
  registers). The emitter context lost what only Maxwell emitters used (the current op and block, the BRX target chain),
  and the front end's copies of the decoder enums are plain types. The harness answers a Switch 1 block with status
  `unsupported` (Switch 1 layout). The Maxwell test material went with it (the `corpus/sascha_dksh` stand-in corpus and its
  scripts, the oracle comparing with smo-recomp's translator, `smo/`). Self-tests and warp tests unchanged; the
  `--debug-mode` instruction comments are the same text.
- Ryujinx's IR types (`IntermediateRepresentation`: basic blocks, operations, operands, phis, the instruction, storage, I/O
  and texture flag enums) are now `ir/`, moved with a header naming each file's origin and otherwise unchanged (namespace,
  enum values, operand encoding and collection types kept), also compiled in.
- Ryujinx's AST node types and resource definitions (`StructuredIr`) and `CodeGen/CodeGenParameters` are now ours, moved the
  same way: the AST nodes, the structured program and function and the helper function mask in `ast/`; the buffer, texture,
  memory and I/O definitions, `ShaderProperties` and the instruction and operand type tables (`InstructionInfo`, `OperandInfo`,
  entry for entry) in `translate/`; `CodeGenParameters` in `backend/`. Namespaces, collection types (so resource listing
  order) and exception texts kept.
- Ryujinx's shared types at the assembly root (the gpu accessor interface with its default answers, graphics state, program
  info and descriptors field for field, the support and vertex info buffers, the stage, topology, sampler type and texture
  format enums with their name strings) are now `api/`, moved the same way. `Ryujinx.Common` is gone: `BitUtils.DivRoundUp`
  is written out in `translate/ResourceManager.cs`, and the graphics state's and buffers' `Array8`, `Array32` and `Array73`
  are our `[InlineArray]` structs (`api/InlineArrays.cs`; same sizes and field offsets, and the buffers' SPIR-V layout
  comes from their `GetStructureType`, unchanged).
- The vendored folder `tools/shaders/translator` is gone: its project is `translate/NxShaderTranslator.csproj` (assembly
  `Nx.Shaders.Translator`, was `Ryujinx.Graphics.Shader`), with the framework, language version and output paths of its
  `Directory.Build.props` in `translate/Directory.Build.props`; its licence copy duplicated `licenses/LICENSE.Ryubing.MIT`.
- Code Ampere input cannot reach is gone (self-test expectations unchanged): `TargetLanguage.Glsl` and `Arb` and every branch on
  the target language (the CAS loops for signed min/max atomics in GlobalToStorage, the `SharedAtomicSignedCas` transform and its
  helpers, the structurizer's non-SPIR-V call arguments), the unused GLSL name strings (`GlslSamplerTypeName`, the topologies'
  `GlslString`, the tessellation enums' `Glsl`), `ShaderProgram`'s text code, the back end's fragment shader interlock (no
  front-end op makes `FSIBegin`/`FSIEnd`; the IR ops and their emitter helpers stay, since the self-tests list every helper),
  `XmadOptimizer` (its 16-bit partial product patterns never form: no Ampere emitter masks a multiply's operands by 0xffff, and
  register values always come through a copy), `RegisterUsage` (an Ampere program is one function; CALL/RET stay inside main),
  and the harness's Switch 1 control-section reads. The `TargetApi.OpenGL` branches stay: the self-tests' `h`, `cv` and
  `spvgl` variants reach them.

Each replacement writes byte-identical output to the code it replaced, checked on the game corpus on a PC (12,009 of 12,009 modules
identical in a byte comparison of the two `spirv` output folders, also with `--debug-mode` for the structurizer). Until the Maxwell path
went, each was also checked in any build on the 45 synthetic programs of `--warp-tests` and the 222 code blocks of the Maxwell
stand-in corpus `corpus/sascha_dksh` under 7 option sets (now in git history). The checks after a translator change are now:
- `scripts/check_translator.sh` in any build (build, `--warp-tests`, `--self-tests`: about 3,300 synthetic Ampere programs
  under 7 option sets against `harness/selftests_expected.tsv`; Translator check above), which reaches everything
  the sascha corpus reached through Ampere code;
- the game corpus on the desktop (`--batch`, default and `--debug-mode`): every module byte-identical to the build before.

**Changes go in as normal commits**, credited in the commit message like any other change. There are no patch files
any more; the former ones are in git history (`tools/shaders/harness/translator/*.patch` before the vendored folder was added). A change that
alters any translated shader still needs a new `SHADER_TRANSLATOR_VERSION` (launcher `setup.rs`) so players' caches are translated
again, and a `translator_regress.py` run ("After a translator update" above).

### Former patches, now in the sources

| Former patch | File | Why |
|---|---|---|
| `portable-warp-shuffle` | `Translation/HelperFunctionManager.cs` (now `passes/HelperFunctionManager.cs`) | NVIDIA SHFL clamp and five-bit operands, safe invalid source; 32-lane warps emulated in wider subgroups (AMD wave64) |
| `portable-warp-move` | `Instructions/InstEmitMove.cs` (removed with the Maxwell path; the Ampere front end's copy: `ampere/frontend/EmitAttributes.cs`) | portable warp lowering (lane id and lane masks on the invocation's own 32-lane half; native on 32-wide subgroups) |
| `portable-warp-vote` | `Instructions/InstEmitWarp.cs` (removed with the Maxwell path; the Ampere front end's copy: `ampere/frontend/EmitHelpers.cs`) | portable warp lowering (votes on the invocation's own 32-lane half; native on 32-wide subgroups) |
| `spirv-else-if` | `CodeGen/Spirv/SpirvGenerator.cs` (now `backend/SpirvBackend.cs`) | "else if" chains emitted as nested selections; before, every ElseIf/Else after the first If was unreachable (from SuperMarioWonderRecomp `tools/maxwell`, MIT, BelmanteGu) |
| `spirv-pixld-iovariable` | `IntermediateRepresentation/IoVariable.cs` (now `ir/IoVariable.cs`) | PIXLD: new `IoVariable.SampleId` |
| `spirv-pixld-iomap-spirv` | `CodeGen/Spirv/IoMap.cs` (now `backend/Interface.cs`) | PIXLD: SPIR-V built-in SampleId |
| `spirv-pixld-iomap-glsl` | `CodeGen/Glsl/Instructions/IoMap.cs` (removed with the GLSL back end) | PIXLD: GLSL `gl_SampleID` |
| `spirv-pixld-declarations-spirv` | `CodeGen/Spirv/Declarations.cs` (now `backend/Interface.cs`) | PIXLD: SampleRateShading capability and `ClipDistance[7]` |
| `spirv-fmz` | `Instructions/InstEmitFloatArithmetic.cs` (removed with the Maxwell path; the Ampere front end's version, behind `--fmz`: `ampere/frontend/AmpereEmit.cs`, FMZ above) | FMUL/FFMA honour the FMZ mode: 0 * Inf/NaN gives 0 as on the hardware, not NaN (from SuperMarioWonderRecomp `tools/maxwell`, MIT, BelmanteGu) |
| `spirv-pixld-instemit` | `Instructions/InstEmit.cs` (removed with the Maxwell path) | PIXLD.MY_INDEX reads the sample index, other modes write 0 (upstream left the register unwritten: undefined in SPIR-V) |
| `ampere-uniform-registers` | `Decoders/RegisterConsts.cs` (now `translate/Register.cs`) | SSA room for the Ampere uniform registers UR0-62 and UP0-6, kept as Flag registers 4..75 |
| `spirv-call-args` | `StructuredIr/AstOptimizer.cs` (now `structure/Cleanup.cs`) | call arguments stay locals (GenerateCall crashed on texel-fetch scale calls); atomics with an unused result are kept; atomics and calls are not propagated into their use (they ran twice) |
| `spirv-g2s-c0-base` | `Translation/Optimizations/GlobalToStorage.cs` (now `passes/GlobalToStorage.cs`) | a global address made of two constant-buffer values prefers the c[0] (driver) addend as the storage descriptor |
| `ampere-resource-slots` | `Translation/ResourceManager.cs` (now `translate/ResourceManager.cs`) | NVN2's 32 constant banks (push constants in c[0x18]) and up to 32 storage buffers |
| `ampere-bindless-pool` | `Translation/Optimizations/BindlessElimination.cs` (now `passes/BindlessElimination.cs`) | bindless handles not pinned to one constant-buffer word index the texture and sampler pools, whatever produced them |
| `ampere-no-bindless-to-array` | `Translation/Optimizations/Optimizer.cs` (now `passes/Optimizer.cs`) | no BindlessToArray on Vulkan (an NVN2 uniform block's size is not known offline); fine derivatives from NVN2's SHFL.BFLY + FSWZADD spelling become OpDPdx/OpDPdy (helper lanes take part) |
| `ampere-bindless-offsets` | `Translation/Transforms/TexturePass.cs` (now `passes/TexturePass.cs`) | texture offset emulation for pool-indexed textures keeps the sampler binding and index (a bindless sample with a non-constant offset threw) |

`spirv-nan.patch` (Maxwell clamp/min/max drop NaN, from SuperMarioWonderRecomp) was carried in the repo but never applied by the
build, so it is not in these sources either; it stays in git history.

When the vendored folder was made, the harness built from it translated a local corpus of 12,009 shaders byte-identically to the
build from the patched Ryubing checkout.
