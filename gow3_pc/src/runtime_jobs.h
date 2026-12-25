#ifndef RUNTIME_JOBS_H
#define RUNTIME_JOBS_H
#include <stdint.h>
/* The Last of Us Remastered 1.11: a signal between the game's jobs that could arrive a frame late
 * (GOW3_JOB_SIGNALS, on by default; =0: as the game does).
 *
 * 25 Dec 2026: "Job System Deadlock Detected" (int 0x41 at 0xc88286) when a cutscene starts, on
 * Windows and Linux, 0.4.0 to 0.6.6. The particle system chains its jobs with declarations that
 * have no code of their own: "when this counter reaches 0, take one from that counter". A worker
 * (0xc87c10) picks such a declaration with the scheduler's lock held, releases the lock
 * (0xc88c70), takes it again (0xc89050) and only then takes one from the counter. In frames
 * without 3D (movies, loading screens) one of them (Run2 of particle-setup.cpp, argument 6 after
 * counter 5) has nobody waiting for it: the frame's job (0xe5d0) may end and free the frame's 27
 * counters while the worker is still between the two locks. The next frame gets the same places
 * (lowest free first) with new values, the late signal takes one from one of them, and it goes
 * from 0 to -1: the jobs waiting for exactly 0 wait forever. The PS4's workers own their cores,
 * so the gap is a few instructions there; on a PC Windows may stop a thread in it for
 * milliseconds, and movie frames are short. The late signal may also start the jobs of the next
 * frame too soon: a read of address 0x20 at 0xc4791b (DrawRegJob).
 *
 * With GOW3_JOB_SIGNAL_DELAY=3 to 10 ms, 6 of 8 games stopped in a movie without this (one with
 * the HALT and the counter at -1), 0 of 5 with it. Frames with 3D have no such signal.
 *
 * The declaration now takes effect under the lock it was picked with. Picked declarations come
 * before job lists of their level (0xc884ec), so the frame's last jobs cannot start, let alone
 * end, while one is left. */

enum { RUNTIME_JOBS_STUB_BYTES = 256 };
/* 1 when `at(offset)` holds the instructions of 1.11 (all the places used here). `readable` says
 * whether the image has these bytes. */
int runtime_jobs_code_matches(const unsigned char *image, uint64_t size);
int runtime_jobs_signals_wanted(void);
/* Writes the stub (RUNTIME_JOBS_STUB_BYTES at most) that replaces the call at the returned image
 * offset (5 bytes, `call rel32`). */
uint64_t runtime_jobs_build_stub(unsigned char *stub, const unsigned char *image);
/* At a HALT: what every waiting job waits for and what the counter holds, to stderr. */
void runtime_jobs_report(void);
#endif
