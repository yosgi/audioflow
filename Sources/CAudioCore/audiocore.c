#include "audiocore.h"
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define RING 32768u // frames, about 0.68 s at 48 kHz; larger than the maximum buffering (300 ms)
#define MASK (RING - 1u)
#define TAPS 32
#define PHASES 256
#define MAX_BLOCK 4096
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#define MIN_TARGET_MS 15.0
#define MAX_TARGET_MS 150.0

struct af_stream {
    int channels;
    double in_rate, out_rate;
    float *ring; // RING * channels
    float table[(PHASES + 1) * TAPS];

    _Atomic uint64_t write_end;
    _Atomic uint64_t read_pos;
    _Atomic bool started;

    // real-time thread only
    uint64_t r;
    double frac;
    bool playing, adopted;
    double avail_avg, target, min_headroom, window_s, starve_s;
    float gain_now;
    int fade_in;

    _Atomic float gain, peak, st_buffered, st_target, st_ppm;
    _Atomic uint64_t underruns, lost, late;
};

static void build_table(af_stream *s) {
    // when downsampling, keep the cutoff below the output Nyquist to avoid aliasing
    double fc = fmin(1.0, s->out_rate / s->in_rate) * 0.94;
    for (int p = 0; p <= PHASES; p++) {
        double f = (double)p / PHASES, sum = 0, h[TAPS];
        for (int t = 0; t < TAPS; t++) {
            double x = (t - (TAPS / 2 - 1)) - f;
            double sinc = fabs(x) < 1e-9 ? fc : sin(M_PI * fc * x) / (M_PI * x);
            double w = x / (TAPS / 2);
            double win = fabs(w) >= 1 ? 0 : 0.42 + 0.5 * cos(M_PI * w) + 0.08 * cos(2 * M_PI * w);
            h[t] = sinc * win;
            sum += h[t];
        }
        for (int t = 0; t < TAPS; t++) s->table[p * TAPS + t] = (float)(h[t] / sum);
    }
}

af_stream *af_stream_create(int channels, double in_rate, double out_rate) {
    if (channels < 1 || channels > 2 || in_rate < 8000 || in_rate > 192000 ||
        out_rate < 8000 || out_rate > 192000) return NULL;
    af_stream *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->ring = calloc((size_t)RING * channels, sizeof(float));
    if (!s->ring) { free(s); return NULL; }
    s->channels = channels;
    s->in_rate = in_rate;
    s->out_rate = out_rate;
    s->target = 25.0 * in_rate / 1000;
    s->min_headroom = 1e9;
    s->gain_now = 1;
    atomic_init(&s->gain, 1.0f);
    build_table(s);
    return s;
}

void af_stream_free(af_stream *s) {
    if (!s) return;
    free(s->ring);
    free(s);
}

void af_stream_set_gain(af_stream *s, float g) {
    atomic_store_explicit(&s->gain, fminf(fmaxf(g, 0), 1), memory_order_relaxed);
}

void af_stream_push(af_stream *s, uint64_t pos, const int16_t *pcm, int frames) {
    if (frames <= 0 || frames > MAX_BLOCK) return;
    int ch = s->channels;
    uint64_t end = atomic_load_explicit(&s->write_end, memory_order_relaxed);
    bool started = atomic_load_explicit(&s->started, memory_order_relaxed);
    if (!started) {
        end = pos;
        atomic_store_explicit(&s->read_pos, pos, memory_order_relaxed);
    }
    if (pos < end) { // out of order: fill it in if not played yet, otherwise drop it
        uint64_t rd = atomic_load_explicit(&s->read_pos, memory_order_acquire);
        if (pos < rd + 2 * TAPS + MAX_BLOCK / 8 || pos + frames > end) {
            atomic_fetch_add_explicit(&s->late, 1, memory_order_relaxed);
            return;
        }
        uint64_t lost = atomic_load_explicit(&s->lost, memory_order_relaxed);
        atomic_store_explicit(&s->lost, lost > (uint64_t)frames ? lost - frames : 0, memory_order_relaxed);
    } else if (pos > end) { // fill gaps with silence
        uint64_t gap = pos - end;
        if (gap < s->in_rate / 2) atomic_fetch_add_explicit(&s->lost, gap, memory_order_relaxed);
        uint64_t n = gap > RING ? RING : gap;
        for (uint64_t i = pos - n; i < pos; i++)
            memset(&s->ring[(i & MASK) * ch], 0, sizeof(float) * ch);
    }
    for (int i = 0; i < frames; i++)
        for (int c = 0; c < ch; c++)
            s->ring[((pos + i) & MASK) * ch + c] = pcm[i * ch + c] / 32768.0f;
    if (pos + frames > end) atomic_store_explicit(&s->write_end, pos + frames, memory_order_release);
    if (!started) atomic_store_explicit(&s->started, true, memory_order_release);
}

