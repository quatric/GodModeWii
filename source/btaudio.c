/*
 * A2DP source on top of libbte, the Bluetooth stack WPAD already runs, so Wii Remotes keep working.
 *
 * - libogc2's AUDIO_InitDMA is wrapped: every buffer ASND hands to the speakers is copied into a ring.
 * - A thread encodes the ring as SBC and sends it as AVDTP media packets.
 * - HCI events the stack ignores (inquiry results, names, authentication) are read by wrapping
 *   hci_event_handler.
 *
 * The connection uses basic-rate packets only: with EDR, large writes stall and jam the Wii's Bluetooth chip.
 * libbte runs in interrupt context, so every call into it from a thread is made with interrupts off.
 */
#include <gccore.h>
#include <ogc/irq.h>
#include <ogc/lwp_watchdog.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wiiuse/wpad.h>

#include "btaudio.h"
#include "sbc/sbc.h"

#define KEY_FILE "sd:/gmw-btaudio.dat"
#define KEY_MAGIC 0x42544131u /* "BTA1" */
#define MAX_FOUND 16
#define RING 16384 /* stereo frames, a power of two */
#define SBC_FRAMES 4 /* per media packet: one packet stays within one 339-byte ACL buffer */
#define SAMPLES_PER_FRAME 128
#define MAX_UNSENT 4 /* of the chip's 10 buffers; the rest stay free for Wii Remotes */

/* ---- libbte (lwbt), from libogc2 ---- */
struct bd_addr { u8 addr[6]; };
struct pbuf {
    struct pbuf *next;
    void *payload;
    u16 tot_len, len, flags, ref;
};
#define PBUF_RAW 2
#define PBUF_RAM 1
struct l2cap_pcb;
typedef s8 err_t;

struct pbuf *btpbuf_alloc(int layer, u16 len, int flag);
u8 btpbuf_free(struct pbuf *p);
struct l2cap_pcb *l2cap_new(void);
err_t l2cap_close(struct l2cap_pcb *pcb);
void l2cap_recv(struct l2cap_pcb *pcb, err_t (*recv)(void *, struct l2cap_pcb *, struct pbuf *, err_t));
void l2cap_disconnect_ind(struct l2cap_pcb *pcb, err_t (*ind)(void *, struct l2cap_pcb *, err_t));
err_t l2cap_connect_ind(struct l2cap_pcb *pcb, struct bd_addr *bdaddr, u16 psm,
                        err_t (*ind)(void *, struct l2cap_pcb *, err_t));
err_t l2ca_connect_req(struct l2cap_pcb *pcb, struct bd_addr *bdaddr, u16 psm, u8 role_switch,
                       err_t (*cfm)(void *, struct l2cap_pcb *, u16, u16));
err_t l2ca_datawrite(struct l2cap_pcb *pcb, struct pbuf *p);
err_t hci_vendor_specific_command(u8 ocf, u8 ogf, void *data, u8 len); /* sends any HCI command */
void hci_pin_req(err_t (*cb)(void *, struct bd_addr *));
void hci_link_key_req(err_t (*cb)(void *, struct bd_addr *));
void hci_link_key_not(err_t (*cb)(void *, struct bd_addr *, u8 *));
err_t hci_pin_code_request_reply(struct bd_addr *bdaddr, u8 len, u8 *pin);
err_t hci_pin_code_request_neg_reply(struct bd_addr *bdaddr);
err_t hci_link_key_request_reply(struct bd_addr *bdaddr, u8 *key);
err_t hci_link_key_request_neg_reply(struct bd_addr *bdaddr);

/* ---- state ---- */
typedef struct {
    u32 magic;
    btaudio_dev_t dev;
    u8 key[16];
} saved_t;

enum { CMD_NONE, CMD_SCAN, CMD_CONNECT };

static lwp_t thread = LWP_THREAD_NULL;
static volatile int command, stopping;
static volatile btaudio_state_t state = BTA_IDLE;
static char status[128] = "Not connected";

static saved_t saved;
static struct bd_addr listening;
static int listen_on;
static int saved_loaded;
static btaudio_dev_t target;
static struct bd_addr peer;
static const char *pin = "0000";

