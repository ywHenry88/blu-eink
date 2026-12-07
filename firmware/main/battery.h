#ifndef __BATTERY_H__
#define __BATTERY_H__

#include <stdint.h>

void battery_init(void);
int  battery_read_mv(void);
int  battery_mv_to_pct(int mv);

#endif /* __BATTERY_H__ */