static inline float fir(const af_stream *s, int c, uint64_t r, double frac) {
#ifdef __clang__ // let the sum vectorize; gcc uses compiler flags instead
#pragma clang fp reassociate(on) contract(fast)
#endif
    double p = frac * PHASES;
    int pi = (int)p, ch = s->channels;
    float pf = (float)(p - pi), wrapped[TAPS], acc = 0;
    const float *a = &s->table[pi * TAPS], *b = a + TAPS;
    uint64_t base = (r - (TAPS / 2 - 1)) & MASK;
    const float *x = &s->ring[base * ch + c];
    if (base + TAPS > RING) { // copy sample by sample only when wrapping
        for (int t = 0; t < TAPS; t++) wrapped[t] = s->ring[((base + t) & MASK) * ch + c];
        x = wrapped;
        ch = 1;
    }
    if (ch == 1) for (int t = 0; t < TAPS; t++) acc += x[t] * (a[t] + (b[t] - a[t]) * pf);
    else for (int t = 0; t < TAPS; t++) acc += x[t * 2] * (a[t] + (b[t] - a[t]) * pf);
    return acc;
}

void af_stream_pull(af_stream *s, float *left, float *right, int frames) {
    memset(left, 0, sizeof(float) * frames);
    memset(right, 0, sizeof(float) * frames);
    if (!atomic_load_explicit(&s->started, memory_order_acquire)) return;
    uint64_t end = atomic_load_explicit(&s->write_end, memory_order_acquire);
    double ms = s->in_rate / 1000, dt = frames / s->out_rate;
    if (!s->adopted) {
        s->r = atomic_load_explicit(&s->read_pos, memory_order_relaxed);
        s->adopted = true;
    }
    double avail = (double)(int64_t)(end - s->r) - s->frac;

    // too much backlog (system stall, wake from sleep): jump back to the target
    if (s->playing && avail > s->target + 150 * ms) s->playing = false;

    if (!s->playing) {
        s->starve_s += dt;
        if (avail < s->target) return;
        s->r = end - (uint64_t)s->target;
        s->frac = 0;
        // a short dropout means the buffer is too small; a long gap means the sender paused
        if (s->starve_s < 0.5 && atomic_load_explicit(&s->underruns, memory_order_relaxed) > 0)
            s->target = fmin(s->target + 10 * ms, MAX_TARGET_MS * ms);
        s->starve_s = 0;
        s->playing = true;
        s->fade_in = 1;
        s->min_headroom = 1e9;
        s->window_s = 0;
        avail = (double)(end - s->r);
        s->avail_avg = avail;
    }

    s->avail_avg += (avail - s->avail_avg) * fmin(1, dt / 0.5);
    double adj = (s->avail_avg - s->target) / (s->in_rate * 4);
    adj = fmax(-0.002, fmin(0.002, adj));
    double step = s->in_rate / s->out_rate * (1 + adj);

    int n = frames;
    double usable = avail - (TAPS / 2 + 1);
    if (usable < frames * step) {
        n = usable > 0 ? (int)(usable / step) : 0;
        s->playing = false;
        s->starve_s = 0;
        atomic_fetch_add_explicit(&s->underruns, 1, memory_order_relaxed);
    }

    float g = s->gain_now, g1 = atomic_load_explicit(&s->gain, memory_order_relaxed);
    float dg = (g1 - g) / frames, peak = 0;
    for (int i = 0; i < n; i++) {
        float l = fir(s, 0, s->r, s->frac);
        float r = s->channels == 2 ? fir(s, 1, s->r, s->frac) : l;
        float e = g;
        if (n < frames) e *= (float)(n - i) / n;                 // fade out before a dropout to avoid a click
        if (s->fade_in && i < 128) e *= i / 128.0f;               // fade in on resume
        left[i] = l * e;
        right[i] = r * e;
        peak = fmaxf(peak, fmaxf(fabsf(left[i]), fabsf(right[i])));
        g += dg;
        s->frac += step;
        uint64_t whole = (uint64_t)s->frac;
        s->r += whole;
        s->frac -= whole;
    }
    if (n > 0) s->fade_in = 0;
    s->gain_now = g1;
    atomic_store_explicit(&s->read_pos, s->r, memory_order_release);

    // every 10 s, nudge the target using the smallest headroom seen
    double headroom = (double)(int64_t)(end - s->r) - TAPS / 2;
    if (headroom < s->min_headroom) s->min_headroom = headroom;
    s->window_s += dt;
    if (s->window_s > 10) {
        if (s->min_headroom > 8 * ms) s->target = fmax(s->target - 2 * ms, MIN_TARGET_MS * ms);
        else if (s->min_headroom < 2 * ms) s->target = fmin(s->target + 2 * ms, MAX_TARGET_MS * ms);
        s->window_s = 0;
        s->min_headroom = 1e9;
    }

    if (peak > atomic_load_explicit(&s->peak, memory_order_relaxed))
        atomic_store_explicit(&s->peak, peak, memory_order_relaxed);
    atomic_store_explicit(&s->st_buffered, (float)(s->avail_avg / ms), memory_order_relaxed);
    atomic_store_explicit(&s->st_target, (float)(s->target / ms), memory_order_relaxed);
    atomic_store_explicit(&s->st_ppm, (float)(adj * 1e6), memory_order_relaxed);
}

