#include "tcp_bridge.h"

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "app_config.h"
#include "device_settings.h"
#include "link.h"
#include "wifi_manager.h"

#include "lwip/dns.h"
#include "lwip/err.h"
#include "lwip/ip_addr.h"
#include "lwip/pbuf.h"
#include "pico/time.h"
#include "lwip/sys.h"
#include "lwip/tcp.h"

enum {
    SLOT_FREE = 0,
    SLOT_RESOLVING,
    SLOT_CONNECTING,
    SLOT_OPEN,
    SLOT_CLOSING,
};

// A stalled upload may still receive every byte already granted to Windows.
typedef struct {
    uint8_t data[2 * PW_TCP_SEND_WINDOW];
    uint16_t len;
    uint32_t retry_ms;
} pending_upload_t;

static pending_upload_t s_pending[3];

typedef struct {
    uint8_t state;
    pending_upload_t *pending;
    uint8_t close_reason;
    bool want_close;
    bool abort_pcb;
    bool open_notify_pending;
    bool target_notify_pending;
    bool timing_pending;
    uint32_t phase_us, open_mark;
    pw_open_timing_t timing;
    uintptr_t dns_token;
    uint16_t download_credit;
    bool fin_pending;
    bool fin_sent;
    bool remote_eof;
    uint8_t id;
    bool output_pending;
    uint16_t credit_available;
    uint32_t credit_pending;
    uint32_t deadline_ms;
    struct tcp_pcb *pcb;
    ip_addr_t target_ip;
    uint16_t port;
    uint8_t *ring;
    uint16_t rx_head;
    uint16_t rx_len;
} tcp_slot_t;

static uintptr_t s_dns_generation;
static tcp_slot_t s_slots[PW_TCP_MAX_CONNECTIONS];
// Credit cannot be revoked once sent. Bound the extra outstanding data globally.
static tcp_slot_t *s_extra_owner;
_Static_assert(PW_DOWNLOAD_WINDOW >= TCP_WND && PW_DOWNLOAD_WINDOW <= UINT16_MAX, "Invalid download window");
_Static_assert(2 * PW_TCP_SEND_WINDOW <= TCP_SND_BUF, "Extra credit must fit lwIP");
// Track allocated slots, including pending DNS and deferred close notifications.
static uint32_t s_allocated[(PW_TCP_MAX_CONNECTIONS + 31u) / 32u];
_Static_assert(PW_RX_PART_SIZE >= PW_MAX_TCP_DATA, "A receive frame must fit in one receive buffer");
_Static_assert(PW_TCP_RX_BUF_SIZE >= TCP_WND, "Receive ring must hold the advertised window");
_Static_assert(PW_TCP_SEND_WINDOW <= TCP_SND_BUF, "Credit must fit lwIP send buffer");
static uint8_t s_rx_buf[PW_TCP_RX_RINGS][PW_RX_PART_SIZE];
static uint8_t *s_free_rings[PW_TCP_RX_RINGS];
static uint8_t s_free_count;
static uint32_t perf[PW_PERF_COUNT];
static bool received[PW_TCP_MAX_CONNECTIONS];
static uint32_t sample_ms, last_us;

static void peak(unsigned index, uint32_t value) {
    if (value > perf[index]) perf[index] = value;
}

// Sample after link_flush: queued bytes here could not enter the CDC FIFO.
void tcp_bridge_sample(void) {
    if (!link_connected()) {
        sample_ms = 0;
        return;
    }
    uint32_t now = sys_now(), us = time_us_32();
    if (sample_ms) {
        peak(PW_max_loop_us, us - last_us);
        ++perf[PW_loops];
        if (link_tx_free() < PW_LINK_TX_BUF_SIZE) ++perf[PW_cdc_pending];
        last_us = us;
        if (now - sample_ms < 2000) return;
        perf[PW_end_ms] = now;
        perf[PW_span_ms] = now - sample_ms;
        bool active = perf[PW_rx_B] || perf[PW_up_B] || perf[PW_out_B] ||
                      perf[PW_write_fail] || perf[PW_rx_retry];
        if (active) {
            link_send(PW_MSG_PERF, (const uint8_t *)perf, sizeof(perf));
        }
    }
    memset(perf, 0, sizeof(perf));
    memset(received, 0, sizeof(received));
    sample_ms = now;
    last_us = us;
}

