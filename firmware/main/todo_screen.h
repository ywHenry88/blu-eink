#pragma once
#include <stdint.h>
#include <stdbool.h>

#define TODO_BYTES 43200
#define TODO_LIMIT 6

typedef enum { TASK_TAP, TASK_HOLD, TASK_CANCEL, TASK_SETUP, TASK_STATUS } task_action_t;
static inline task_action_t task_action(int64_t us)
{
    if (us >= 5000000) return TASK_STATUS;
    if (us >= 2000000) return TASK_SETUP;
    if (us >= 1600000) return TASK_CANCEL;
    return us >= 800000 ? TASK_HOLD : TASK_TAP;
}

static inline int first_open(unsigned count, unsigned done)
{
    for (int i=0; i<count; i++) if (!(done & (1u<<i))) return i;
    return 0;
}

// Start from a fresh copy of the Studio mono image on every redraw.
void todo_render(uint8_t *pixels, unsigned count, unsigned done, int selected,
                 bool pending, bool failed);
