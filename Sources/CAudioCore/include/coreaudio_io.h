#pragma once
#ifdef __APPLE__
#include "audiocore.h"
#include <CoreAudio/CoreAudio.h>
OSStatus af_play_start(AudioDeviceID dev, af_stream *s, AudioDeviceIOProcID *out_id);
OSStatus af_capture_start(AudioDeviceID dev, af_capture *c, AudioDeviceIOProcID *out_id);
void af_io_stop(AudioDeviceID dev, AudioDeviceIOProcID id);
#endif