static pw_tcp_close_reason_t begin_connect(tcp_slot_t *c);
static void tcp_dns_cb(const char *name, const ip_addr_t *ipaddr, void *arg);
static err_t tcp_connected_cb(void *arg, struct tcp_pcb *pcb, err_t err);
static err_t tcp_recv_cb(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err);
static err_t tcp_sent_cb(void *arg, struct tcp_pcb *pcb, uint16_t len);
static void tcp_err_cb(void *arg, err_t err);

static void release_ring(tcp_slot_t *c) {
    if (c->ring) s_free_rings[s_free_count++] = c->ring;
    c->ring = NULL;
    c->rx_head = 0;
    c->rx_len = 0;
}

static void release_upload(tcp_slot_t *c) {
    if (c->pending) c->pending->len = 0;
    c->pending = NULL;
}

static void slot_reset(tcp_slot_t *c) {
    release_upload(c);
    if (s_extra_owner == c) s_extra_owner = NULL;
    s_allocated[c->id / 32u] &= ~(1u << (c->id % 32u));
    release_ring(c);
    memset(c, 0, sizeof(*c));
}

static uint16_t rx_free(const tcp_slot_t *c) {
    return (uint16_t)(PW_TCP_RX_BUF_SIZE - c->rx_len);
}

static bool rx_push_pbuf(tcp_slot_t *c, const struct pbuf *p) {
    if (p->tot_len > rx_free(c)) return false;
    // Reserve the whole pbuf chain before copying: lwIP retries it intact on ERR_MEM.
    if (!c->ring) {
        if (!s_free_count) return false;
        c->ring = s_free_rings[--s_free_count];
    }
    uint16_t len = c->rx_len;
    for (const struct pbuf *q = p; q != NULL; q = q->next) {
        const uint8_t *src = (const uint8_t *)q->payload;
        uint16_t off = 0;
        while (off < q->len) {
            uint16_t tail = (uint16_t)((c->rx_head + len) % PW_TCP_RX_BUF_SIZE);
            uint16_t chunk = (uint16_t)(q->len - off);
            uint16_t room = (uint16_t)(PW_RX_PART_SIZE - tail);
            if (chunk > room) chunk = room;
            memcpy(c->ring + tail, src + off, chunk);
            len = (uint16_t)(len + chunk);
            off = (uint16_t)(off + chunk);
        }
    }
    c->rx_len = len;
    return true;
}

static void rx_consume(tcp_slot_t *c, uint16_t count) {
    c->rx_len -= count;
    if (!c->rx_len) {
        release_ring(c);
        return;
    }
    c->rx_head += count;
    if (c->rx_head >= PW_RX_PART_SIZE) c->rx_head -= PW_RX_PART_SIZE;
}

static void mark_failure(tcp_slot_t *c, pw_tcp_close_reason_t reason, bool abort_pcb) {
    if (c->want_close) return;
    c->want_close = true;
    c->abort_pcb = abort_pcb;
    c->close_reason = (uint8_t)reason;
    c->open_notify_pending = false;
    c->target_notify_pending = false;
    c->credit_pending = 0;
}

static void detach_and_close_pcb(tcp_slot_t *c, bool abort_connection) {
    struct tcp_pcb *pcb = c->pcb;
    if (pcb == NULL) return;
    c->pcb = NULL;
    tcp_arg(pcb, NULL);
    tcp_recv(pcb, NULL);
    tcp_sent(pcb, NULL);
    tcp_err(pcb, NULL);
    if (abort_connection) {
        tcp_abort(pcb);
    } else if (tcp_close(pcb) != ERR_OK) {
        tcp_abort(pcb);
    }
}

static void finish_slot(tcp_slot_t *c, uint8_t reason) {
    release_upload(c);
    c->state = SLOT_CLOSING;
    c->pcb = NULL;
    c->want_close = false;
    c->open_notify_pending = false;
    c->target_notify_pending = false;
    c->credit_pending = 0;
    c->remote_eof = false;
    c->dns_token = 0;
    release_ring(c);
    c->close_reason = reason;

    uint8_t payload[2] = {c->id, reason};
    if (link_send(PW_MSG_TCP_CLOSED, payload, sizeof(payload))) {
        slot_reset(c);
    }
}

