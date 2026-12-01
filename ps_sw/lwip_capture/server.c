/* Replaces echo.c in a separate copy of the Vitis 2023.1 raw echo application. */
#include <stdint.h>
#include <string.h>
#include "capture.h"
#include "platform_config.h"
#include "xparameters.h"
#include "xtime_l.h"
#include "xil_printf.h"
#include "lwip/tcp.h"

#if !defined(XPAR_XEMACPS_0_BASEADDR) || !defined(PLATFORM_EMAC_BASEADDR)
#error "Generate the echo platform for PS GEM0 from the Aragatz XSA"
#endif
#if PLATFORM_EMAC_BASEADDR != XPAR_XEMACPS_0_BASEADDR
#error "The echo platform must select the GEM0 from xparameters.h"
#endif

enum { PORT = 5001, VERSION = 1, CONTROL = 16, HEADER = 64 };
enum { NEW = 1, READ = 2, PASS = 3, FAIL = 4,
       RELEASED = 0x8001, RETAINED = 0x8002, ERROR_REPLY = 0x80ff };
enum { BAD_COMMAND = 1, OCCUPIED, NO_CAPTURE, HARDWARE_FAULT };
enum phase { REQUEST, WAIT_CAPTURE, SEND_DATA, RESULT, REPLY };

static struct {
    struct tcp_pcb *pcb;
    enum phase phase;
    uint8_t input[CONTROL], output[HEADER];
    unsigned received;
    uint32_t queued, acked;
    unsigned verdict;
    XTime active, tx_begin, tx_end;
} peer;

