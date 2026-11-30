#include "../libs/audio/audio_fifo.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#define BLOCK_NS (1000000000ull * AUDIO_FIFO_BLOCK / 48000ull)
#define RING     8u
#define AHEAD    3u
#define WARM_NS  (2ull * 1000000000ull)
#define END_NS   (120ull * 1000000000ull)
#define CB_LATE_NS   2000000ull
#define WAKE_LATE_NS 500000ull

static float    s_buf[AUDIO_FIFO_FRAMES * 8];
static uint64_t s_rng = 0x9E3779B97F4A7C15ull;

static uint64_t rnd(uint64_t n)
{
    s_rng ^= s_rng << 13;
    s_rng ^= s_rng >> 7;
    s_rng ^= s_rng << 17;
    return s_rng % n;
}

typedef struct {
    uint64_t slot[RING];
    uint64_t read_index;
    uint64_t wake;
    unsigned holes;
} guest;

static void guest_refill(guest* g, uint64_t now)
{
    for (uint64_t s = g->read_index; s < g->read_index + AHEAD; s++) g->slot[s % RING] = s + 1;
    g->wake = now + BLOCK_NS + BLOCK_NS * 3u / 1000u + rnd(2000000) - 1000000;
}

static uint64_t guest_take(guest* g, uint64_t now)
{
    const uint64_t seq = g->read_index++;
    if (g->slot[seq % RING] != seq + 1 && now >= WARM_NS) g->holes++;
    g->slot[seq % RING] = 0;
    return seq;
}

typedef struct {
    uint32_t channels;
    float    next;
} checker;

static void check_sink(void* ctx, const float* frames, uint32_t count)
{
    checker* c = (checker*)ctx;
    for (uint32_t i = 0; i < count; i++) {
        const float v = frames[i * c->channels];
        for (uint32_t ch = 1; ch < c->channels; ch++) assert(frames[i * c->channels + ch] == v);
        if (v == 0.0f) continue;
        assert(c->next == 0.0f || v == c->next);
        c->next = v + 1.0f;
    }
}

typedef struct {
    uint32_t rate, period, channels;
    double   drift;
    uint64_t stall_ns;
} sim_case;

static uint64_t device_request(const sim_case* sc, uint64_t* out_total, uint64_t* in_total)
{
    *out_total += sc->period;
    const uint64_t in = (*out_total * 48000ull + sc->rate - 1u) / sc->rate;
    const uint64_t need = in - *in_total;
    *in_total = in;
    return need;
}

static uint64_t device_next(const sim_case* sc, uint64_t k, uint64_t prev)
{
    const uint64_t t = (uint64_t)((double)k * sc->period * 1e9 / (sc->rate * (1.0 + sc->drift))) + rnd(CB_LATE_NS);
    return t > prev ? t : prev;
}

