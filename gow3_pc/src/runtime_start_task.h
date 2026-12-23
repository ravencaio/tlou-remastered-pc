/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Start at any task (checkpoint) of The Last of Us Remastered 1.11, for scripted runs that walk the
 * game (tools/tlou_checkpoint_walk.py grows the shipped shader list that way). 6 Dec 2026.
 *
 * The game's task graph is the DC module bin/dc1/tasks.bin: one record per task (0x118 bytes, type
 * tag 0x1f8c6762 in the upper half of the qword before it), {name pointer, sid32(name), sub-chapter
 * text id, level const name, its sid, ...}; the byte at +0x88 holds flags, and bit 4 (0x10) marks
 * the 29 tasks Story > Chapters offers as sub-chapters (the menu lists them under their level
 * area's chapter, with their text id as the label, or "<area>-<task name>" without one).
 *
 * GOW3_START_TASK=<task name> leaves that bit on the named task only: the Chapters page lists one
 * chapter (in the first row) with one sub-chapter, the task, and choosing it starts the game there
 * like any chapter (its level area, its spawn). GOW3_START_TASK=@<file> reads the name from a
 * file, again each time it changes: a walk picks the next task at the main menu without restarting
 * the game (the module stays loaded; the flags are written in place). An empty file gives the
 * chapters back. Tried and dropped: copying another task's record over the Prologue's (the game
 * looks tasks up by id and faults; with the id kept, the Prologue's level area loads with the other
 * task's player) and trading ids (the menu keeps the Prologue's record).
 *
 * The handler shares the render settings hooks on the DC module loader (runtime_dc_module_loaded
 * calls both). */
#pragma once
#include <stdint.h>
#include "runtime.h"

/* Whether GOW3_START_TASK is set (the loader then installs the DC module hooks). */
int runtime_start_task_wanted(void);
/* From the DC module hook: table is the relocated module + 0x10 (see runtime_render_settings.h). */
void runtime_start_task_module(const unsigned char *table);
/* The handler the DC module hooks call: the start task, then the render settings overrides. */
void ABI runtime_dc_module_loaded(const unsigned char *table);

/* GOW3_GOTO_TASK=<task name> or @<file> (22 Dec 2026): jump to a task without the menus. The game's
 * debug command switch-to-task (0x834040) queues a "play" command (mode 2, no delay, flag 1) for a
 * task node on the task graph manager 0x164a780; it looks the node up by an id that is not its
 * name's hash, so the node is taken from the task records read above (they are the nodes) and the
 * command is queued with the function the scripts' task-subnode-play uses (0x8349d0), on the
 * game's thread, from the task graph's per-frame update (0x648850, called by the frame loop
 * 0x5b50, which then runs the queued command). With @<file>, every change of the file's content
 * queues a jump to the task named by its first word (a walk writes "<name> <count>" so that the
 * same task can be asked for twice). The log says "Go to task: <name> (play queued)", or why not. */
int runtime_goto_task_wanted(void);
void runtime_goto_task_set_image(unsigned char *image);
/* The replacement of 0x648850: a queued jump first, then the game's update 0x834ab0. */
int ABI runtime_goto_task_update(void);