static err_t tcp_connected_cb(void *arg, struct tcp_pcb *pcb, err_t err) {
    (void)err;
    tcp_slot_t *c = (tcp_slot_t *)arg;
    if (c == NULL || c->state != SLOT_CONNECTING || c->pcb != pcb) return ERR_OK;
    if (c->want_close) return ERR_OK;

    uint32_t now = time_us_32();
    c->timing.handshake_us = now - c->phase_us;
    c->phase_us = now;
    c->state = SLOT_OPEN;
    c->deadline_ms = 0;
    c->credit_available = PW_TCP_SEND_WINDOW;
    c->download_credit = PW_DOWNLOAD_WINDOW;
    c->credit_pending = 0;
    c->open_notify_pending = true;
    c->target_notify_pending = true;
    return ERR_OK;
}

// Reserve room for a full advertised TCP window so stalled downloads release their rings.
static uint16_t withheld(const tcp_slot_t *c) {
    return c->download_credit < TCP_WND ? (uint16_t)(TCP_WND - c->download_credit) : 0;
}

static bool send_rx_chunk(tcp_slot_t *c, uint16_t chunk) {
    uint16_t first = (uint16_t)(PW_RX_PART_SIZE - c->rx_head);
    if (first > chunk) first = chunk;
    uint8_t *payload = link_reserve(PW_MSG_TCP_DATA_OUT, (uint16_t)(chunk + 1u));
    if (!payload) return false;
    payload[0] = c->id;
    memcpy(payload + 1, c->ring + c->rx_head, first);
    if (chunk > first) memcpy(payload + 1 + first, c->ring, chunk - first);
    link_commit(payload);
    ++perf[PW_frames];
    perf[PW_out_B] += chunk;
    rx_consume(c, chunk);
    uint16_t before = withheld(c);
    c->download_credit -= chunk;
    uint16_t accepted = (uint16_t)(chunk + before - withheld(c));
    if (accepted && c->pcb) tcp_recved(c->pcb, accepted);
    return true;
}

static err_t tcp_recv_cb(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
    (void)err;
    tcp_slot_t *c = (tcp_slot_t *)arg;
    if (c == NULL || c->state != SLOT_OPEN || c->pcb != pcb) {
        if (p != NULL) pbuf_free(p);
        return ERR_OK;
    }
    if (p == NULL) {
        c->remote_eof = true;
        if (c->fin_sent) {
            // lwIP owns the closing PCB. Only the buffered response remains.
            tcp_arg(pcb, NULL);
            tcp_recv(pcb, NULL);
            tcp_sent(pcb, NULL);
            tcp_err(pcb, NULL);
            c->pcb = NULL;
        }
        return ERR_OK;
    }
    if (c->want_close || c->remote_eof) {
        pbuf_free(p);
        return ERR_OK;
    }
    // ERR_MEM leaves ownership with lwIP, which retries after a ring drains.
    if (!rx_push_pbuf(c, p)) {
        ++perf[PW_rx_retry];
        return ERR_MEM;
    }
    ++perf[PW_rx_calls];
    if (pcb->rcv_wnd < TCP_MSS) ++perf[PW_low_wnd];
    perf[PW_rx_B] += p->tot_len;
    peak(PW_rings_peak, PW_TCP_RX_RINGS - s_free_count);
    if (!received[c - s_slots]) {
        received[c - s_slots] = true;
        ++perf[PW_flows];
    }
    pbuf_free(p);
    return ERR_OK;
}

static err_t tcp_sent_cb(void *arg, struct tcp_pcb *pcb, uint16_t len) {
    tcp_slot_t *c = (tcp_slot_t *)arg;
    if (c == NULL || c->state != SLOT_OPEN || c->pcb != pcb || c->want_close) {
        return ERR_OK;
    }
    uint16_t limit = PW_TCP_SEND_WINDOW;
    if (s_extra_owner == c) limit += PW_TCP_SEND_WINDOW;
    uint16_t room = (uint16_t)(limit - c->credit_available);
    uint16_t grant = len < room ? len : room;
    c->credit_available = (uint16_t)(c->credit_available + grant);
    c->credit_pending += grant;
    return ERR_OK;
}