static void run_fifo(const sim_case* sc)
{
    audio_fifo f;
    audio_fifo_reset(&f, s_buf, sc->channels, 2u * AUDIO_FIFO_BLOCK);
    guest g = {0};
    checker chk = { sc->channels, 0.0f };

    uint64_t due = 0, prod = 0, cb_k = 1, out_total = 0, in_total = 0, produced_warm = 0, next_stall = 0;
    uint64_t cb = device_next(sc, cb_k, 0);
    unsigned underruns = 0, late_underruns = 0;
    int64_t slack_min = INT64_MAX, slack_max = 0;
    uint64_t level_max = 0, need_max = 0;
    double early_sum = 0, late_sum = 0;
    unsigned early_n = 0, late_n = 0;

    while (prod < END_NS || cb < END_NS) {
        if (g.wake <= prod && g.wake <= cb) {
            guest_refill(&g, g.wake);
        } else if (prod <= cb) {
            const uint64_t now = prod;
            audio_fifo_prime(&f);
            if (now < due) {
                prod = due + rnd(WAKE_LATE_NS);
                if (sc->stall_ns && prod >= next_stall) {
                    prod += rnd(sc->stall_ns);
                    next_stall = prod + 1000000000ull + rnd(500000000ull);
                }
                continue;
            }
            float* slot = audio_fifo_slot(&f);
            if (!slot) {
                prod = now + 1000000ull;
                continue;
            }
            const uint64_t seq = guest_take(&g, now);
            for (uint32_t i = 0; i < AUDIO_FIFO_BLOCK; i++)
                for (uint32_t ch = 0; ch < sc->channels; ch++)
                    slot[i * sc->channels + ch] = (float)(seq * AUDIO_FIFO_BLOCK + i + 1u);
            audio_fifo_commit(&f);
            if (now >= WARM_NS) produced_warm++;
            due = audio_fifo_next_due(&f, due, now, BLOCK_NS);
        } else {
            const uint64_t now = cb;
            const uint64_t need = device_request(sc, &out_total, &in_total);
            const uint64_t level = f.head - f.tail;
            if (audio_fifo_pull(&f, (uint32_t)need, check_sink, &chk)) {
                if (now >= WARM_NS) underruns++;
                if (now >= END_NS / 2) late_underruns++;
            }
            if (now >= WARM_NS) {
                if (level > level_max) level_max = level;
                if (need > need_max) need_max = need;
                if (f.slack < slack_min) slack_min = f.slack;
                if (f.slack > slack_max) slack_max = f.slack;
                if (now >= 10000000000ull && now < 20000000000ull) { early_sum += (double)f.slack; early_n++; }
                if (now >= 110000000000ull) { late_sum += (double)f.slack; late_n++; }
            }
            cb = device_next(sc, ++cb_k, now);
        }
    }

    const double early = early_sum / early_n, late = late_sum / late_n;
    const double blocks_per_s = produced_warm / ((END_NS - WARM_NS) / 1e9);
    const double latency_ms = level_max * 1000.0 / 48000.0;
    printf("%6u Hz %5u fr %u ch drift %+.1f%%%s: %6.2f blocks/s, holes %u, underruns %u (%u late), margin %u, slack %lld..%lld (mean %.0f -> %.0f), max fill %llu fr (%.1f ms)\n",
           sc->rate, sc->period, sc->channels, sc->drift * 100.0, sc->stall_ns ? " stalls" : "", blocks_per_s,
           g.holes, underruns, late_underruns, f.margin, (long long)slack_min, (long long)slack_max, early, late,
           (unsigned long long)level_max, latency_ms);
    fflush(stdout);

    assert(g.holes == 0);
    assert(late_underruns == 0);
    assert(level_max <= need_max + f.margin + 3u * AUDIO_FIFO_BLOCK);
    assert(late > (double)f.margin - 256.0 && late < (double)f.margin + 256.0);
    if (sc->stall_ns) {
        assert(f.margin <= AUDIO_FIFO_MARGIN_MAX);
        return;
    }
    assert(underruns == 0);
    assert(late - early < 64.0 && early - late < 64.0);
    const double want_rate = 48000.0 / AUDIO_FIFO_BLOCK * (1.0 + sc->drift);
    assert(blocks_per_s > want_rate * 0.999 && blocks_per_s < want_rate * 1.001);
}

static unsigned run_device_paced(const sim_case* sc)
{
    guest g = {0};
    uint64_t cb_k = 1, out_total = 0, in_total = 0, have = 0;
    uint64_t cb = device_next(sc, cb_k, 0);
    while (cb < END_NS) {
        if (g.wake <= cb) {
            guest_refill(&g, g.wake);
            continue;
        }
        const uint64_t need = device_request(sc, &out_total, &in_total);
        while (have < need) {
            guest_take(&g, cb);
            have += AUDIO_FIFO_BLOCK;
        }
        have -= need;
        cb = device_next(sc, ++cb_k, cb);
    }
    return g.holes;
}

int main(void)
{
    static const uint32_t rates[] = { 44100, 48000, 96000 };
    static const uint32_t periods[] = { 128, 1024, 4096 };
    static const uint32_t channels[] = { 2, 6, 8 };
    static const double drifts[] = { -0.005, 0.005 };
    unsigned n = 0;
    for (unsigned r = 0; r < 3; r++)
        for (unsigned p = 0; p < 3; p++)
            for (unsigned d = 0; d < 2; d++) {
                const sim_case sc = { rates[r], periods[p], channels[n++ % 3], drifts[d], 0 };
                run_fifo(&sc);
            }
    const sim_case largest = { 44100, 8192, 8, 0.005, 0 };
    run_fifo(&largest);
    const sim_case loaded_small = { 48000, 480, 2, 0.005, 20000000ull };
    const sim_case loaded_large = { 48000, 2048, 6, -0.005, 20000000ull };
    run_fifo(&loaded_small);
    run_fifo(&loaded_large);

    const sim_case hinted = { 48000, 256, 2, 0.0, 0 };
    const sim_case unhinted = { 48000, 1024, 2, 0.0, 0 };
    const unsigned hinted_holes = run_device_paced(&hinted);
    const unsigned unhinted_holes = run_device_paced(&unhinted);
    printf("device-paced guest blocks (previous design): 256-frame device %u holes, 1024-frame device %u holes\n",
           hinted_holes, unhinted_holes);
    assert(hinted_holes == 0);
    assert(unhinted_holes > 0);

    puts("PASS: guest blocks run at the device clock one at a time, no holes, underruns only while the margin adapts to stalls, bounded fill, no drift");
    return 0;
}
