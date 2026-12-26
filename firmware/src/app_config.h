#ifndef PICOWISP_APP_CONFIG_H
#define PICOWISP_APP_CONFIG_H

#define APP_NAME                        "PicoWisp"
#define APP_VERSION                     "1.0.0"

// Static memory budget for the serial TCP bridge.
#define PW_TCP_MAX_CONNECTIONS          128
#define PW_TCP_RX_BUF_SIZE              11680
#define PW_TCP_RX_RINGS                 14
#define PW_RX_PART_SIZE                 PW_TCP_RX_BUF_SIZE
#define PW_TCP_SEND_WINDOW              10230

// USB CDC queues are larger than one maximum protocol frame.
#define PW_LINK_TX_BUF_SIZE             16384

#define WIFI_SCAN_MAX_RESULTS           20

#endif