static void tcp_err_cb(void *arg, err_t err) {
    (void)err;
    tcp_slot_t *c = (tcp_slot_t *)arg;
    if (c == NULL || c->state == SLOT_FREE || c->state == SLOT_CLOSING) return;
    // lwIP has already released the PCB when this callback runs.
    c->pcb = NULL;
    c->want_close = true;
    c->abort_pcb = false;
    if (c->state == SLOT_CONNECTING) {
        c->close_reason = PW_TCP_CLOSE_CONNECT;
    } else {
        c->close_reason = PW_TCP_CLOSE_ABORTED;
    }
    c->open_notify_pending = false;
    c->target_notify_pending = false;
    c->credit_pending = 0;
}

static void tcp_dns_cb(const char *name, const ip_addr_t *ipaddr, void *arg) {
    (void)name;
    uintptr_t token = (uintptr_t)arg;
    tcp_slot_t *c = &s_slots[token & 0xffu];
    if (c->state != SLOT_RESOLVING || c->dns_token != token) return;
    c->dns_token = 0;
    if (ipaddr == NULL) {
        mark_failure(c, PW_TCP_CLOSE_DNS, false);
        return;
    }
    if (c->want_close) return;
    c->target_ip = *ipaddr;
    pw_tcp_close_reason_t result = begin_connect(c);
    if (result != PW_TCP_CLOSE_NORMAL) mark_failure(c, result, false);
}

static pw_tcp_close_reason_t begin_connect(tcp_slot_t *c) {
    struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_V4);
    if (pcb == NULL) return PW_TCP_CLOSE_MEMORY;

    c->pcb = pcb;
    tcp_arg(pcb, c);
    tcp_err(pcb, tcp_err_cb);
    tcp_recv(pcb, tcp_recv_cb);
    tcp_sent(pcb, tcp_sent_cb);
    tcp_nagle_disable(pcb);
    ip_set_option(pcb, SOF_KEEPALIVE);
    c->phase_us = time_us_32();
    c->timing.id = c->id;
    if (tcp_connect(pcb, &c->target_ip, c->port, tcp_connected_cb) != ERR_OK) {
        tcp_arg(pcb, NULL);
        tcp_recv(pcb, NULL);
        tcp_sent(pcb, NULL);
        tcp_err(pcb, NULL);
        tcp_abort(pcb);
        c->pcb = NULL;
        return PW_TCP_CLOSE_CONNECT;
    }
    c->state = SLOT_CONNECTING;
    c->deadline_ms = sys_now() + device_settings_current()->tcp_seconds * 1000u;
    return PW_TCP_CLOSE_NORMAL;
}

void tcp_bridge_init(void) {
    s_extra_owner = NULL;
    memset(s_pending, 0, sizeof(s_pending));
    memset(s_slots, 0, sizeof(s_slots));
    memset(s_allocated, 0, sizeof(s_allocated));
    s_free_count = PW_TCP_RX_RINGS;
    for (uint8_t i = 0; i < s_free_count; ++i) s_free_rings[i] = s_rx_buf[i];
}

pw_tcp_close_reason_t tcp_bridge_open(uint8_t id, const char *host, uint16_t port) {
    if (id >= device_settings_current()->max_connections) return PW_TCP_CLOSE_INVALID;
    tcp_slot_t *c = &s_slots[id];
    if (c->state != SLOT_FREE) return PW_TCP_CLOSE_INVALID;
    if (!wifi_manager_is_connected()) return PW_TCP_CLOSE_NO_WIFI;

    size_t host_len = strlen(host);
    if (host_len == 0 || host_len > 255 || port == 0) {
        return PW_TCP_CLOSE_INVALID;
    }

    memset(c, 0, sizeof(*c));
    c->id = id;
    s_allocated[id / 32u] |= 1u << (id % 32u);
    c->port = port;

    ip_addr_t literal;
    if (ipaddr_aton(host, &literal)) {
        c->target_ip = literal;
        pw_tcp_close_reason_t result = begin_connect(c);
        if (result != PW_TCP_CLOSE_NORMAL) slot_reset(c);
        return result;
    }

    c->state = SLOT_RESOLVING;
    c->deadline_ms = sys_now() + device_settings_current()->tcp_seconds * 1000u;
    // lwIP can complete a lookup after cancellation and slot reuse.
    c->dns_token = (++s_dns_generation << 8) | id;
    err_t err = dns_gethostbyname(host, &c->target_ip, tcp_dns_cb, (void *)c->dns_token);
    if (err == ERR_OK) {
        pw_tcp_close_reason_t result = begin_connect(c);
        if (result != PW_TCP_CLOSE_NORMAL) slot_reset(c);
        return result;
    }
    if (err == ERR_INPROGRESS) {
        return PW_TCP_CLOSE_NORMAL;
    }
    slot_reset(c);
    return PW_TCP_CLOSE_DNS;
}

