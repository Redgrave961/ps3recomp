#ifndef PS3RECOMP_AUDIO_FIFO_H
#define PS3RECOMP_AUDIO_FIFO_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define AUDIO_FIFO_FRAMES   32768u
#define AUDIO_FIFO_BLOCK    256u
#define AUDIO_FIFO_TRIM     9600
#define AUDIO_FIFO_MARGIN_MAX (AUDIO_FIFO_FRAMES / 4u)

typedef struct {
    float*   buf;
    uint32_t channels;
    uint32_t margin;
    uint64_t head;
    uint64_t tail;
    int64_t  slack;
    int      starved;
    int      started;
} audio_fifo;

typedef void (*audio_fifo_sink)(void* ctx, const float* frames, uint32_t count);

static inline void audio_fifo_reset(audio_fifo* f, float* buf, uint32_t channels, uint32_t margin_frames)
{
    f->buf      = buf;
    f->channels = channels;
    f->margin   = (margin_frames + AUDIO_FIFO_BLOCK - 1u) / AUDIO_FIFO_BLOCK * AUDIO_FIFO_BLOCK;
    f->head     = 0;
    f->tail     = 0;
    f->slack    = f->margin;
    f->started  = 0;
    __atomic_store_n(&f->starved, 1, __ATOMIC_RELEASE);
}

static inline float* audio_fifo_slot(const audio_fifo* f)
{
    const uint64_t tail = __atomic_load_n(&f->tail, __ATOMIC_ACQUIRE);
    if (f->head - tail > AUDIO_FIFO_FRAMES - AUDIO_FIFO_BLOCK) return NULL;
    return f->buf + (size_t)(f->head % AUDIO_FIFO_FRAMES) * f->channels;
}

static inline void audio_fifo_commit(audio_fifo* f)
{
    __atomic_store_n(&f->head, f->head + AUDIO_FIFO_BLOCK, __ATOMIC_RELEASE);
}

static inline void audio_fifo_prime(audio_fifo* f)
{
    const int starved = __atomic_exchange_n(&f->starved, 0, __ATOMIC_ACQ_REL);
    if (!starved) return;
    if (starved > 1 && f->margin < AUDIO_FIFO_MARGIN_MAX) f->margin += AUDIO_FIFO_BLOCK;
    for (uint32_t n = 0; n < f->margin; n += AUDIO_FIFO_BLOCK) {
        float* slot = audio_fifo_slot(f);
        if (!slot) return;
        memset(slot, 0, AUDIO_FIFO_BLOCK * f->channels * sizeof(float));
        audio_fifo_commit(f);
    }
}

static inline uint64_t audio_fifo_next_due(const audio_fifo* f, uint64_t due, uint64_t now, uint64_t block_ns)
{
    int64_t e = __atomic_load_n(&f->slack, __ATOMIC_RELAXED) - (int64_t)f->margin;
    if (e > AUDIO_FIFO_TRIM / 5) e = AUDIO_FIFO_TRIM / 5;
    if (e < -AUDIO_FIFO_TRIM / 2) e = -AUDIO_FIFO_TRIM / 2;
    const uint64_t period = block_ns * (uint64_t)(AUDIO_FIFO_TRIM + e) / AUDIO_FIFO_TRIM;
    return now - due > period ? now + period : due + period;
}

static inline int audio_fifo_pull(audio_fifo* f, uint32_t want, audio_fifo_sink sink, void* ctx)
{
    static const float zeros[AUDIO_FIFO_BLOCK * 8];
    const uint64_t avail = __atomic_load_n(&f->head, __ATOMIC_ACQUIRE) - f->tail;
    const uint32_t take = avail < want ? (uint32_t)avail : want;
    for (uint32_t done = 0; done < take; ) {
        const uint32_t pos = (uint32_t)((f->tail + done) % AUDIO_FIFO_FRAMES);
        uint32_t n = AUDIO_FIFO_FRAMES - pos;
        if (n > take - done) n = take - done;
        sink(ctx, f->buf + (size_t)pos * f->channels, n);
        done += n;
    }
    for (uint32_t done = take; done < want; ) {
        const uint32_t n = want - done < AUDIO_FIFO_BLOCK ? want - done : AUDIO_FIFO_BLOCK;
        sink(ctx, zeros, n);
        done += n;
    }
    __atomic_store_n(&f->tail, f->tail + take, __ATOMIC_RELEASE);
    if (take == want) {
        __atomic_store_n(&f->slack, (int64_t)(avail - take), __ATOMIC_RELAXED);
        f->started = 1;
        return 0;
    }
    __atomic_store_n(&f->starved, 1 + f->started, __ATOMIC_RELEASE);
    return f->started;
}

#endif