static btaudio_dev_t found[MAX_FOUND];
static volatile int nfound;

/* set from the event handler */
static volatile int acl = -1, ev_conn = -1, ev_auth = -1, ev_encrypt = -1, ev_inquiry_done, ev_name;
static volatile int key_new, unsent;

static struct l2cap_pcb *volatile sig_pcb, *volatile media_pcb, *volatile sdp_pcb;
static volatile int cfm_result = -1;
static u8 rsp[256];
static volatile int rsp_len, suspended, closed_by_peer;

static s16 ring[RING * 2];
static volatile u32 ring_in, ring_out;
static volatile int streaming, tv_muted = 1; /* sound goes to the speaker, not the TV */

static void set_status(const char *fmt, const char *arg) {
    u32 level = IRQ_Disable();
    snprintf(status, sizeof(status), fmt, arg);
    IRQ_Restore(level);
}

static void hci(u16 opcode, const void *params, u8 len) {
    static u8 none[1];
    u32 level = IRQ_Disable();
    hci_vendor_specific_command(opcode & 0x3ff, opcode >> 10, len ? (void *)params : none, len);
    IRQ_Restore(level);
}

/* ---- HCI events ---- */
void __real_hci_event_handler(struct pbuf *p);

static void add_found(const u8 *addr, u8 psrm, const u8 *cls, const u8 *clock) {
    for (int i = 0; i < nfound; i++)
        if (!memcmp(found[i].addr, addr, 6))
            return;
    if (nfound >= MAX_FOUND)
        return;
    btaudio_dev_t *d = &found[nfound];
    memset(d, 0, sizeof(*d));
    memcpy(d->addr, addr, 6);
    d->psrm = psrm;
    d->cls = cls[0] | cls[1] << 8 | cls[2] << 16;
    d->clock = clock[0] | clock[1] << 8;
    nfound++;
}

static void watch_event(const u8 *e, int n) {
    if (n < 2)
        return;
    int code = e[0];
    const u8 *p = e + 2;
    n -= 2;
    switch (code) {
    case 0x01: ev_inquiry_done = 1; break;
    case 0x02: /* inquiry result: the chip reports one device at a time */
        if (n >= 15 && p[0])
            add_found(p + 1, p[7], p + 10, p + 13);
        break;
    case 0x22: /* the same with signal strength: the stack turns this mode on, one reserved byte less */
        if (n >= 15 && p[0])
            add_found(p + 1, p[7], p + 9, p + 12);
        break;
    case 0x03: /* connection complete */
        if (n >= 11 && !memcmp(p + 3, peer.addr, 6)) {
            ev_conn = p[0];
            if (!p[0])
                acl = (p[1] | p[2] << 8) & 0xfff;
        }
        break;
    case 0x05: /* disconnection complete */
        if (n >= 4 && !p[0] && ((p[1] | p[2] << 8) & 0xfff) == acl)
            acl = -1;
        break;
    case 0x06:
        if (n >= 3 && ((p[1] | p[2] << 8) & 0xfff) == acl)
            ev_auth = p[0];
        break;
    case 0x07: /* remote name */
        if (n >= 7 && !p[0])
            for (int i = 0; i < nfound; i++)
                if (!memcmp(found[i].addr, p + 1, 6)) {
                    int len = n - 7 < 47 ? n - 7 : 47;
                    memcpy(found[i].name, p + 7, len);
                    found[i].name[len] = 0;
                }
        ev_name = 1;
        break;
    case 0x08:
        if (n >= 4 && ((p[1] | p[2] << 8) & 0xfff) == acl)
            ev_encrypt = p[0];
        break;
    case 0x13: /* packets sent over the air */
        for (int i = 0; n >= 5 && i < p[0] && 1 + i * 4 + 4 <= n; i++)
            if (((p[1 + i * 4] | p[2 + i * 4] << 8) & 0xfff) == acl) {
                int left = unsent - (p[3 + i * 4] | p[4 + i * 4] << 8);
                unsent = left > 0 ? left : 0;
            }
        break;
    }
}

