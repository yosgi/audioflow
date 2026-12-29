// Runs on a Mac: checks that the Windows crypto code plus the shared core can pair with a Mac host and stream both ways.
#include "../Sources/CAudioCore/include/flowcore.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <thread>
void fill_crypto(fc_platform *);
static std::atomic<af_stream *> out; static std::atomic<af_capture *> in;
int main(int, char **v) {
    fc_platform p{}; fill_crypto(&p);
    p.open_capture = [](void *, int, fc_capture *o) { o->core = af_capture_create(2); o->rate = 48000; o->channels = 2; in = o->core; return true; };
    p.close_capture = [](void *, fc_capture *) { in = nullptr; }; // the test process exits soon, no cleanup
    p.open_player = [](void *, int, int ch, uint32_t r, fc_player *o) { o->core = af_stream_create(ch, r, 48000); out = o->core; return true; };
    p.close_player = [](void *, fc_player *) { out = nullptr; };
    fc_config c{}; c.role = FC_CLIENT; c.port = 47815; c.name = "Windows test"; c.state_path = v[1]; c.manual_host = "127.0.0.1"; c.mic = c.speaker = true;
    auto e = fc_start(&c, &p); fc_status s{}; int code = -1; float peak = 0; bool connected = false;
    auto t = std::chrono::steady_clock::now();
    for (int k = 0; k < 1700; k++) { // about 9 s
        float l[256], r[256], x[512];
        for (int i = 0; i < 256; i++) x[2 * i] = x[2 * i + 1] = 0.4f * std::sin(2 * M_PI * 440 * (k * 256.0 + i) / 48000);
        if (auto q = in.load()) af_capture_write(q, x, 256);
        if (auto q = out.load()) af_stream_pull(q, l, r, 256);
        if (k % 20 == 0) { fc_get_status(e, &s); if (s.pair_state == FC_PAIR_CONFIRM) code = s.pair_code; if (s.has_mic) { connected = true; peak = std::fmax(peak, s.mic.peak); } }
        std::this_thread::sleep_until(t += std::chrono::microseconds(5333));
    }
    printf("[interop] receiver using the Windows crypto code\n  INFO  receiver code %04d\n  %s  received the Mac microphone: peak %.2f\n", code, connected && peak > 0.3 ? "PASS" : "FAIL", peak);
    return !(connected && peak > 0.3);
}
