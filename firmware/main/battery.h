#ifndef __BATTERY_H__
#define __BATTERY_H__

#include <stddef.h>
#include <stdint.h>

void   battery_init(void);
void   battery_deinit(void);
int    battery_read_mv(void);
int    battery_mv_to_pct(int mv);
void   bat_log_record(uint8_t wake_cause, int mv, int pct, uint8_t slot, uint32_t sleep_sec);
void   bat_log_dump_serial(void);
size_t bat_log_to_json(char *out, size_t out_len);

#endif /* __BATTERY_H__ */
