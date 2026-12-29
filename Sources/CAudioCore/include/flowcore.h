// Cross-platform engine: discovery, pairing, encryption and audio transport. Shared by macOS and Windows.
// The platform layer only supplies crypto primitives and audio devices.
#pragma once
#include "audiocore.h"
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

#define FC_PORT 47800
#define FC_MAX_CLIENTS 16
#define FC_MAX_HOSTS 8
#define FC_NAME 64

enum { FC_HOST = 1, FC_CLIENT = 2 };
enum { FC_MIC = 3, FC_SPEAKER = 4 }; // also used as packet types
enum { FC_PAIR_NONE = 0, FC_PAIR_REQUESTING, FC_PAIR_CONFIRM, FC_PAIR_REJECTED, FC_PAIR_TIMEOUT };

typedef struct { af_capture *core; uint32_t rate; int channels; void *handle; } fc_capture;
typedef struct { af_stream *core; void *handle; } fc_player;

typedef struct {
    void *ctx;
    // crypto primitives
    void (*random)(uint8_t *out, size_t n);
    void (*sha256)(const uint8_t *in, size_t n, uint8_t out[32]);
    void (*hkdf)(const uint8_t *ikm, size_t ikm_n, const uint8_t *salt, size_t salt_n,
                 const uint8_t *info, size_t info_n, uint8_t out[32]);
    bool (*x25519_keypair)(uint8_t priv[32], uint8_t pub[32]);
    bool (*x25519)(const uint8_t priv[32], const uint8_t pub[32], uint8_t shared[32]);
    // ChaCha20-Poly1305; out is 16 bytes (the tag) longer than in
    bool (*seal)(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aad_n,
                 const uint8_t *in, size_t n, uint8_t *out);
    bool (*open)(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aad_n,
                 const uint8_t *in, size_t n, uint8_t *out);
    // audio devices; return false on failure and the engine retries later
    bool (*open_capture)(void *ctx, int kind, fc_capture *out);
    void (*close_capture)(void *ctx, fc_capture *c);
    bool (*open_player)(void *ctx, int kind, int channels, uint32_t rate, fc_player *out);
    void (*close_player)(void *ctx, fc_player *p);
} fc_platform;

typedef struct {
    int role;
    uint16_t port;          // port the host listens on and receivers probe
    const char *name;
    const char *state_path; // device id and pairing keys
    const char *manual_host; // may be empty
    bool broadcast;         // off in self-tests
    bool mic, speaker;      // initial sharing switches
    double idle_sleep_s;    // host may sleep after this long without receivers; 0 = 5 minutes
} fc_config;

typedef struct { uint8_t id[16]; char name[FC_NAME]; bool has_speaker; af_stats speaker; } fc_client_info;
typedef struct { uint8_t id[16]; char name[FC_NAME]; bool paired; } fc_host_info;

typedef struct {
    char error[160];
    int pair_state;         // on the host, CONFIRM means waiting for the user to click Allow
    int pair_code;          // 0-9999, must match on both sides
    char pair_name[FC_NAME];
    bool keep_awake;        // the UI should prevent idle sleep
    // host
    int n_clients;
    fc_client_info clients[FC_MAX_CLIENTS];
    bool mic_live, mic_failed;
    float mic_peak;
    // receiver
    bool connected;
    char host_name[FC_NAME];
    double rtt_ms;
    bool host_mic, host_speaker; // what the host is sharing
    bool has_mic, mic_out_missing;
    af_stats mic;
    bool speaker_live, speaker_failed;
    int n_hosts;
    fc_host_info hosts[FC_MAX_HOSTS];
} fc_status;

typedef struct fc_engine fc_engine;
fc_engine *fc_start(const fc_config *cfg, const fc_platform *p);
void fc_stop(fc_engine *e); // stop and free
void fc_set_share(fc_engine *e, bool mic, bool speaker);
void fc_set_gain(fc_engine *e, const uint8_t id[16], float gain);
void fc_reopen_audio(fc_engine *e);
void fc_get_status(fc_engine *e, fc_status *out);
void fc_pair(fc_engine *e, const uint8_t host_id[16]);
void fc_pair_answer(fc_engine *e, bool allow);
void fc_pair_cancel(fc_engine *e);
int fc_peers(fc_engine *e, fc_host_info *out, int max);
void fc_forget(fc_engine *e, const uint8_t id[16]);
bool fc_check_crypto(const fc_platform *p);

#ifdef __cplusplus
}
#endif
