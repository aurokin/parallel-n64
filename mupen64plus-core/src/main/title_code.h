#ifndef M64P_MAIN_TITLE_CODE_H
#define M64P_MAIN_TITLE_CODE_H

/* Titles whose own program needs other instructions at full speed (ADR-0026,
 * amendment of 2026-12-25). Only the running game's RDRAM holds them: a
 * savestate always has the game's own instructions, so it can be loaded at
 * either speed. */

/* Content load: looks the loaded ROM up and remembers its change, or none
 * when `full_speed` is 0. */
void title_code_select(int full_speed);

/* Once a field, after the cheat codes: puts the change in place if the
 * game's own instructions are all there. A load does the same. */
void title_code_apply(void);

#endif