void __wrap_hci_event_handler(struct pbuf *p) {
    if (thread != LWP_THREAD_NULL && p && p->payload)
        watch_event(p->payload, p->len);
    __real_hci_event_handler(p);
}

/* ---- pairing ---- */
static err_t on_pin(void *arg, struct bd_addr *a) {
    if (memcmp(a->addr, peer.addr, 6))
        return hci_pin_code_request_neg_reply(a);
    return hci_pin_code_request_reply(a, strlen(pin), (u8 *)pin);
}

static err_t on_key_request(void *arg, struct bd_addr *a) {
    if (saved.magic == KEY_MAGIC && !memcmp(a->addr, saved.dev.addr, 6))
        return hci_link_key_request_reply(a, saved.key);
    return hci_link_key_request_neg_reply(a);
}

static err_t on_key(void *arg, struct bd_addr *a, u8 *key) {
    if (!memcmp(a->addr, peer.addr, 6)) {
        memcpy(saved.key, key, 16);
        memcpy(saved.dev.addr, a->addr, 6);
        saved.magic = KEY_MAGIC;
        key_new = 1;
    }
    return 0;
}

static void load_saved(void) {
    if (saved_loaded)
        return;
    saved_loaded = 1;
    FILE *f = fopen(KEY_FILE, "rb");
    if (!f)
        return;
    saved_t s;
    if (fread(&s, sizeof(s), 1, f) == 1 && s.magic == KEY_MAGIC) {
        s.dev.name[sizeof(s.dev.name) - 1] = 0;
        saved = s;
    }
    fclose(f);
}

static void store_saved(void) {
    FILE *f = fopen(KEY_FILE, "wb");
    if (!f)
        return;
    fwrite(&saved, sizeof(saved), 1, f);
    fclose(f);
}

/* ---- channels ---- */
static int send_on(struct l2cap_pcb *volatile *pcb, const void *data, int n) {
    int ok = 0;
    u32 level = IRQ_Disable();
    if (*pcb && acl >= 0) {
        struct pbuf *p = btpbuf_alloc(PBUF_RAW, n, PBUF_RAM);
        if (p) {
            memcpy(p->payload, data, n);
            ok = l2ca_datawrite(*pcb, p) == 0;
            btpbuf_free(p);
        }
    }
    IRQ_Restore(level);
    return ok;
}

static err_t on_gone(void *arg, struct l2cap_pcb *pcb, err_t err) {
    l2cap_close(pcb);
    if (pcb == sig_pcb)
        sig_pcb = NULL;
    if (pcb == media_pcb)
        media_pcb = NULL;
    if (pcb == sdp_pcb)
        sdp_pcb = NULL;
    return 0;
}

/* The headset may ask what we are. Answer with one record: an A2DP audio source. */
static void sdp_answer(const u8 *d, int n) {
    static const u8 record[] = {0x35, 0x2a, 0x09, 0x00, 0x01, 0x35, 0x03, 0x19, 0x11, 0x0a, /* AudioSource */
                                0x09, 0x00, 0x04, 0x35, 0x10, 0x35, 0x06, 0x19, 0x01, 0x00, 0x09, 0x00,
                                0x19, 0x35, 0x06, 0x19, 0x00, 0x19, 0x09, 0x01, 0x02, /* L2CAP, AVDTP 1.2 */
                                0x09, 0x00, 0x09, 0x35, 0x08, 0x35, 0x06, 0x19, 0x11, 0x0d, 0x09, 0x01, 0x02};
    u8 b[80];
    int len;
    if (n < 5)
        return;
    b[0] = d[0] + 1;
    b[1] = d[1];
    b[2] = d[2];
    if (d[0] == 0x02) { /* which records: one, handle 0x00010000 */
        static const u8 one[] = {0, 1, 0, 1, 0, 1, 0, 0, 0};
        memcpy(b + 5, one, len = sizeof(one));
    } else if (d[0] == 0x04 || d[0] == 0x06) {
        int wrap = d[0] == 0x06 ? 2 : 0; /* a list of records, or just the one */
        b[5] = 0;
        b[6] = sizeof(record) + wrap;
        if (wrap) {
            b[7] = 0x35;
            b[8] = sizeof(record);
        }
        memcpy(b + 7 + wrap, record, sizeof(record));
        b[7 + wrap + sizeof(record)] = 0;
        len = 2 + wrap + sizeof(record) + 1;
    } else {
        return;
    }
    b[3] = 0;
    b[4] = len;
    send_on(&sdp_pcb, b, len + 5);
}

