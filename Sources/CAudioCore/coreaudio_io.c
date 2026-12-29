// macOS audio device IOProcs. The platform-independent DSP is in audiocore.c.
#ifdef __APPLE__
#include "coreaudio_io.h"
#define BLOCK 512

static OSStatus play_proc(AudioObjectID dev, const AudioTimeStamp *now, const AudioBufferList *in,
                          const AudioTimeStamp *in_t, AudioBufferList *out, const AudioTimeStamp *out_t,
                          void *ctx) {
    if (!out || out->mNumberBuffers == 0) return noErr;
    UInt32 ch0 = out->mBuffers[0].mNumberChannels;
    if (!ch0) return noErr;
    int total = out->mBuffers[0].mDataByteSize / (ch0 * sizeof(float));
    int out_channels = 0;
    float tmp_l[BLOCK], tmp_r[BLOCK];
    for (UInt32 b = 0; b < out->mNumberBuffers; b++) out_channels += out->mBuffers[b].mNumberChannels;

    for (int off = 0; off < total; off += BLOCK) {
        int n = total - off < BLOCK ? total - off : BLOCK;
        af_stream_pull(ctx, tmp_l, tmp_r, n);
        int c = 0;
        for (UInt32 b = 0; b < out->mNumberBuffers; b++) {
            int bc = out->mBuffers[b].mNumberChannels;
            float *d = out->mBuffers[b].mData;
            for (int k = 0; k < bc; k++, c++) {
                if (!d) continue;
                for (int i = 0; i < n; i++) {
                    float v = 0;
                    if (out_channels == 1) v = 0.5f * (tmp_l[i] + tmp_r[i]);
                    else if (c == 0) v = tmp_l[i];
                    else if (c == 1) v = tmp_r[i];
                    d[(off + i) * bc + k] = v;
                }
            }
        }
    }
    return noErr;
}

static OSStatus start_proc(AudioDeviceID dev, AudioDeviceIOProc proc, void *ctx, AudioDeviceIOProcID *id) {
    OSStatus e = AudioDeviceCreateIOProcID(dev, proc, ctx, id);
    if (e) return e;
    e = AudioDeviceStart(dev, *id);
    if (e) { AudioDeviceDestroyIOProcID(dev, *id); *id = NULL; }
    return e;
}

OSStatus af_play_start(AudioDeviceID dev, af_stream *s, AudioDeviceIOProcID *id) {
    return start_proc(dev, play_proc, s, id);
}

void af_io_stop(AudioDeviceID dev, AudioDeviceIOProcID id) {
    if (!id) return;
    AudioDeviceStop(dev, id);
    AudioDeviceDestroyIOProcID(dev, id);
}

static OSStatus cap_proc(AudioObjectID dev, const AudioTimeStamp *now, const AudioBufferList *in,
                         const AudioTimeStamp *in_t, AudioBufferList *out, const AudioTimeStamp *out_t,
                         void *ctx) {
    if (!in || in->mNumberBuffers == 0) return noErr;
    // in the aggregate device the tap stream comes last; a plain microphone usually has one buffer
    const AudioBuffer *b = &in->mBuffers[in->mNumberBuffers - 1];
    if (!b->mData || !b->mNumberChannels) return noErr;
    af_capture_write_n(ctx, b->mData, b->mNumberChannels, b->mDataByteSize / (b->mNumberChannels * sizeof(float)));
    return noErr;
}

OSStatus af_capture_start(AudioDeviceID dev, af_capture *c, AudioDeviceIOProcID *id) {
    return start_proc(dev, cap_proc, c, id);
}
#endif
