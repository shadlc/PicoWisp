#ifndef PICOWISP_SERVICE_H
#define PICOWISP_SERVICE_H

#include <stdint.h>

#include <stdbool.h>

void service_init(bool watchdog_reset);
void service_tick(void);
void service_handle_frame(uint8_t type, const uint8_t *payload, uint16_t len);
void service_on_link_lost(void);

#endif
