#ifndef SLOT_STORE_H
#define SLOT_STORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PHOTO_MAX_SLOTS 5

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

/* Multi-photo album (5 full-resolution slots inside the 'photos' partition) */
int  photo_get_active(void);
void photo_set_active(int idx);
bool photo_has(int idx);
int  photo_count(void);
int  photo_find_target(int requested_idx); /* -1 = first empty, else active */
int  photo_next(int current);
void photo_save(int idx, const char *mode, const char *name, const uint8_t *data, size_t len);
bool photo_delete(int idx);
bool photo_display(int idx);
size_t photo_list_json(char *out, size_t out_len);
bool photo_read_raw(int idx, char *mode_out, size_t mode_len, uint8_t **buf_out, size_t *len_out);

void slot_set_status_shown(bool shown);
bool slot_is_status_shown(void);

#endif /* SLOT_STORE_H */
