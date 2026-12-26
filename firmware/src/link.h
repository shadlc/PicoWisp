#ifndef PICOWISP_LINK_H
#define PICOWISP_LINK_H

#include <stdbool.h>
#include <stdint.h>

void link_init(void);
void link_receive(void);
void link_flush(void);
bool link_send(uint8_t type, const uint8_t *payload, uint16_t len);
// Single producer: fill the returned payload and commit before any other send.
uint8_t *link_reserve(uint8_t type, uint16_t len);
void link_commit(uint8_t *payload);
uint16_t link_tx_free(void);
uint32_t link_tx_tail(void);
bool link_tx_consumed(uint32_t mark);
bool link_tx_pending(void);
uint16_t link_tx_pull(uint8_t *dest, uint16_t limit);
bool link_connected(void);

#endif
