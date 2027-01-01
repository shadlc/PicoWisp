param([string]$Build = "$PSScriptRoot/../../firmware/build")
$ErrorActionPreference = 'Stop'
$src = "$PSScriptRoot/../../firmware/src"
$bridge = Get-Content "$src/tcp_bridge.c" -Raw -Encoding utf8
function Section($begin, $end) {
    $i = $bridge.IndexOf($begin)
    if ($i -lt 0) { throw "Missing source marker: $begin" }
    $j = $bridge.IndexOf($end, $i)
    if ($j -lt 0) { throw "Missing source marker: $end" }
    $bridge.Substring($i, $j - $i)
}
$test = @"
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "app_config.h"
#include "protocol.h"
#define TCP_WND PW_TCP_RX_BUF_SIZE
struct pbuf { uint8_t *payload; uint16_t len, tot_len; struct pbuf *next; };
typedef int err_t;
typedef uint32_t ip_addr_t;
enum { ERR_OK, ERR_MEM, TCP_WRITE_FLAG_COPY = 1, TCP_WRITE_FLAG_MORE = 2 };
#define TCP_SND_BUF (16 * 1460)
static uint32_t now;
#define sys_now() now
#define tcp_output(pcb) ((void)0)
static bool stalled;
static uint8_t sent_bytes[4096];
static unsigned written;
static err_t tcp_write(void *pcb, const uint8_t *data, uint16_t len, uint8_t flags) {
    if (stalled) return ERR_MEM;
    assert(written + len <= sizeof sent_bytes);
    memcpy(sent_bytes + written, data, len);
    written += len;
    return ERR_OK;
}
$(Section 'enum {' 'static void peak')
$(Section 'static void release_ring' 'static void detach_and_close_pcb')
static uint8_t frame[1024];
#define link_reserve(type, size) frame
#define link_commit(payload) ((void)0)
static unsigned credited;
#define tcp_recved(pcb, size) (credited += (size))
$(Section 'static uint16_t withheld' 'static err_t tcp_recv_cb')
$(Section 'static void queue_upload' 'void tcp_bridge_close')
static pw_tcp_close_reason_t begin_connect(tcp_slot_t *c) {
    c->state = SLOT_CONNECTING;
    return PW_TCP_CLOSE_NORMAL;
}
$(Section 'static void tcp_dns_cb(const char *name, const ip_addr_t *ipaddr, void *arg) {' 'static pw_tcp_close_reason_t begin_connect')
static void test_flow(void) {
    tcp_slot_t *c = &s_slots[0];
    c->state = SLOT_RESOLVING;
    c->dns_token = 512;
    ip_addr_t ip = 42;
    tcp_dns_cb(NULL, &ip, (void *)256);
    assert(c->state == SLOT_RESOLVING && c->dns_token == 512);
    tcp_dns_cb(NULL, &ip, (void *)512);
    assert(c->state == SLOT_CONNECTING && c->target_ip == ip);

    c->state = SLOT_OPEN;
    c->pcb = (void *)c;
    c->credit_available = PW_TCP_SEND_WINDOW;
    uint8_t bytes[2046];
    for (unsigned i = 0; i < sizeof bytes; ++i) bytes[i] = (uint8_t)i;
    stalled = true;
    tcp_bridge_send(0, bytes, 1023);
    tcp_bridge_send(0, bytes + 1023, 1023);
    assert(c->pending && c->pending->len == 2046 && !c->want_close);
    now = 10;
    flush_upload(c);
    assert(!written && c->credit_available == PW_TCP_SEND_WINDOW - 2046);
    stalled = false;
    now = 20;
    flush_upload(c);
    flush_upload(c);
    assert(!c->pending && written == sizeof bytes && !memcmp(bytes, sent_bytes, written));
    tcp_bridge_fin(0);
    assert(c->fin_pending);

    c->download_credit = TCP_WND + 100;
    struct pbuf buf = {bytes, 1023, 1023, NULL};
    assert(rx_push_pbuf(c, &buf) && send_rx_chunk(c, 1023));
    assert(credited == 100 && withheld(c) == 923 && !c->ring);
    tcp_bridge_consumed(0, 1000);
    assert(credited == 1023 && !withheld(c));
    tcp_bridge_consumed(0, PW_DOWNLOAD_WINDOW);
    assert(c->want_close && c->close_reason == PW_TCP_CLOSE_PROTOCOL);
    slot_reset(c);
    credited = 0;
}