static void queue_upload(tcp_slot_t *c, const uint8_t *data, uint16_t len) {
    if (!c->pending) {
        for (unsigned i = 0; i < sizeof(s_pending) / sizeof(s_pending[0]); ++i) {
            if (s_pending[i].len) continue;
            c->pending = &s_pending[i];
            c->pending->retry_ms = sys_now() + 10u;
            break;
        }
    }
    pending_upload_t *p = c->pending;
    if (!p || len > sizeof(p->data) - p->len) {
        mark_failure(c, PW_TCP_CLOSE_MEMORY, true);
        return;
    }
    memcpy(p->data + p->len, data, len);
    p->len += len;
}

static void flush_upload(tcp_slot_t *c) {
    pending_upload_t *p = c->pending;
    if ((int32_t)(sys_now() - p->retry_ms) < 0) return;
    uint16_t len = p->len > PW_MAX_TCP_DATA ? PW_MAX_TCP_DATA : p->len;
    err_t err = tcp_write(c->pcb, p->data, len, TCP_WRITE_FLAG_COPY);
    if (err == ERR_MEM) {
        p->retry_ms = sys_now() + 10u;
        return;
    }
    if (err != ERR_OK) {
        mark_failure(c, PW_TCP_CLOSE_SEND_FAILED, true);
        return;
    }
    perf[PW_up_B] += len;
    p->len -= len;
    if (p->len) memmove(p->data, p->data + len, p->len);
    else release_upload(c);
    tcp_output(c->pcb);
}

void tcp_bridge_send(uint8_t id, const uint8_t *data, uint16_t len) {
    if (id >= PW_TCP_MAX_CONNECTIONS || len == 0) return;
    tcp_slot_t *c = &s_slots[id];
    if (c->state != SLOT_OPEN || c->pcb == NULL || c->want_close) return;
    if (c->fin_sent || c->fin_pending || len > c->credit_available) {
        mark_failure(c, PW_TCP_CLOSE_PROTOCOL, true);
        return;
    }

    uint8_t flags = TCP_WRITE_FLAG_COPY;
    bool defer = !c->output_pending && len == PW_MAX_TCP_DATA && c->credit_available >= 2u * len;
    if (defer) flags |= TCP_WRITE_FLAG_MORE;
    c->credit_available -= len;
    if (c->pending) {
        queue_upload(c, data, len);
        return;
    }
    err_t err = tcp_write(c->pcb, data, len, flags);
    if (err != ERR_OK) {
        ++perf[PW_write_fail];
        if (err == ERR_MEM) queue_upload(c, data, len);
        else mark_failure(c, PW_TCP_CLOSE_SEND_FAILED, true);
        return;
    }
    perf[PW_up_B] += len;
    if (!c->credit_available) {
        ++perf[PW_no_credit];
        if (!s_extra_owner) {
            s_extra_owner = c;
            c->credit_available = PW_TCP_SEND_WINDOW;
            c->credit_pending += PW_TCP_SEND_WINDOW;
        }
    }
    c->output_pending = defer;
    if (defer) {
        // The connect deadline is unused once the socket is open.
        c->deadline_ms = sys_now() + 2u;
        return;
    }
    tcp_output(c->pcb);
}

void tcp_bridge_consumed(uint8_t id, uint16_t bytes) {
    if (id >= PW_TCP_MAX_CONNECTIONS) return;
    tcp_slot_t *c = &s_slots[id];
    if (c->state != SLOT_OPEN) return;
    if (bytes > PW_DOWNLOAD_WINDOW - c->download_credit) {
        mark_failure(c, PW_TCP_CLOSE_PROTOCOL, true);
        return;
    }
    uint16_t before = withheld(c);
    c->download_credit += bytes;
    uint16_t accepted = (uint16_t)(before - withheld(c));
    if (accepted && c->pcb) tcp_recved(c->pcb, accepted);
}

