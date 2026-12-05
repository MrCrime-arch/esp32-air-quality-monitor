#ifndef APP_STATE_H
#define APP_STATE_H

#include <stdint.h>
#include <stddef.h>
#include "sensor_types.h"

typedef enum {
    DEV_INIT = 0,
    DEV_RUN,
    DEV_DEGRADED,
    DEV_ERROR
} dev_state_t;

void        app_state_init(void);
void        app_state_update(const sensor_data_t *pkt);
dev_state_t app_state_get(void);
uint8_t     app_state_bad_mask(void);   // bit0=PMS, bit1=SHT, bit2=SCD
const char *app_state_name(dev_state_t s);
void        app_state_bad_names(uint8_t mask, char *buf, size_t len);

#endif