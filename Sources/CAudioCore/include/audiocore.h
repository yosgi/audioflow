// Real-time audio core. Runs on the audio device thread: no allocation, no locks.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// ---- playback side: jitter buffer + clock drift compensation + resampling ----
typedef struct af_stream af_stream;

typedef struct {
    double buffered_ms;   // current buffering, smoothed
    double target_ms;     // adaptive target
    double drift_ppm;     // current rate correction
    uint64_t underruns;   // number of dropouts
    uint64_t lost_frames; // lost sample frames
    uint64_t late_packets;
    float peak;           // peak since the last read
} af_stats;

af_stream *af_stream_create(int channels, double in_rate, double out_rate);
void af_stream_free(af_stream *s);
// Called on the network thread. pos is the sender's sample position and only increases.
void af_stream_push(af_stream *s, uint64_t pos, const int16_t *pcm, int frames);
// Called on the real-time thread. Mono streams write the same signal to both sides.
void af_stream_pull(af_stream *s, float *left, float *right, int frames);
void af_stream_set_gain(af_stream *s, float gain);
af_stats af_stream_stats(af_stream *s);

// ---- capture side: ring buffer ----
typedef struct af_capture af_capture;

af_capture *af_capture_create(int channels);
void af_capture_free(af_capture *c);
void af_capture_write(af_capture *c, const float *interleaved, int frames);
// the source has stride channels per frame
void af_capture_write_n(af_capture *c, const float *src, int stride, int frames);
// returns true only once `frames` frames are available
bool af_capture_read(af_capture *c, int16_t *out, int frames);
float af_capture_take_peak(af_capture *c);
#ifdef __cplusplus
}
#endif