static err_t on_data(void *arg, struct l2cap_pcb *pcb, struct pbuf *p, err_t err) {
    u8 d[256];
    int n = 0;
    for (struct pbuf *q = p; q && n < (int)sizeof(d); q = q->next) {
        int k = q->len < sizeof(d) - n ? q->len : (int)sizeof(d) - n;
        memcpy(d + n, q->payload, k);
        n += k;
    }
    if (p)
        btpbuf_free(p);
    if (pcb == sdp_pcb) {
        sdp_answer(d, n);
    } else if (pcb == sig_pcb && n >= 2) {
        int type = d[0] & 3, signal = d[1] & 0x3f;
        if (type == 0 && (signal == 7 || signal == 9 || signal == 8 || signal == 10)) {
            u8 ok[2] = {(d[0] & 0xf0) | 2, d[1]}; /* accept start, suspend, close and abort */
            if (signal == 7 || signal == 9)
                suspended = signal == 9;
            else
                closed_by_peer = 1;
            send_on(&sig_pcb, ok, 2);
        } else if (type == 0) {
            u8 no[2] = {(d[0] & 0xf0) | 1, d[1]}; /* general reject */
            send_on(&sig_pcb, no, 2);
        } else {
            memcpy(rsp, d, n);
            rsp_len = n;
        }
    }
    return 0;
}

static err_t on_sdp_channel(void *arg, struct l2cap_pcb *pcb, err_t err) {
    sdp_pcb = pcb;
    l2cap_recv(pcb, on_data);
    l2cap_disconnect_ind(pcb, on_gone);
    return 0;
}

static err_t on_connected(void *arg, struct l2cap_pcb *pcb, u16 result, u16 st) {
    if (!result) {
        l2cap_recv(pcb, on_data);
        l2cap_disconnect_ind(pcb, on_gone);
    }
    cfm_result = result;
    return 0;
}

/* ---- waiting ---- */
static bool wait_flag(volatile int *flag, int until_not, int ms) {
    for (int t = 0; t < ms; t += 10) {
        if (*flag != until_not)
            return true;
        if (stopping)
            return false;
        usleep(10000);
    }
    return *flag != until_not;
}

static struct l2cap_pcb *open_channel(void) {
    u32 level = IRQ_Disable();
    struct l2cap_pcb *pcb = l2cap_new();
    cfm_result = -1;
    int sent = pcb && acl >= 0 && l2ca_connect_req(pcb, &peer, 0x19, 0, on_connected) == 0;
    IRQ_Restore(level);
    if (!sent || !wait_flag(&cfm_result, -1, 10000) || cfm_result) {
        level = IRQ_Disable();
        if (pcb && acl >= 0)
            l2cap_close(pcb);
        IRQ_Restore(level);
        return NULL;
    }
    return pcb;
}

static bool avdtp(int signal, const u8 *args, int n) {
    static int label;
    u8 b[32];
    b[0] = (++label & 15) << 4;
    b[1] = signal;
    memcpy(b + 2, args, n);
    rsp_len = 0;
    if (!send_on(&sig_pcb, b, n + 2))
        return false;
    return wait_flag(&rsp_len, 0, 5000) && (rsp[0] & 3) == 2;
}