static void put32(uint8_t *p, uint32_t n)
{
    p[0] = (uint8_t)(n >> 24);
    p[1] = (uint8_t)(n >> 16);
    p[2] = (uint8_t)(n >> 8);
    p[3] = (uint8_t)n;
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void prefix(const char *magic, unsigned field)
{
    memcpy(peer.output, magic, 4);
    put32(peer.output + 4, (uint32_t)VERSION << 16 | field);
}

static void reply(unsigned code, uint32_t id, uint32_t value)
{
    peer.phase = REPLY;
    peer.queued = peer.acked = 0;
    prefix("ARGC", code);
    put32(peer.output + 8, id);
    put32(peer.output + 12, value);
}

static void data_header(void)
{
    const uint32_t fields[] = {
        capture.id, PROFILE_FRAGMENTS, PROFILE_FRAMES, PROFILE_PREV,
        PROFILE_FIRST, PROFILE_PERIOD, PROFILE_WORD, PROFILE_PREAMBLE,
        PROFILE_FRAME_BYTES, capture.bytes, capture.status, capture.crc,
        capture.timestamp_hi, capture.timestamp_lo
    };
    prefix("ARGD", HEADER);
    for (unsigned i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i)
        put32(peer.output + 8 + 4 * i, fields[i]);
    XTime_GetTime(&peer.tx_begin);
    peer.phase = SEND_DATA;
}

static int command(void)
{
    const uint8_t *p = peer.input;
    unsigned op = (unsigned)p[6] << 8 | p[7];
    uint32_t id = get32(p + 8), value = get32(p + 12);
    if (memcmp(p, "ARGC", 4) || p[4] != 0 || p[5] != VERSION)
        return 0;
    if (peer.phase == RESULT && !peer.verdict && id == capture.id &&
        ((op == PASS && value == capture.crc) || (op == FAIL && !value))) {
        peer.verdict = op;
        return 1;
    }
    if (peer.phase != REQUEST)
        return 0;
    if (value || (op != NEW && op != READ) || (op == NEW && id)) {
        reply(ERROR_REPLY, 0, BAD_COMMAND);
    } else if (capture.state == FAULT) {
        reply(ERROR_REPLY, capture.id, HARDWARE_FAULT);
    } else if (op == NEW && capture.state != AVAILABLE) {
        reply(ERROR_REPLY, capture.id, OCCUPIED);
    } else if (op == READ && (capture.state == AVAILABLE || (id && id != capture.id))) {
        reply(ERROR_REPLY, 0, NO_CAPTURE);
    } else {
        if (op == NEW)
            capture_start();
        peer.phase = WAIT_CAPTURE;
    }
    return 1;
}

static void lost(void *arg, err_t err)
{
    (void)arg;
    (void)err;
    peer.pcb = NULL; /* The capture lifetime is independent of the PCB. */
}

static err_t abort_peer(struct tcp_pcb *pcb)
{
    tcp_abort(pcb);
    peer.pcb = NULL;
    return ERR_ABRT;
}

static err_t receive(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    (void)arg;
    if (!p) {
        if (peer.phase == REPLY || (peer.phase == RESULT && peer.verdict))
            return ERR_OK; /* Peer closed its write half after its last command. */
        return abort_peer(pcb);
    }
    u16_t bytes = p->tot_len;
    int fits = err == ERR_OK && bytes <= CONTROL - peer.received;
    if (fits) {
        fits = pbuf_copy_partial(p, peer.input + peer.received, bytes, 0) == bytes;
        tcp_recved(pcb, bytes);
    }
    pbuf_free(p);
    if (!fits)
        return abort_peer(pcb);
    peer.received += bytes;
    XTime_GetTime(&peer.active);
    if (peer.received == CONTROL) {
        peer.received = 0;
        if (!command())
            return abort_peer(pcb);
    }
    return ERR_OK;
}

static err_t sent(void *arg, struct tcp_pcb *pcb, u16_t n)
{
    (void)arg;
    (void)pcb;
    peer.acked += n;
    XTime_GetTime(&peer.active);
    if (peer.phase == RESULT && peer.acked == HEADER + capture.bytes)
        peer.tx_end = peer.active;
    return ERR_OK;
}

static err_t accept_peer(void *arg, struct tcp_pcb *pcb, err_t err)
{
    (void)arg;
    if (!pcb)
        return ERR_MEM;
    if (peer.pcb || err != ERR_OK) {
        tcp_abort(pcb);
        return ERR_ABRT;
    }
    memset(&peer, 0, sizeof(peer));
    peer.pcb = pcb;
    XTime_GetTime(&peer.active);
    tcp_err(pcb, lost);
    tcp_recv(pcb, receive);
    tcp_sent(pcb, sent);
    return ERR_OK;
}

static void close_peer(void)
{
    struct tcp_pcb *pcb = peer.pcb;
    tcp_err(pcb, NULL);
    tcp_recv(pcb, NULL);
    tcp_sent(pcb, NULL);
    if (tcp_close(pcb) != ERR_OK)
        tcp_abort(pcb);
    peer.pcb = NULL;
}

static void send_step(void)
{
    struct tcp_pcb *pcb = peer.pcb;
    uint32_t total = peer.phase == REPLY ? CONTROL : HEADER + capture.bytes;
    /* Bound work between xemacif_input calls. Retain the cursor on ERR_MEM. */
    for (unsigned i = 0; i < 8 && peer.queued < total; ++i) {
        uint32_t pos = peer.queued;
        const uint8_t *data;
        uint32_t n;
        if (peer.phase == REPLY || pos < HEADER) {
            data = peer.output + pos;
            n = (peer.phase == REPLY ? CONTROL : HEADER) - pos;
        } else {
            data = capture_data + (pos - HEADER);
            n = total - pos;
        }
        if (n > tcp_sndbuf(pcb))
            n = tcp_sndbuf(pcb);
        if (n > tcp_mss(pcb))
            n = tcp_mss(pcb);
        if (!n)
            break;
        err_t err = tcp_write(pcb, data, (u16_t)n, TCP_WRITE_FLAG_COPY);
        if (err == ERR_MEM)
            break;
        if (err != ERR_OK) {
            abort_peer(pcb);
            return;
        }
        peer.queued += n;
    }
    if (peer.queued > peer.acked) {
        err_t err = tcp_output(pcb);
        if (err != ERR_OK && err != ERR_MEM && err != ERR_BUF) {
            abort_peer(pcb);
            return;
        }
    }
    if (peer.queued == total && peer.phase == SEND_DATA)
        peer.phase = RESULT;
    else if (peer.acked == total && peer.phase == REPLY)
        close_peer();
}

void print_app_header(void)
{
    xil_printf("Aragatz capture TCP v1, port %d\r\n", PORT);
}

int start_application(void)
{
    struct tcp_pcb *pcb = tcp_new();
    if (pcb != NULL) {
        if (tcp_bind(pcb, IP_ADDR_ANY, PORT) == ERR_OK) {
            struct tcp_pcb *listener = tcp_listen(pcb);
            if (listener != NULL) {
                tcp_accept(listener, accept_peer);
                xil_printf("Listening on TCP %d\r\n", PORT);
                return 0;
            }
        }
        tcp_close(pcb);
    }
    xil_printf("Cannot listen on TCP %d\r\n", PORT);
    return -1;
}

int transfer_data(void)
{
    capture_service();
    if (!peer.pcb)
        return 0;
    XTime now;
    XTime_GetTime(&now);
    if (now - peer.active >= 60ULL * COUNTS_PER_SECOND) {
        abort_peer(peer.pcb);
        return 0;
    }
    if (peer.phase == WAIT_CAPTURE) {
        if (capture.state == FAULT)
            reply(ERROR_REPLY, capture.id, HARDWARE_FAULT);
        else if (capture.state == FROZEN)
            data_header();
    }
    if (peer.phase == RESULT && peer.verdict && peer.acked == peer.queued) {
        /* Stop time was sampled by tcp_sent on the final cumulative TCP ACK. */
        uint32_t usec = (uint32_t)((peer.tx_end - peer.tx_begin) * 1000000ULL / COUNTS_PER_SECOND);
        xil_printf("TCP id=%u payload=%u send_to_ack_us=%u verdict=%u\r\n",
                   (unsigned)capture.id, (unsigned)capture.bytes, (unsigned)usec, peer.verdict);
        if (peer.verdict == PASS) {
            capture_release();
            reply(RELEASED, capture.id, capture.crc);
        } else {
            reply(RETAINED, capture.id, 0);
        }
    }
    if (peer.phase == SEND_DATA || peer.phase == REPLY ||
        (peer.phase == RESULT && peer.queued > peer.acked))
        send_step();
    return 0;
}
