#pragma once
#include "../Sources/CAudioCore/include/flowcore.h"
#include <string>
void fill_crypto(fc_platform *p);
void fill_audio(fc_platform *p);
bool has_virtual_cable();
std::wstring default_device_ids(); // changes when a default device changes or a stream fails
void set_mute_local(bool on);      // mute local output while sending audio to the host