/* Finds an audio sink that takes SBC at 48 kHz joint stereo and configures it. Returns its id, or 0. */
static int configure_sink(int *bitpool) {
    static const u8 none[1];
    u8 seps[32];
    if (!avdtp(0x01, none, 0))
        return 0;
    int n = rsp_len - 2 < (int)sizeof(seps) ? rsp_len - 2 : (int)sizeof(seps);
    memcpy(seps, rsp + 2, n);
    for (int i = 0; i + 1 < n; i += 2) {
        int seid = seps[i] >> 2;
        if ((seps[i] & 2) || !(seps[i + 1] & 8) || (seps[i + 1] >> 4) != 0) /* busy, not a sink, not audio */
            continue;
        u8 get[1] = {seid << 2};
        if (!avdtp(0x02, get, 1))
            continue;
        /* capabilities: category, length, data...; media codec is category 7, SBC is codec 0 */
        for (int j = 2; j + 1 < rsp_len; j += 2 + rsp[j + 1]) {
            const u8 *c = rsp + j;
            if (c[0] != 7 || c[1] < 6 || j + 8 > rsp_len || c[3] != 0)
                continue;
            if (!(c[4] & 0x10) || !(c[4] & 0x01) || !(c[5] & 0x10) || !(c[5] & 0x04) || !(c[5] & 0x01))
                continue;
            *bitpool = c[7] < 33 ? c[7] : 33;
            u8 set[] = {seid << 2, 1 << 2, 1, 0, 7, 6, 0x00, 0x00, 0x11, 0x15, c[6], *bitpool};
            if (avdtp(0x03, set, sizeof(set)))
                return seid;
        }
    }
    return 0;
}

/* ---- the sound ASND plays ---- */
void __real_AUDIO_InitDMA(u32 start, u32 len);

void __wrap_AUDIO_InitDMA(u32 start, u32 len) {
    if (streaming && start && len) {
        static u32 phase;
        s16 *s = (s16 *)start;
        int frames = len / 4;
        u32 step = AUDIO_GetDSPSampleRate() == AI_SAMPLERATE_48KHZ ? 0x10000 : (32000u << 16) / 48000;
        DCInvalidateRange(s, len);
        u32 in = ring_in;
        for (; (phase >> 16) < (u32)frames; phase += step) {
            const s16 *f = s + (phase >> 16) * 2;
            ring[(in & (RING - 1)) * 2] = f[1]; /* the speakers' buffer is right, left */
            ring[(in & (RING - 1)) * 2 + 1] = f[0];
            in++;
        }
        phase -= (u32)frames << 16;
        ring_in = in;
        if (tv_muted) {
            memset(s, 0, len);
            DCFlushRange(s, len);
        }
    }
    __real_AUDIO_InitDMA(start, len);
}

/* Sends the ring until the link drops or someone asks for something else. */
static void stream(int bitpool) {
    sbc_t sbc;
    if (sbc_init(&sbc, 0))
        return;
    sbc.frequency = SBC_FREQ_48000;
    sbc.mode = SBC_MODE_JOINT_STEREO;
    sbc.subbands = SBC_SB_8;
    sbc.blocks = SBC_BLK_16;
    sbc.allocation = SBC_AM_LOUDNESS;
    sbc.bitpool = bitpool;
    sbc.endian = SBC_BE;

    static s16 pcm[SAMPLES_PER_FRAME * 2];
    static u8 pkt[13 + SBC_FRAMES * 128];
    u16 seq = 0;
    u32 stamp = 0;
    u64 last_sent = gettime();
    unsent = 0;
    ring_in = ring_out = 0;
    streaming = 1;
    while (!stopping && command == CMD_NONE && acl >= 0 && media_pcb && !closed_by_peer) {
        u32 have = ring_in - ring_out;
        if (suspended || have > RING / 2) { /* paused, or too far behind: skip to now */
            ring_out = ring_in - (suspended ? 0 : SBC_FRAMES * SAMPLES_PER_FRAME * 2);
            have = ring_in - ring_out;
        }
        if (unsent >= MAX_UNSENT && diff_msec(last_sent, gettime()) > 2000)
            break; /* the chip stopped taking data */
        if (suspended || have < SBC_FRAMES * SAMPLES_PER_FRAME || unsent >= MAX_UNSENT) {
            usleep(3000);
            continue;
        }
        int at = 13;
        for (int f = 0; f < SBC_FRAMES; f++) {
            u32 out = ring_out;
            for (int i = 0; i < SAMPLES_PER_FRAME; i++, out++) {
                pcm[i * 2] = ring[(out & (RING - 1)) * 2];
                pcm[i * 2 + 1] = ring[(out & (RING - 1)) * 2 + 1];
            }
            ring_out = out;
            ssize_t written = 0;
            if (sbc_encode(&sbc, pcm, sizeof(pcm), pkt + at, sizeof(pkt) - at, &written) > 0)
                at += written;
        }
        pkt[0] = 0x80; /* RTP */
        pkt[1] = 0x60;
        pkt[2] = seq >> 8;
        pkt[3] = seq++;
        pkt[4] = stamp >> 24;
        pkt[5] = stamp >> 16;
        pkt[6] = stamp >> 8;
        pkt[7] = stamp;
        memset(pkt + 8, 0, 4);
        pkt[11] = 1;
        pkt[12] = SBC_FRAMES;
        stamp += SBC_FRAMES * SAMPLES_PER_FRAME;
        u32 level = IRQ_Disable();
        unsent++;
        IRQ_Restore(level);
        last_sent = gettime();
        if (!send_on(&media_pcb, pkt, at))
            break;
    }
    streaming = 0;
    sbc_finish(&sbc);
}

