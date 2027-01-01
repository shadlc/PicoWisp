#ifndef PICOWISP_TCP_BRIDGE_H
#define PICOWISP_TCP_BRIDGE_H

#include <stdint.h>

#include "protocol.h"

void tcp_bridge_init(void);
void tcp_bridge_tick(void);
void tcp_bridge_sample(void);

// Returns PW_TCP_CLOSE_NORMAL when the connection attempt was accepted.
// The final result arrives later as TCP_OPENED or TCP_CLOSED.
pw_tcp_close_reason_t tcp_bridge_open(uint8_t id, const char *host, uint16_t port);
void tcp_bridge_send(uint8_t id, const uint8_t *data, uint16_t len);
void tcp_bridge_consumed(uint8_t id, uint16_t bytes);
void tcp_bridge_fin(uint8_t id);
void tcp_bridge_close(uint8_t id);
void tcp_bridge_abort_all(pw_tcp_close_reason_t reason);
void tcp_bridge_on_link_lost(void);

#endif
