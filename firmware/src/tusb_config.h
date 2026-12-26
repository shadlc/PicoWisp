#ifndef _TUSB_CONFIG_H_
#define _TUSB_CONFIG_H_

#ifdef __cplusplus
extern "C" {
#endif

#define BOARD_TUD_RHPORT       0
#define BOARD_TUD_MAX_SPEED    OPT_MODE_DEFAULT_SPEED
#define CFG_TUSB_RHPORT0_MODE  (OPT_MODE_DEVICE | OPT_MODE_FULL_SPEED)

#ifndef CFG_TUSB_MCU
#error CFG_TUSB_MCU must be defined by the device family build
#endif

#ifndef CFG_TUSB_OS
#define CFG_TUSB_OS            OPT_OS_NONE
#endif

#ifndef CFG_TUSB_DEBUG
#define CFG_TUSB_DEBUG         0
#endif

#define CFG_TUD_ENABLED        1
#define CFG_TUD_MAX_SPEED      BOARD_TUD_MAX_SPEED

#ifndef CFG_TUSB_MEM_SECTION
#define CFG_TUSB_MEM_SECTION
#endif
#ifndef CFG_TUSB_MEM_ALIGN
#define CFG_TUSB_MEM_ALIGN     __attribute__((aligned(4)))
#endif

#ifndef CFG_TUD_ENDPOINT0_SIZE
#define CFG_TUD_ENDPOINT0_SIZE 64
#endif

// One CDC ACM function is the complete USB device.  The data endpoints feed
// the framed protocol in link.c; there is no USB network or HID function.
#define CFG_TUD_CDC            1
#define CFG_TUD_CDC_RX_BUFSIZE 4096
#define CFG_TUD_CDC_TX_BUFSIZE 4096
#define CFG_TUD_CDC_EP_BUFSIZE 64

#define CFG_TUD_ECM_RNDIS      0
#define CFG_TUD_NCM            0
#define CFG_TUD_MSC            0
#define CFG_TUD_HID            0
#define CFG_TUD_MIDI           0
#define CFG_TUD_VENDOR         0
#define CFG_TUD_AUDIO          0
#define CFG_TUD_VIDEO          0
#define CFG_TUD_DFU_RUNTIME    0

#ifdef __cplusplus
}
#endif

#endif
