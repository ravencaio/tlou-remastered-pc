#ifndef RUNTIME_ACHIEVEMENTS_H
#define RUNTIME_ACHIEVEMENTS_H

/* Connect when the runtime starts, even before the first trophy is earned. */
void runtime_achievements_start(void);

/* Trophy service callbacks: list is the PS4 service label, id the trophy ID.
 * Earlier trophies are restored from the port's own trophy file. */
void runtime_achievements_trophy(int list, int id, int earlier);

#endif
