#ifndef PICOWISP_DEVICE_SETTINGS_H
#define PICOWISP_DEVICE_SETTINGS_H

#include <stdbool.h>
#include <stdint.h>

#include "../../shared/settings.h"

void device_settings_defaults(device_settings_t *out);
bool device_settings_valid(const device_settings_t *settings);

uint32_t device_settings_country(void);
void device_settings_init(void);
const device_settings_t *device_settings_current(void);
uint8_t device_settings_set(const device_settings_t *next, bool forget);

#endif