int main(void) {
    tcp_slot_t slots[32] = {0};
    slots[0].pcb = (void *)slots;
    slots[0].download_credit = PW_DOWNLOAD_WINDOW;
    static uint8_t full[PW_TCP_RX_BUF_SIZE];
    for (unsigned i = 0; i < sizeof full; ++i) full[i] = (uint8_t)(i * 13u + 7u);
    for (unsigned i = 0; i < PW_TCP_RX_RINGS; ++i) s_free_rings[s_free_count++] = s_rx_buf[i];

    test_flow();

    // A full ring wraps within itself and is returned only after its last byte drains.
    struct pbuf all = {full, sizeof full, sizeof full, NULL};
    assert(rx_push_pbuf(&slots[0], &all));
    assert(slots[0].ring && slots[0].rx_len == PW_TCP_RX_BUF_SIZE);
    assert(s_free_count == PW_TCP_RX_RINGS - 1);
    assert(!rx_push_pbuf(&slots[0], &all));
    assert(slots[0].rx_len == PW_TCP_RX_BUF_SIZE && s_free_count == PW_TCP_RX_RINGS - 1);
    unsigned sent = 0;
    while (slots[0].rx_len) {
        unsigned chunk = slots[0].rx_len > 1023 ? 1023 : slots[0].rx_len;
        uint16_t before = slots[0].rx_len;
        assert(send_rx_chunk(&slots[0], chunk));
        assert(slots[0].rx_len == before - chunk && credited == sent + chunk);
        for (unsigned j = 0; j < chunk; ++j) assert(frame[1 + j] == full[sent + j]);
        sent += chunk;
        if (sent < PW_TCP_RX_BUF_SIZE) assert(slots[0].ring && s_free_count == PW_TCP_RX_RINGS - 1);
    }
    assert(sent == PW_TCP_RX_BUF_SIZE && !slots[0].ring && slots[0].rx_head == 0);
    assert(s_free_count == PW_TCP_RX_RINGS);

    // Refill the wrapped prefix, then append a second pbuf across the wrap.
    static uint8_t tail[PW_TCP_RX_BUF_SIZE];
    for (unsigned i = 0; i < sizeof tail; ++i) tail[i] = (uint8_t)(i * 7u + 3u);
    slots[0].download_credit = PW_DOWNLOAD_WINDOW;
    unsigned credited_before = credited;
    struct pbuf prefix = {full, 4096, 4096, NULL};
    assert(rx_push_pbuf(&slots[0], &prefix));
    assert(send_rx_chunk(&slots[0], 1000) && send_rx_chunk(&slots[0], 1000));
    assert(send_rx_chunk(&slots[0], 1000) && send_rx_chunk(&slots[0], 500));
    unsigned used = 4096 - 3500;
    memset(tail, 0, used);
    memcpy(tail, full + 3500, used);
    unsigned more = sizeof tail - used;
    struct pbuf append = {tail + used, more, more, NULL};
    assert(rx_push_pbuf(&slots[0], &append));
    assert(slots[0].rx_len == PW_TCP_RX_BUF_SIZE && slots[0].rx_head == 3500);
    sent = 0;
    while (slots[0].rx_len) {
        unsigned chunk = slots[0].rx_len > 1023 ? 1023 : slots[0].rx_len;
        assert(send_rx_chunk(&slots[0], chunk));
        for (unsigned j = 0; j < chunk; ++j) assert(frame[1 + j] == tail[sent + j]);
        sent += chunk;
    }
    assert(sent == PW_TCP_RX_BUF_SIZE && credited == credited_before + 3500u + PW_TCP_RX_BUF_SIZE);
    assert(!slots[0].ring && s_free_count == PW_TCP_RX_RINGS);

    // An exhausted pool rejects a new ring without consuming the pushed bytes.
    struct pbuf one = {full, 1, 1, NULL};
    for (unsigned i = 0; i < PW_TCP_RX_RINGS; ++i) assert(rx_push_pbuf(&slots[i], &one));
    assert(s_free_count == 0);
    tcp_slot_t retry = {0};
    assert(!rx_push_pbuf(&retry, &one) && !retry.ring && !retry.rx_len);
    for (unsigned i = 0; i < PW_TCP_RX_RINGS; ++i) release_ring(&slots[i]);
    assert(s_free_count == PW_TCP_RX_RINGS);

    unsigned seq[32] = {0}, retries = 0, wraps = 0;
    uint8_t bytes[4096];
    for (unsigned n = 0; n < 100000; ++n) {
        unsigned id = rand() % (n < 50000 ? 3 : 32);
        tcp_slot_t *c = &slots[id];
        if (rand() % 257 == 0) release_ring(c);
        else if (!c->rx_len || rand() % 4 == 0) {
            unsigned len = 1 + rand() % sizeof bytes, cut = len / 2;
            struct pbuf b = {bytes + cut, len-cut, len-cut, NULL}, a = {bytes, cut, len, &b};
            for (unsigned j = 0; j < len; ++j) bytes[j] = seq[id] + c->rx_len + j + id;
            unsigned before = s_free_count, used = c->rx_len;
            if (!rx_push_pbuf(c, &a)) {
                assert(before == s_free_count && used == c->rx_len);
                ++retries;
            } else assert(c->rx_len == used + len);
        } else {
            unsigned count = c->rx_len > 1023 ? 1023 : c->rx_len;
            if (c->rx_head + count >= PW_RX_PART_SIZE) ++wraps;
            c->download_credit = PW_DOWNLOAD_WINDOW;
            assert(send_rx_chunk(c, count));
            for (unsigned j = 0; j < count; ++j) assert(frame[1+j] == (uint8_t)(seq[id]++ + id));
        }
    }
    for (unsigned i = 0; i < 32; ++i) release_ring(&slots[i]);
    assert(retries && wraps && s_free_count == PW_TCP_RX_RINGS);
    for (unsigned i = 0; i < s_free_count; ++i)
        for (unsigned j = 0; j < i; ++j) assert(s_free_rings[i] != s_free_rings[j]);
}
"@
$exe = "$Build/rx_pool.exe"
$test | Set-Content "$Build/rx_pool_test.c" -Encoding utf8
$test | gcc -O2 -I $src -x c - -o $exe
if ($LASTEXITCODE) { throw 'Receive pool test compilation failed.' }
& $exe
if ($LASTEXITCODE) { throw 'Receive pool test failed.' }
'Receive pool checks passed'
