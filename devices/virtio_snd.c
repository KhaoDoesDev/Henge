#include "virtio_snd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CTLQ 0
#define EVENTQ 1
#define TXQ 2
#define RXQ 3

/* request codes */
#define R_JACK_INFO 1
#define R_JACK_REMAP 2
#define R_PCM_INFO 0x0100
#define R_PCM_SET_PARAMS 0x0101
#define R_PCM_PREPARE 0x0102
#define R_PCM_RELEASE 0x0103
#define R_PCM_START 0x0104
#define R_PCM_STOP 0x0105
#define R_CHMAP_INFO 0x0200
/* status codes */
#define S_OK 0x8000
#define S_BAD_MSG 0x8001
#define S_NOT_SUPP 0x8002

#define CHMAP_FL 3
#define CHMAP_FR 4

static int logging(void) {
    static int on = -1;
    if (on < 0) on = getenv("HV_SND_LOG") != NULL;
    return on;
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static unsigned format_bytes(unsigned f) {
    return f == HV_VSND_FMT_S16 ? 2 : 4;
}

static uint32_t readable(const HvVirtqElem *e) {
    uint32_t n = 0;
    for (int i = 0; i < e->nseg; i++)
        if (!e->seg[i].write) n += e->seg[i].len;
    return n;
}

static void put32(uint8_t *p, uint32_t v) {
    memcpy(p, &v, 4);
}

/* ---- control queue ---- */

static uint32_t control(HvVirtioSnd *d, const HvVirtqElem *e) {
    HvVirtio *v = &d->vio;
    uint8_t req[32] = {0}, resp[4 + 32];
    uint32_t got = hv_virtq_read(v, e, 0, req, sizeof req);
    uint32_t code, status = S_OK, rlen = 4;
    memcpy(&code, req, 4);
    memset(resp, 0, sizeof resp);
    uint32_t start, count, size, stream;
    memcpy(&start, req + 4, 4);
    memcpy(&count, req + 8, 4);
    memcpy(&size, req + 12, 4);
    stream = start; /* virtio_snd_pcm_hdr: stream_id at the same place */
    if (got < 4) code = 0;
    switch (code) {
    case R_PCM_INFO:
    case R_CHMAP_INFO:
        if (start > 1 || count != 1 || size == 0 || size > 32) {
            status = S_BAD_MSG;
            break;
        }
        if (code == R_PCM_INFO) {
            uint64_t formats = 1ull << HV_VSND_FMT_S16 | 1ull << HV_VSND_FMT_S32 | 1ull << HV_VSND_FMT_FLOAT;
            uint64_t rates = 1ull << HV_VSND_RATE_44100 | 1ull << HV_VSND_RATE_48000;
            memcpy(resp + 4 + 8, &formats, 8);
            memcpy(resp + 4 + 16, &rates, 8);
            resp[4 + 24] = (uint8_t)start; /* 0 output, 1 input */
            resp[4 + 25] = 1; /* channels min */
            resp[4 + 26] = 2; /* channels max */
        } else {
            resp[4 + 4] = (uint8_t)start; /* 0 output, 1 input */
            resp[4 + 5] = 2;
            resp[4 + 6] = CHMAP_FL;
            resp[4 + 7] = CHMAP_FR;
        }
        rlen = 4 + size;
        break;
    case R_JACK_INFO: /* one line-out jack, always connected */
        if (start != 0 || count != 1 || size == 0 || size > 32) {
            status = S_BAD_MSG;
            break;
        }
        put32(resp + 4 + 8, 0x01014010); /* HDA pin default config: line out, rear, green jack */
        put32(resp + 4 + 12, 0x10);      /* pin capabilities: output */
        resp[4 + 16] = 1;                /* connected */
        rlen = 4 + size;
        break;
    case R_JACK_REMAP:
        break;
    case R_PCM_SET_PARAMS: {
        uint32_t buffer_bytes, period_bytes;
        memcpy(&buffer_bytes, req + 8, 4);
        memcpy(&period_bytes, req + 12, 4);
        unsigned ch = req[20], fmt = req[21], rate = req[22];
        int cap = stream == 1;
        int busy = cap ? d->c_running : d->running;
        if (stream > 1 || ch < 1 || ch > 2 || (fmt != HV_VSND_FMT_S16 && fmt != HV_VSND_FMT_S32 && fmt != HV_VSND_FMT_FLOAT) ||
            (rate != HV_VSND_RATE_44100 && rate != HV_VSND_RATE_48000) || busy) {
            status = S_NOT_SUPP;
            break;
        }
        unsigned rate_hz = rate == HV_VSND_RATE_44100 ? 44100 : 48000;
        unsigned frame = ch * format_bytes(fmt);
        if (cap) {
            d->c_channels = ch;
            d->c_format = fmt;
            d->c_rate = rate;
            d->c_rate_hz = rate_hz;
            d->c_frame_bytes = frame;
            d->c_buffer_bytes = buffer_bytes;
            d->c_period_bytes = period_bytes;
        } else {
            d->channels = ch;
            d->format = fmt;
            d->rate = rate;
            d->rate_hz = rate_hz;
            d->frame_bytes = frame;
            d->buffer_bytes = buffer_bytes;
            d->period_bytes = period_bytes;
        }
        break;
    }
    case R_PCM_PREPARE:
        if (stream == 0) {
            if (!d->frame_bytes) status = S_BAD_MSG;
            else d->prepared = 1;
        } else if (stream == 1) {
            if (!d->c_frame_bytes) status = S_BAD_MSG;
            else d->c_prepared = 1;
        } else status = S_BAD_MSG;
        break;
    case R_PCM_START:
        if (stream == 0) {
            if (!d->prepared) {
                status = S_BAD_MSG;
                break;
            }
            if (!d->running) {
                d->running = 1;
                d->clock_start_ns = now_ns();
                d->clock_start_consumed = atomic_load(&d->consumed);
                if (d->backend.start && d->backend.start(d->backend.opaque, d->channels, d->format, d->rate_hz) != 0)
                    d->backend.start = NULL; /* the host cannot play it: drain by the clock instead */
            }
        } else if (stream == 1) {
            if (!d->c_prepared) {
                status = S_BAD_MSG;
                break;
            }
            if (!d->c_running) {
                d->c_running = 1;
                d->c_clock_start_ns = now_ns();
                d->c_delivered = 0;
                atomic_store(&d->cconsumed, atomic_load(&d->cwritten)); /* drop anything stale */
                /* No mic (or a refused one) is not an error: the stream runs on silence. */
                if (d->backend.capture_start)
                    (void)d->backend.capture_start(d->backend.opaque, d->c_channels, d->c_format, d->c_rate_hz);
            }
        } else status = S_BAD_MSG;
        break;
    case R_PCM_STOP:
        if (stream == 0) {
            if (d->running && d->backend.stop) d->backend.stop(d->backend.opaque);
            d->running = 0;
        } else if (stream == 1) {
            if (d->c_running && d->backend.capture_stop) d->backend.capture_stop(d->backend.opaque);
            d->c_running = 0;
        } else status = S_BAD_MSG;
        break;
    case R_PCM_RELEASE:
        if (stream == 0) {
            if (d->running && d->backend.stop) d->backend.stop(d->backend.opaque);
            d->running = 0;
            d->prepared = 0;
            /* Every buffer still held goes back now (the spec requires it). */
            for (; d->pcopy != d->ptail; d->pcopy++) d->pending_end[d->pcopy % HV_VSND_PENDING] = atomic_load(&d->written);
            atomic_store(&d->consumed, atomic_load(&d->written));
        } else if (stream == 1) {
            if (d->c_running && d->backend.capture_stop) d->backend.capture_stop(d->backend.opaque);
            d->c_running = 0;
            d->c_prepared = 0;
            /* Every buffer still held goes back now, silent (the spec requires it). */
            HvVirtio *v = &d->vio;
            int any = 0;
            while (d->cphead != d->cptail) {
                HvVirtqElem *e = &d->cpending[d->cphead % HV_VSND_PENDING];
                uint32_t total = readable(e);
                uint32_t audio = total > 8 ? total - 8 : 0;
                uint8_t st[8] = {0};
                put32(st, S_OK);
                hv_virtq_write(v, e, 0, st, 8);
                static const uint8_t zeros[512] = {0};
                for (uint32_t off = 0; off < audio;) {
                    uint32_t n = audio - off < sizeof zeros ? audio - off : (uint32_t)sizeof zeros;
                    hv_virtq_write(v, e, 8 + off, zeros, n);
                    off += n;
                }
                hv_virtq_push(v, RXQ, e, 8 + audio);
                d->cphead++;
                any = 1;
            }
            atomic_store(&d->cconsumed, atomic_load(&d->cwritten));
            if (any) hv_virtio_interrupt(v);
        } else status = S_BAD_MSG;
        break;
    default:
        status = S_NOT_SUPP;
        break;
    }
    if (logging())
        fprintf(stderr, "virtio-snd: request %#x [%u %u %u] -> %#x (ch %u fmt %u rate %u buffer %u period %u)\n", code, start, count, size, status,
                d->channels, d->format, d->rate_hz, d->buffer_bytes, d->period_bytes);
    put32(resp, status);
    return hv_virtq_write(v, e, 0, resp, rlen);
}

/* ---- transmit ---- */

/* Copy waiting buffers' audio into the ring while there is room. Their data is
   still in guest memory, so copying can wait. */

static void fill_ring(HvVirtioSnd *d) {
    HvVirtio *v = &d->vio;
    while (d->pcopy != d->ptail) {
        HvVirtqElem *e = &d->pending[d->pcopy % HV_VSND_PENDING];
        uint32_t len = readable(e);
        len = len > 4 ? len - 4 : 0;
        uint64_t w = atomic_load(&d->written);
        if (len > HV_VSND_RING) len = HV_VSND_RING;
        if (w + len - atomic_load(&d->consumed) > HV_VSND_RING) return; /* full: later */
        uint32_t off = 0;
        while (off < len) {
            uint32_t at = (uint32_t)((w + off) % HV_VSND_RING), n = len - off;
            if (n > HV_VSND_RING - at) n = HV_VSND_RING - at;
            hv_virtq_read(v, e, 4 + off, d->ring + at, n);
            off += n;
        }
        atomic_store_explicit(&d->written, w + len, memory_order_release);
        d->pending_end[d->pcopy % HV_VSND_PENDING] = w + len;
        d->pcopy++;
        d->xfers++;
    }
}

static void take_tx(HvVirtioSnd *d) {
    HvVirtio *v = &d->vio;
    if (!(v->status & 4) || !v->q[TXQ].enabled) return;
    while (d->ptail - d->phead < HV_VSND_PENDING) {
        if (hv_virtq_pop(v, TXQ, &d->pending[d->ptail % HV_VSND_PENDING]) <= 0) break;
        d->ptail++;
    }
    fill_ring(d);
}

static void poll_capture(HvVirtioSnd *d); /* below, with the capture ring */

void hv_virtio_snd_poll(HvVirtioSnd *d) {
    if (!d) return;
    HvVirtio *v = &d->vio;
    /* No backend: the stream plays at its rate by the wall clock. */
    if (d->running && !d->backend.start && d->frame_bytes) {
        uint64_t now = now_ns();
        uint64_t target = d->clock_start_consumed +
                          (now - d->clock_start_ns) * d->rate_hz / 1000000000ull * d->frame_bytes;
        uint64_t w = atomic_load(&d->written);
        if (target > w) { /* ran dry: restart the clock from here */
            target = w;
            d->clock_start_ns = now;
            d->clock_start_consumed = w;
        }
        if (target > atomic_load(&d->consumed)) atomic_store(&d->consumed, target);
    }
    take_tx(d);
    uint64_t c = atomic_load_explicit(&d->consumed, memory_order_acquire);
    int any = 0;
    while (d->phead != d->pcopy && d->pending_end[d->phead % HV_VSND_PENDING] <= c) {
        HvVirtqElem *e = &d->pending[d->phead % HV_VSND_PENDING];
        uint8_t st[8] = {0};
        put32(st, S_OK);
        uint64_t queued = atomic_load(&d->written) - c;
        put32(st + 4, (uint32_t)queued); /* latency_bytes */
        hv_virtq_write(v, e, 0, st, 8);
        hv_virtq_push(v, TXQ, e, 8);
        d->phead++;
        any = 1;
    }
    if (any) {
        hv_virtio_interrupt(v);
        take_tx(d); /* room for more */
    }
    poll_capture(d);
}

/* ---- capture ---- */

static void take_rx(HvVirtioSnd *d) {
    HvVirtio *v = &d->vio;
    if (!(v->status & 4) || !v->q[RXQ].enabled) return;
    while (d->cptail - d->cphead < HV_VSND_PENDING) {
        if (hv_virtq_pop(v, RXQ, &d->cpending[d->cptail % HV_VSND_PENDING]) <= 0) break;
        d->cptail++;
    }
}

/* Hand waiting receive buffers their audio, whole buffers only and paced like
   playback: one buffer's worth of stream time has to be due (by the clock, or
   already sitting in the ring) before it goes back. Shortfalls are silence.
   The layout mirrors transmit: the 8 byte header (status, latency_bytes) at
   offset 0, then the PCM after it. */
static void poll_capture(HvVirtioSnd *d) {
    HvVirtio *v = &d->vio;
    if (!d->c_running || !d->c_frame_bytes) return;
    take_rx(d);
    uint64_t now = now_ns();
    uint64_t due_total = (now - d->c_clock_start_ns) * d->c_rate_hz / 1000000000ull * d->c_frame_bytes;
    int any = 0;
    while (d->cphead != d->cptail) {
        HvVirtqElem *e = &d->cpending[d->cphead % HV_VSND_PENDING];
        uint32_t total = readable(e);
        uint32_t audio = total > 8 ? total - 8 : 0;
        audio -= audio % d->c_frame_bytes;
        uint64_t w = atomic_load_explicit(&d->cwritten, memory_order_acquire);
        uint64_t c = atomic_load_explicit(&d->cconsumed, memory_order_acquire);
        uint64_t avail = w - c;
        uint64_t cap = due_total > d->c_delivered + avail ? due_total : d->c_delivered + avail;
        if (audio && cap - d->c_delivered < audio) break; /* not its turn yet */
        uint32_t n = avail < audio ? (uint32_t)avail : audio;
        n -= n % d->c_frame_bytes;
        uint32_t off = 0;
        while (off < n) {
            uint32_t at = (uint32_t)((c + off) % HV_VSND_RING), k = n - off;
            if (k > HV_VSND_RING - at) k = HV_VSND_RING - at;
            hv_virtq_write(v, e, 8 + off, d->cring + at, k);
            off += k;
        }
        static const uint8_t zeros[512] = {0};
        for (uint32_t z = n; z < audio;) {
            uint32_t k = audio - z < sizeof zeros ? audio - z : (uint32_t)sizeof zeros;
            hv_virtq_write(v, e, 8 + z, zeros, k);
            z += k;
        }
        uint8_t st[8] = {0};
        put32(st, S_OK);
        put32(st + 4, (uint32_t)(avail - n)); /* latency_bytes: still queued behind this one */
        hv_virtq_write(v, e, 0, st, 8);
        hv_virtq_push(v, RXQ, e, 8 + audio);
        atomic_store_explicit(&d->cconsumed, c + n, memory_order_release);
        d->c_delivered += audio;
        d->cxfers++;
        if (n < audio) d->c_underruns++;
        d->cphead++;
        any = 1;
    }
    if (any) {
        hv_virtio_interrupt(v);
        take_rx(d);
    }
}

void hv_virtio_snd_capture_push(HvVirtioSnd *d, const void *buf, uint32_t len) {
    if (!d || !buf || !d->cring) return;
    uint64_t w = atomic_load_explicit(&d->cwritten, memory_order_relaxed);
    uint64_t c = atomic_load_explicit(&d->cconsumed, memory_order_acquire);
    uint64_t space = HV_VSND_RING - (w - c);
    uint32_t n = len < space ? len : (uint32_t)space;
    if (d->c_frame_bytes) n -= n % d->c_frame_bytes; /* never split a frame the guest will read */
    uint32_t off = 0;
    while (off < n) {
        uint32_t at = (uint32_t)((w + off) % HV_VSND_RING), k = n - off;
        if (k > HV_VSND_RING - at) k = HV_VSND_RING - at;
        memcpy(d->cring + at, (const uint8_t *)buf + off, k);
        off += k;
    }
    if (n) {
        atomic_store_explicit(&d->cwritten, w + n, memory_order_release);
        hv_machine_wake(d->vio.m);
    }
}

uint32_t hv_virtio_snd_pull(HvVirtioSnd *d, void *buf, uint32_t len) {
    uint64_t c = atomic_load_explicit(&d->consumed, memory_order_relaxed);
    uint64_t w = atomic_load_explicit(&d->written, memory_order_acquire);
    uint32_t n = w - c < len ? (uint32_t)(w - c) : len;
    uint32_t off = 0;
    while (off < n) {
        uint32_t at = (uint32_t)((c + off) % HV_VSND_RING), k = n - off;
        if (k > HV_VSND_RING - at) k = HV_VSND_RING - at;
        memcpy((uint8_t *)buf + off, d->ring + at, k);
        off += k;
    }
    if (n < len) {
        memset((uint8_t *)buf + n, 0, len - n);
        if (d->running) d->underruns++;
    }
    /* compare-exchange: a release on the CPU thread may have moved it on */
    atomic_compare_exchange_strong(&d->consumed, &c, c + n);
    if (n) hv_machine_wake(d->vio.m);
    return n;
}

static void notify(HvVirtio *v, int q) {
    HvVirtioSnd *d = v->dev;
    static HvVirtqElem e;
    if (q == CTLQ) {
        int any = 0;
        while (hv_virtq_pop(v, q, &e) > 0) {
            hv_virtq_push(v, q, &e, control(d, &e));
            any = 1;
        }
        if (any) hv_virtio_interrupt(v);
        hv_virtio_snd_poll(d); /* a release may have freed buffers */
    } else if (q == TXQ) {
        take_tx(d);
    } else if (q == RXQ) {
        take_rx(d);
        poll_capture(d);
    } /* event queue: kept for events we never send */
}

HvVirtioSnd *hv_virtio_snd_create(HvMachine *m, HvPcie *bus) {
    HvVirtioSnd *d = calloc(1, sizeof *d);
    HvVirtio *v = &d->vio;
    hv_virtio_init(v, m, 25, 0x040100, 4, 0); /* sound device, multimedia audio */
    v->dev = d;
    v->notify = notify;
    uint32_t jacks = 1, streams = 2, chmaps = 1;
    memcpy(v->config, &jacks, 4);
    memcpy(v->config + 4, &streams, 4);
    memcpy(v->config + 8, &chmaps, 4);
    v->config_len = 12;
    d->ring = calloc(1, HV_VSND_RING);
    d->cring = calloc(1, HV_VSND_RING);
    hv_pcie_attach(bus, &v->pci);
    return d;
}

/* After a pause or a restore: the host's player again for a stream that was playing, and the clock that drains it
   without one starts from now (host times from before mean nothing). */
void hv_virtio_snd_resume(HvVirtioSnd *d) {
    if (!d) return;
    d->clock_start_ns = now_ns();
    d->clock_start_consumed = atomic_load(&d->consumed);
    if (d->running && d->backend.start && d->backend.start(d->backend.opaque, d->channels, d->format, d->rate_hz) != 0)
        d->backend.start = NULL;
    /* capture starts its pacing clock over too; stale mic audio is dropped */
    d->c_clock_start_ns = now_ns();
    d->c_delivered = 0;
    atomic_store(&d->cconsumed, atomic_load(&d->cwritten));
    if (d->c_running && d->backend.capture_start)
        (void)d->backend.capture_start(d->backend.opaque, d->c_channels, d->c_format, d->c_rate_hz);
}
