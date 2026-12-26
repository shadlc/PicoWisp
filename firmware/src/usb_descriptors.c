/*
 * USB descriptors for PicoWisp's single CDC ACM serial function.
 * Based on TinyUSB's cdc_dual_ports example (MIT, Copyright (c) 2019 Ha Thach).
 */

#include <string.h>

#include "../../shared/settings.h"
#include "pico/unique_id.h"
#include "tusb.h"

enum {
    STRID_LANGID = 0,
    STRID_MANUFACTURER,
    STRID_PRODUCT,
    STRID_SERIAL,
    STRID_INTERFACE,
};

enum {
    ITF_NUM_CDC = 0,
    ITF_NUM_CDC_DATA,
    ITF_NUM_TOTAL,
};

#define EPNUM_NOTIF 0x81
#define EPNUM_OUT   0x02
#define EPNUM_IN    0x82

#define CONFIG_TOTAL_LEN (TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN)

static tusb_desc_device_t desc_device = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = PW_USB_DEFAULT_VID,
    .idProduct = PW_USB_DEFAULT_PID,
    .bcdDevice = 0x0100,
    .iManufacturer = STRID_MANUFACTURER,
    .iProduct = STRID_PRODUCT,
    .iSerialNumber = STRID_SERIAL,
    .bNumConfigurations = 1,
};

static const uint8_t desc_configuration[] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_NUM_TOTAL, 0, CONFIG_TOTAL_LEN, 0, 100),
    TUD_CDC_DESCRIPTOR(ITF_NUM_CDC, STRID_INTERFACE, EPNUM_NOTIF, 8,
                       EPNUM_OUT, EPNUM_IN, CFG_TUD_CDC_EP_BUFSIZE),
};

static const char *const string_desc_arr[] = {
    [STRID_LANGID] = (const char[]){0x09, 0x04},
    [STRID_MANUFACTURER] = "PicoWisp",
    [STRID_PRODUCT] = "PicoWisp",
    [STRID_SERIAL] = "",
    [STRID_INTERFACE] = "PicoWisp",
};

static uint16_t s_desc_str[32 + 1];
static uint16_t s_manufacturer[PW_USB_MANUFACTURER_UNITS + 1] = {
    (TUSB_DESC_STRING << 8) | 18,
    'P', 'i', 'c', 'o', 'W', 'i', 's', 'p',
};

void usb_set_boot_identity(const device_settings_t *settings) {
    desc_device.idVendor = pw_vid(settings);
    desc_device.idProduct = pw_pid(settings);
    uint32_t units = pw_manufacturer_length(settings);
    s_manufacturer[0] = (TUSB_DESC_STRING << 8) | (2 * (units + 1));
    for (uint32_t i = 0; i < units; ++i) {
        s_manufacturer[1 + i] = (uint16_t)(settings->manufacturer[2 * i] | (settings->manufacturer[2 * i + 1] << 8));
    }
}

uint8_t const *tud_descriptor_device_cb(void) {
    return (uint8_t const *)&desc_device;
}

uint8_t const *tud_descriptor_configuration_cb(uint8_t index) {
    (void)index;
    return desc_configuration;
}

uint16_t const *tud_descriptor_string_cb(uint8_t index, uint16_t langid) {
    (void)langid;
    unsigned int chr_count = 0;

    if (index == STRID_LANGID) {
        memcpy(&s_desc_str[1], string_desc_arr[STRID_LANGID], 2);
        chr_count = 1;
    } else if (index == STRID_MANUFACTURER) {
        return s_manufacturer;
    } else if (index == STRID_SERIAL) {
        char serial[PICO_UNIQUE_BOARD_ID_SIZE_BYTES * 2 + 1];
        pico_get_unique_board_id_string(serial, sizeof(serial));
        chr_count = (unsigned int)strlen(serial);
        if (chr_count > 32) chr_count = 32;
        for (unsigned int i = 0; i < chr_count; ++i) {
            s_desc_str[1 + i] = (uint16_t)(uint8_t)serial[i];
        }
    } else {
        if (index >= sizeof(string_desc_arr) / sizeof(string_desc_arr[0])) {
            return NULL;
        }
        const char *str = string_desc_arr[index];
        chr_count = (unsigned int)strlen(str);
        if (chr_count > 32) chr_count = 32;
        for (unsigned int i = 0; i < chr_count; ++i) {
            s_desc_str[1 + i] = (uint16_t)(uint8_t)str[i];
        }
    }

    s_desc_str[0] = (uint16_t)((TUSB_DESC_STRING << 8) | (2 * chr_count + 2));
    return s_desc_str;
}