static void hang_up(void) {
    if (acl < 0)
        return;
    u8 d[3] = {acl & 0xff, acl >> 8, 0x13};
    hci(0x0406, d, 3);
    for (int t = 0; t < 200 && acl >= 0; t++)
        usleep(10000);
}

static void connect_and_play(void) {
    const char *name = target.name[0] ? target.name : "the speaker";
    state = BTA_CONNECTING;
    set_status("Connecting to %s...", name);
    memcpy(peer.addr, target.addr, 6);
    load_saved();
    bool had_key = saved.magic == KEY_MAGIC && !memcmp(saved.dev.addr, peer.addr, 6);
    key_new = 0;
    pin = "0000";
    suspended = closed_by_peer = 0;

    u32 level = IRQ_Disable();
    hci_pin_req(on_pin);
    hci_link_key_req(on_key_request);
    hci_link_key_not(on_key);
    if (!listen_on || memcmp(listening.addr, peer.addr, 6)) {
        struct l2cap_pcb *l = l2cap_new();
        if (l && l2cap_connect_ind(l, &peer, 0x0001, on_sdp_channel) == 0) {
            listening = peer;
            listen_on = 1;
        }
    }
    IRQ_Restore(level);

    /* paging: basic-rate packets only, role switch allowed */
    u8 c[13] = {0};
    memcpy(c, peer.addr, 6);
    c[6] = 0x1e;
    c[7] = 0xff;
    c[8] = target.psrm ? target.psrm : 1;
    c[10] = target.clock & 0xff;
    c[11] = (target.clock >> 8) | (target.clock ? 0x80 : 0);
    c[12] = 1;
    ev_conn = -1;
    acl = -1;
    hci(0x0405, c, 13);
    if (!wait_flag(&ev_conn, -1, 20000) || ev_conn || acl < 0) {
        char why[128];
        snprintf(why, sizeof(why), "%s did not answer (%d). Is it on and in range?", name, ev_conn);
        set_status("%s", why);
        return;
    }
    u8 h[3] = {acl & 0xff, acl >> 8, 1};
    ev_auth = -1;
    hci(0x0411, h, 2); /* authentication */
    if (!wait_flag(&ev_auth, -1, 30000) || ev_auth) {
        if (had_key)
            memset(&saved, 0, sizeof(saved)), remove(KEY_FILE);
        char why[112];
        snprintf(why, sizeof(why), "Pairing with %.40s failed (%d). Use pairing mode and retry.", name, ev_auth);
        set_status("%s", why);
        hang_up();
        return;
    }
    ev_encrypt = -1;
    hci(0x0413, h, 3);
    wait_flag(&ev_encrypt, -1, 10000);
    if (key_new || had_key) {
        saved.dev = target;
        store_saved();
    }

    set_status("Setting up sound on %s...", name);
    int bitpool = 0, seid = 0;
    sig_pcb = open_channel();
    if (sig_pcb)
        seid = configure_sink(&bitpool);
    u8 id[1] = {seid << 2};
    if (seid && avdtp(0x06, id, 1) && (media_pcb = open_channel()) && avdtp(0x07, id, 1)) {
        state = BTA_PLAYING;
        set_status("Playing through %s", name);
        stream(bitpool);
        set_status(acl < 0 || closed_by_peer ? "%s disconnected" : "Disconnected from %s", name);
    } else {
        set_status("%s is not a speaker this can play to", name);
    }
    hang_up();
    level = IRQ_Disable();
    sig_pcb = media_pcb = sdp_pcb = NULL;
    IRQ_Restore(level);
}