void tcp_bridge_fin(uint8_t id) {
    if (id >= PW_TCP_MAX_CONNECTIONS) return;
    tcp_slot_t *c = &s_slots[id];
    if (c->state == SLOT_OPEN && !c->fin_sent) c->fin_pending = true;
}

void tcp_bridge_close(uint8_t id) {
    if (id >= PW_TCP_MAX_CONNECTIONS) return;
    tcp_slot_t *c = &s_slots[id];
    if (c->state == SLOT_FREE || c->state == SLOT_CLOSING) return;
    if (c->want_close) return;
    c->want_close = true;
    c->abort_pcb = true;
    c->close_reason = PW_TCP_CLOSE_NORMAL;
    c->open_notify_pending = false;
    c->target_notify_pending = false;
    c->credit_pending = 0;
}

void tcp_bridge_abort_all(pw_tcp_close_reason_t reason) {
    for (uint8_t i = 0; i < PW_TCP_MAX_CONNECTIONS; ++i) {
        tcp_slot_t *c = &s_slots[i];
        if (c->state == SLOT_FREE || c->state == SLOT_CLOSING || c->want_close) continue;
        c->want_close = true;
        c->close_reason = (uint8_t)reason;
        c->open_notify_pending = false;
        c->target_notify_pending = false;
        c->credit_pending = 0;
        c->abort_pcb = true;
    }
}

void tcp_bridge_on_link_lost(void) {
    for (uint8_t i = 0; i < PW_TCP_MAX_CONNECTIONS; ++i) {
        tcp_slot_t *c = &s_slots[i];
        if (c->state == SLOT_FREE) continue;
        if (c->pcb != NULL) detach_and_close_pcb(c, true);
        slot_reset(c);
    }
}

