# Shader preparation files

With `GOW3_SHADER_PREP=1` (the launcher's *Prepare shaders at the first start*, off by default), at
the first start (and after the shader cache is cleared, its format changes or this list does) the
port translates the shader variants listed here from **the player's own game files** and builds the
shader cache a play session would have left, so the first visit to an area does not stop to
translate shaders. The loading screen says *Preparing shaders...* meanwhile (35 s for this list on
a 12-thread CPU, longer with fewer threads). Then the graphics driver compiles the pipelines, once
per driver version (*Compiling shaders for this graphics driver...*, 268 s on that CPU; Esc or
Circle / B skips it, and it goes on at the next start). The idea and the design come from the Uncharted port's
shader preparation (Mevlock/uncharted_pc-dev, `docs/SHADER_PREPARATION.md`).

A cache that already has shaders, from playing or from an earlier list, keeps them: only the
variants and pipelines it lacks are added, numbered as that cache numbers its own. What the
preparation adds is one file of the cache, `prepared.pack` (`video_core/prepared_pack.h`).

Neither file holds game code or translated shaders:

- `tlou_shader_list.bin`: each variant's translation inputs without the shader code (user data
  registers, the resource descriptors the shader read, the fetch shader's vertex layout, the stage's
  runtime state), the pipeline keys (draw state and the variants a pipeline combines) and the order
  the pipelines were first used in. zlib-compressed (`vk_shader_list.h`).
- `shader_locations_CUSA00552.txt`: where each listed shader is in the game's files (PSARC, entry,
  offset, length, footer) and the bits the game changes in some pixel shaders when it loads them
  (`p=<dword>:<xor>`). For The Last of Us Remastered with update 1.11.

Another release of the game, or a copy without the update, holds the same shaders in other places
(CUSA00557 1.00: 3,503 of the 29,789). At a start with the preparation on, `tools/probe_tlou.py`
checks a sample of the index against the player's packages. When it does not fit, it reads them once,
writes an index for that copy (`shader_locations.txt` in the player data's `tlou-user` folder) and has
the cache prepared again (`tools/tlou_shader_index.py`).

The current list (23 Dec 2026) holds every material of the campaign and of Left Behind, read from
the game's packages (`tools/tlou_static_list.py`): 31,582 variants of 29,788 shaders and 40,060
pipelines. What the packages do not say (the state of each pass, the textures the engine binds, the
screen effects and compute shaders) comes from the recorded list before it, whose shaders are all in
this one: the checkpoint walk of 7 Dec 2026 (536 tasks, `tools/tlou_checkpoint_walk.py`), the title
screen and three routes, 21,304 variants of 16,605 shaders, 25,626 pipelines (commit a84c142). The
images each pass draws into come from the executable; they match all 14,050 recorded pixel shaders of
those passes. Multiplayer's own packages are not covered.

## Switches

`GOW3_SHADER_PREP=1` (preparation on; off by default), `GOW3_PREP_COMPILE=0` (the pipelines are only
compiled in the background), `GOW3_SHADER_LIST=<file>`, `GOW3_SHADER_LOCATIONS=<file>`.

## Making a new list

The list is tied to the build's record layouts (`RuntimeInfo`, bindings, pipeline keys): a list made
by another layout is not read (the log says so), and must be made again.

From the game's files:

1. `python tools/tlou_pak_materials.py <package> --places --out <package>.json` for each campaign
   package of `build/ps4/main` and for `patch` (the update's).
2. `python tools/tlou_static_list.py *.json --list <recorded list> --locations <its locations>
   --work <folder>` writes `static_list.bin` and `static_locations.txt` (about 3 minutes), copied
   here under the names above. It learns from the recorded list, so give it one made by playing (the
   last is in git, commit a84c142), not this one. `--check` generates the recorded shaders from the
   files alone instead and compares the SPIR-V.

By playing:

1. Play or replay with an empty cache and `GOW3_VARIANT_RECORD=1 GOW3_GPU_CACHE_DIR=<folder>`: every
   translation's inputs are stored in its shader description (`GOW3_VARIANT_VERIFY=1` also translates
   each one a second time from them and compares). Keep it on in every run on that cache: a stored
   shader is loaded instead of translated again, so a description written once without its inputs
   stays without them and is left out of the list. `tools/tlou_checkpoint_walk.py` does this over the
   whole game: it starts the game at each checkpoint in turn (`GOW3_GOTO_TASK`), looks around and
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
