# Shader preparation files

With `GOW3_SHADER_PREP=1` (the launcher's *Prepare shaders at the first start*, off by default), at
the first start (and after the shader cache is cleared or its format changes) the port translates
the shader variants listed here from **the player's own game files** and builds the shader cache a
play session would have left, so the first visit to an area does not stop to translate shaders. The
loading screen says *Preparing shaders...* meanwhile (about 3 minutes for this list on a 12-thread
CPU, of which 46 s translating; the rest wrote the cache). The idea and the
design come from the Uncharted port's shader preparation (Mevlock/uncharted_pc-dev,
`docs/SHADER_PREPARATION.md`).

The prepared shaders and pipeline keys are written into one file in the cache folder,
`prepared-<n>.pack` (the seed pack layout, `cache_storage.h` `BeginCapture`), while the loading
screen says *Saving shaders to disk...*; it is attached at every start like a seed pack, and a
shader the game saves again later is a loose file that takes its place. Writing the ~60,000 blobs
as loose files took 29-40 s after the translations (each file created, renamed into place and
scanned by the antivirus; more threads do not help in one folder). `tools/make_seed_cache.py`
reads the prepared packs too.

Neither file holds game code or translated shaders:

- `tlou_shader_list.bin`: each variant's translation inputs without the shader code (user data
  registers, the resource descriptors the shader read, the fetch shader's vertex layout, the stage's
  runtime state), the pipeline keys (draw state and the variants a pipeline combines) and the order
  the pipelines were first used in. zlib-compressed (`vk_shader_list.h`).
- `shader_locations_CUSA00552.txt`: where each listed shader is in the game's files (PSARC, entry,
  offset, length, footer) and the bits the game changes in some pixel shaders when it loads them
  (`p=<dword>:<xor>`). For The Last of Us Remastered with update 1.11.

The current list comes from a checkpoint walk over the whole game (7 Dec 2026: the 536 tasks of the
story's levels, `tools/tlou_checkpoint_walk.py`): 21,474 variants of 16,518 shaders and 26,838
pipelines. Prepared into an empty cache: 21,184 variants and 25,069 pipelines (290 variants of
shaders whose first permutation lost its record are left to the game). The earlier list (main menu
and three routes, 1,429 variants) left 14 variants to translate on the university route instead of
684.

## Switches

`GOW3_SHADER_PREP=1` (preparation on; off by default), `GOW3_SHADER_LIST=<file>`, `GOW3_SHADER_LOCATIONS=<file>`, `GOW3_PREP_PACK=0` (the prepared blobs as loose files instead of one pack).

## Making a new list

The list is tied to the build's record layouts (`RuntimeInfo`, bindings, pipeline keys): a list made
by another layout is not read (the log says so), and must be made again.

1. Play or replay with an empty cache and `GOW3_VARIANT_RECORD=1 GOW3_GPU_CACHE_DIR=<folder>`: every
   translation's inputs are stored in its shader description (`GOW3_VARIANT_VERIFY=1` also translates
   each one a second time from them and compares). `tools/tlou_checkpoint_walk.py` does this over the
   whole game: it starts the game at each checkpoint in turn (`GOW3_START_TASK`), looks around and
   goes on, on a cache of its own prepared from the current list (so the new list holds the old one),
   and `--export` then runs steps 2 and 3 on that cache.
2. Start once more on that cache, still with `GOW3_VARIANT_RECORD=1` (shaders the title screen
   compiles before the warm-up has loaded them write their descriptions again, and without it lose
   their inputs), and with `GOW3_VARIANT_CHECK_CACHE=1
   GOW3_VARIANT_CODE_DUMP=<codes.bin> GOW3_SHADER_LIST_EXPORT=gow3_pc/shaders/tlou_shader_list.bin`:
   every recorded variant is translated again from its inputs and compared, the recorded codes are
   written for the next step, and the list is written.
3. `python tools/tlou_shader_locations.py --codes <codes.bin> --only-codes --index
   gow3_pc/shaders/shader_locations_CUSA00552.txt` scans the game's packages (about 7 minutes) and
   writes the index with the game's load patches. With `GOW3_SHADER_LOCATIONS=<index>`, step 2 also
   translates every variant from the game's files and compares.