void tcp_bridge_tick(void) {
    if (!link_connected()) return;

    // Rotate the first slot to share a congested CDC queue among active downloads.
    static uint8_t start;
    bool blocked = false;
    const unsigned end = start + PW_TCP_MAX_CONNECTIONS;
    for (unsigned pos = start; pos < end;) {
        unsigned id = pos % PW_TCP_MAX_CONNECTIONS;
        uint32_t bits = s_allocated[id / 32u] >> (id % 32u);
        if (!bits) {
            unsigned skip = 32u - id % 32u;
            if (skip > PW_TCP_MAX_CONNECTIONS - id) skip = PW_TCP_MAX_CONNECTIONS - id;
            pos += skip;
            continue;
        }
        unsigned offset = __builtin_ctz(bits);
        pos += offset + 1u;
        if (pos > end) break;
        uint8_t i = (uint8_t)(id + offset);
        tcp_slot_t *c = &s_slots[i];

        if (c->state == SLOT_CLOSING) {
            uint8_t payload[2] = {i, c->close_reason};
            if (link_send(PW_MSG_TCP_CLOSED, payload, sizeof(payload))) slot_reset(c);
            continue;
        }

        if (c->state == SLOT_RESOLVING && !c->want_close &&
            (int32_t)(sys_now() - c->deadline_ms) >= 0) {
            mark_failure(c, PW_TCP_CLOSE_TIMEOUT, false);
        }

        if (c->state == SLOT_CONNECTING && c->pcb && c->pcb->nrtx > c->timing.syn_retries)
            c->timing.syn_retries = c->pcb->nrtx;
        if (c->state == SLOT_CONNECTING && c->pcb != NULL && !c->want_close &&
            (int32_t)(sys_now() - c->deadline_ms) >= 0) {
            mark_failure(c, PW_TCP_CLOSE_TIMEOUT, true);
        }

        if (c->want_close) {
            if (c->pcb != NULL) detach_and_close_pcb(c, c->abort_pcb);
            finish_slot(c, c->close_reason);
            continue;
        }

        if (c->state != SLOT_OPEN) continue;

        if (c->open_notify_pending) {
            uint8_t payload[3] = {
                i,
                (uint8_t)(PW_TCP_SEND_WINDOW & 0xFFu),
                (uint8_t)((PW_TCP_SEND_WINDOW >> 8) & 0xFFu),
            };
            uint32_t queued = time_us_32();
            c->timing.ahead_bytes = PW_LINK_TX_BUF_SIZE - link_tx_free();
            if (!link_send(PW_MSG_TCP_OPENED, payload, sizeof(payload))) continue;
            c->timing.notify_us = queued - c->phase_us;
            c->phase_us = queued;
            c->open_mark = link_tx_tail();
            c->timing_pending = c->pcb != NULL;
            c->open_notify_pending = false;
        }
        if (c->target_notify_pending) {
            uint32_t ip = ip4_addr_get_u32(ip_2_ip4(&c->target_ip));
            uint8_t payload[7] = {
                i,
                (uint8_t)(ip & 0xFFu), (uint8_t)((ip >> 8) & 0xFFu),
                (uint8_t)((ip >> 16) & 0xFFu), (uint8_t)((ip >> 24) & 0xFFu),
                (uint8_t)(c->port & 0xFFu), (uint8_t)(c->port >> 8),
            };
            if (!link_send(PW_MSG_TCP_TARGET, payload, sizeof(payload))) continue;
            c->target_notify_pending = false;
        }
        // Never hold application data back for diagnostics. The consumer is polled, not timed on the wire.
        if (c->timing_pending && link_tx_consumed(c->open_mark)) {
            c->timing_pending = false;
            c->timing.dequeue_us = time_us_32() - c->phase_us;
            link_send(PW_MSG_OPEN_TIMING, (const uint8_t *)&c->timing, sizeof(c->timing));
        }
        if (c->pending) flush_upload(c);
        if (c->want_close) continue;
        if (c->fin_pending && !c->pending && !c->remote_eof) {
            if (tcp_shutdown(c->pcb, 0, 1) != ERR_OK) {
                mark_failure(c, PW_TCP_CLOSE_SEND_FAILED, true);
                continue;
            }
            c->fin_pending = false;
            c->fin_sent = true;
            c->output_pending = false;
        }
        if (c->output_pending && (int32_t)(sys_now() - c->deadline_ms) >= 0) {
            c->output_pending = false;
            tcp_output(c->pcb);
        }
        if (c->credit_pending != 0) {
            uint16_t grant = c->credit_pending > 0xFFFFu
                                 ? 0xFFFFu
                                 : (uint16_t)c->credit_pending;
            uint8_t payload[3] = {
                i,
                (uint8_t)(grant & 0xFFu),
                (uint8_t)(grant >> 8),
            };
            if (link_send(PW_MSG_TCP_CREDIT, payload, sizeof(payload))) {
                c->credit_pending -= grant;
            }
        }

        // Leave one frame for short replies above an 8 KiB bulk backlog.
        unsigned reserve = PW_LINK_TX_BUF_SIZE / 2u;
        unsigned burst = 2;
        if (c->rx_len <= PW_MAX_TCP_DATA) reserve -= PW_FRAME_OVERHEAD + 1u + PW_MAX_TCP_DATA;
        while (c->rx_len != 0 && c->download_credit) {
            uint16_t chunk = c->rx_len > PW_MAX_TCP_DATA ? PW_MAX_TCP_DATA : c->rx_len;
            if (chunk > c->download_credit) chunk = c->download_credit;
            // Do not fragment a frame just because the USB queue or ring is near its end.
            if (link_tx_free() < reserve + PW_FRAME_OVERHEAD + 1u + chunk) {
                blocked = true;
                break;
            }
            if (!send_rx_chunk(c, chunk)) break;
            start = (uint8_t)((i + 1u) % PW_TCP_MAX_CONNECTIONS);
            if (--burst == 0) break;
        }

        if (c->remote_eof && c->rx_len == 0 && !c->pending && !c->want_close) {
            if (c->pcb && withheld(c)) tcp_recved(c->pcb, withheld(c));
            mark_failure(c, PW_TCP_CLOSE_NORMAL, false);
        }
    }
    if (blocked) ++perf[PW_queue_block];
    peak(PW_queue_peak_B, PW_LINK_TX_BUF_SIZE - link_tx_free());
}