af_stats af_stream_stats(af_stream *s) {
    af_stats o = {
        .buffered_ms = atomic_load_explicit(&s->st_buffered, memory_order_relaxed),
        .target_ms = atomic_load_explicit(&s->st_target, memory_order_relaxed),
        .drift_ppm = atomic_load_explicit(&s->st_ppm, memory_order_relaxed),
        .underruns = atomic_load_explicit(&s->underruns, memory_order_relaxed),
        .lost_frames = atomic_load_explicit(&s->lost, memory_order_relaxed),
        .late_packets = atomic_load_explicit(&s->late, memory_order_relaxed),
        .peak = atomic_exchange_explicit(&s->peak, 0, memory_order_relaxed),
    };
    return o;
}

// ---- capture ----
struct af_capture {
    int channels;
    float *ring;
    _Atomic uint64_t w, r;
    _Atomic float peak;
};

af_capture *af_capture_create(int channels) {
    if (channels < 1 || channels > 2) return NULL;
    af_capture *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->channels = channels;
    c->ring = calloc((size_t)RING * channels, sizeof(float));
    if (!c->ring) { free(c); return NULL; }
    return c;
}

void af_capture_free(af_capture *c) {
    if (!c) return;
    free(c->ring);
    free(c);
}

// src has stride channels per frame; take the first `channels`, duplicating a mono source
void af_capture_write_n(af_capture *c, const float *src, int stride, int frames) {
    uint64_t w = atomic_load_explicit(&c->w, memory_order_relaxed);
    uint64_t r = atomic_load_explicit(&c->r, memory_order_acquire);
    if (w - r + frames > RING) return; // reader stalled, drop new data
    float peak = 0;
    for (int i = 0; i < frames; i++)
        for (int k = 0; k < c->channels; k++) {
            float v = src[i * stride + (k < stride ? k : stride - 1)];
            c->ring[((w + i) & MASK) * c->channels + k] = v;
            peak = fmaxf(peak, fabsf(v));
        }
    atomic_store_explicit(&c->w, w + frames, memory_order_release);
    if (peak > atomic_load_explicit(&c->peak, memory_order_relaxed))
        atomic_store_explicit(&c->peak, peak, memory_order_relaxed);
}

void af_capture_write(af_capture *c, const float *x, int frames) { af_capture_write_n(c, x, c->channels, frames); }

bool af_capture_read(af_capture *c, int16_t *out, int frames) {
    uint64_t r = atomic_load_explicit(&c->r, memory_order_relaxed);
    uint64_t w = atomic_load_explicit(&c->w, memory_order_acquire);
    if (w - r < (uint64_t)frames) return false;
    for (int i = 0; i < frames; i++)
        for (int k = 0; k < c->channels; k++) {
            float v = c->ring[((r + i) & MASK) * c->channels + k] * 32768.0f;
            out[i * c->channels + k] = (int16_t)lrintf(fmaxf(-32768, fminf(32767, v)));
        }
    atomic_store_explicit(&c->r, r + frames, memory_order_release);
    return true;
}

float af_capture_take_peak(af_capture *c) { return atomic_exchange_explicit(&c->peak, 0, memory_order_relaxed); }

