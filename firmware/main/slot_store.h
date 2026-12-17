#ifndef SLOT_STORE_H
#define SLOT_STORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    SLOT_PHOTO    = 0,
    SLOT_BADGE    = 1,
    SLOT_CALENDAR = 2,
    SLOT_COUNT    = 3,
} display_slot_t;

const char *slot_name(display_slot_t slot);
display_slot_t slot_from_name(const char *name);

display_slot_t slot_get_active(void);
void slot_set_active(display_slot_t slot);

void slot_save(display_slot_t slot, const char *mode, const uint8_t *data, size_t len);
void slot_clear(display_slot_t slot);
bool slot_has(display_slot_t slot);
display_slot_t slot_next(display_slot_t current);
bool slot_display(display_slot_t slot, bool wifi_connected);

void slot_set_status_shown(bool shown);
bool slot_is_status_shown(void);

#endif /* SLOT_STORE_H */