static void scan(void) {
    state = BTA_SCANNING;
    set_status("%s", "Searching. Put the speaker in pairing mode.");
    nfound = 0;
    ev_inquiry_done = 0;
    u8 q[5] = {0x33, 0x8b, 0x9e, 8, 0}; /* general inquiry, about 10 s */
    hci(0x0401, q, 5);
    wait_flag(&ev_inquiry_done, 0, 15000);
    for (int i = 0; i < nfound && !stopping; i++) {
        u8 r[10] = {0};
        memcpy(r, found[i].addr, 6);
        r[6] = found[i].psrm;
        r[8] = found[i].clock & 0xff;
        r[9] = (found[i].clock >> 8) | 0x80;
        ev_name = 0;
        hci(0x0419, r, 10);
        wait_flag(&ev_name, 0, 6000);
    }
    set_status("%s", nfound ? "Pick your speaker" : "Nothing found");
}

static void *worker(void *arg) {
    while (!stopping) {
        int c = command;
        if (c == CMD_NONE) {
            usleep(20000);
            continue;
        }
        command = CMD_NONE;
        if (c == CMD_SCAN)
            scan();
        else
            connect_and_play();
        state = BTA_IDLE;
    }
    return NULL;
}

static bool start(int c) {
    if (WPAD_GetStatus() != WPAD_STATE_ENABLED) {
        set_status("%s", "Bluetooth is not ready");
        return false;
    }
    if (thread == LWP_THREAD_NULL) {
        stopping = 0;
        if (LWP_CreateThread(&thread, worker, NULL, NULL, 32 * 1024, 80) < 0) {
            thread = LWP_THREAD_NULL;
            return false;
        }
    }
    command = c;
    state = c == CMD_SCAN ? BTA_SCANNING : BTA_CONNECTING;
    return true;
}

bool btaudio_scan(void) { return start(CMD_SCAN); }

bool btaudio_connect(const btaudio_dev_t *dev) {
    target = *dev;
    return start(CMD_CONNECT);
}

static void stop_thread(void) {
    if (thread == LWP_THREAD_NULL)
        return;
    stopping = 1;
    streaming = 0;
    LWP_JoinThread(thread, NULL);
    hang_up();
    thread = LWP_THREAD_NULL;
    state = BTA_IDLE;
}

void btaudio_disconnect(void) {
    stop_thread();
    set_status("%s", "Not connected");
}

/* WPAD takes the Bluetooth stack down on exit and on an IOS reload: leave first. */
s32 __real_WPAD_Shutdown(void);

s32 __wrap_WPAD_Shutdown(void) {
    btaudio_disconnect();
    listen_on = 0; /* the stack forgets its channels */
    return __real_WPAD_Shutdown();
}

btaudio_state_t btaudio_state(void) { return state; }
const char *btaudio_status(void) { return status; }

int btaudio_results(btaudio_dev_t *out, int max) {
    int n = nfound < max ? nfound : max;
    memcpy(out, found, n * sizeof(*out));
    return n;
}

bool btaudio_saved(btaudio_dev_t *out) {
    load_saved();
    if (saved.magic != KEY_MAGIC)
        return false;
    *out = saved.dev;
    return true;
}

void btaudio_forget(void) {
    btaudio_disconnect();
    memset(&saved, 0, sizeof(saved));
    remove(KEY_FILE);
}

bool btaudio_tv_muted(void) { return tv_muted; }
void btaudio_mute_tv(bool mute) { tv_muted = mute; }
