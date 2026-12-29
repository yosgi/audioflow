#include "flowcore.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <timeapi.h>
typedef int socklen_t;
#define poll WSAPoll
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
typedef int SOCKET;
#define INVALID_SOCKET (-1)
static void closesocket(int fd) { close(fd); }
#endif

// Encrypted packet: magic(2) ver(1) type(1) sid(16) counter(8) | ciphertext + tag
// Each session derives its own key from a random sid and uses the counter as nonce, so nonces never repeat.
// Discovery and pairing packets are plaintext: magic(2) ver(1) type(1) | body
namespace {
using Id = std::array<uint8_t, 16>;
using Key = std::array<uint8_t, 32>;
using Bytes = std::vector<uint8_t>;
enum Type : uint8_t {
    HELLO = 1, WELCOME, MIC, SPEAKER, BYE,
    PROBE = 20, ANNOUNCE, PAIR_REQ, PAIR_RSP, PAIR_REVEAL, PAIR_REJECT
};
constexpr int HDR = 28, TAG = 16, FRAMES = 240, MAX_PKT = 1400;
constexpr double PAIR_TTL = 60;
static_assert((int)MIC == (int)FC_MIC && (int)SPEAKER == (int)FC_SPEAKER, "kinds");

double now() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// every target platform is little-endian
template <class T> void put(Bytes &b, T v) {
    auto p = reinterpret_cast<const uint8_t *>(&v);
    b.insert(b.end(), p, p + sizeof v);
}
template <size_t N> void put(Bytes &b, const std::array<uint8_t, N> &a) { b.insert(b.end(), a.begin(), a.end()); }
void put_name(Bytes &b, const std::string &s) { b.insert(b.end(), s.begin(), s.end()); }

// sequential reader; ok turns false once it runs past the end
struct Reader {
    const uint8_t *p; size_t n; bool ok = true;
    template <class T> T get() {
        T v{};
        if (n < sizeof v) { ok = false; n = 0; return v; }
        memcpy(&v, p, sizeof v); p += sizeof v; n -= sizeof v;
        return v;
    }
    std::string name() { // strip control characters, truncate on a UTF-8 boundary
        std::string s;
        for (size_t i = 0; i < n; i++) if (p[i] >= 0x20 && p[i] != 0x7f) s += (char)p[i];
        if (s.size() > FC_NAME - 1) {
            size_t k = FC_NAME - 1;
            while (k > 0 && ((uint8_t)s[k] & 0xC0) == 0x80) k--;
            s.resize(k);
        }
        return s.empty() ? "Unnamed" : s;
    }
};

void copy_name(char (&dst)[FC_NAME], const std::string &s) { snprintf(dst, FC_NAME, "%s", s.c_str()); }
bool same(const sockaddr_in &a, const sockaddr_in &b) {
    return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
}

struct Channel {
    const fc_platform &P;
    Key psk, send_key, peer_key{};
    Id sid{}, peer_sid{};
    uint64_t counter = 0, highest = 0, window = 0;
    bool has_peer = false, locked = false; // once locked, recorded packets from an old session cannot take over

    Channel(const fc_platform &p, const Key &k) : P(p), psk(k) { P.random(sid.data(), 16); send_key = derive(sid); }

    Key derive(const Id &s) const {
        Key k;
        P.hkdf(psk.data(), 32, s.data(), 16, (const uint8_t *)"packet", 6, k.data());
        return k;
    }
    static void nonce(uint64_t c, uint8_t n[12]) { memset(n, 0, 4); memcpy(n + 4, &c, 8); }

    // returns the total length, 0 on failure
    size_t seal(Type t, const uint8_t *in, size_t n, uint8_t *out) {
        counter++;
        out[0] = 0xAF; out[1] = 0x10; out[2] = 2; out[3] = t;
        memcpy(out + 4, sid.data(), 16);
        memcpy(out + 20, &counter, 8);
        uint8_t nn[12]; nonce(counter, nn);
        if (!n) in = out; // CryptoKit rejects null pointers, even for empty input
        return P.seal(send_key.data(), nn, out, HDR, in, n, out + HDR) ? HDR + n + TAG : 0;
    }

    // returns the plaintext length, or -1 on failure
    int open(const uint8_t *d, size_t n, uint8_t *out) {
        if (n < HDR + TAG) return -1;
        Id from; memcpy(from.data(), d + 4, 16);
        uint64_t c; memcpy(&c, d + 20, 8);
        if (from == sid) return -1; // reflected packet
        bool known = has_peer && from == peer_sid;
        if (!known && locked) return -1;
        if (known && c <= highest && (highest - c >= 64 || (window >> (highest - c)) & 1)) return -1;
        Key k = known ? peer_key : derive(from);
        uint8_t nn[12]; nonce(c, nn);
        if (!P.open(k.data(), nn, d, HDR, d + HDR, n - HDR, out)) return -1;
        if (!known) { peer_sid = from; peer_key = k; has_peer = true; highest = window = 0; }
        if (c > highest) {
            uint64_t s = c - highest;
            window = s >= 64 ? 0 : window << s;
            highest = c; window |= 1;
        } else window |= 1ull << (highest - c);
        return (int)(n - HDR - TAG);
    }
};

struct Peer { Id id; Key key; std::string name; };

struct Player {
    fc_player p{}; bool open = false; int channels = 0; uint32_t rate = 0; double retry = 0;
};

struct Sender {
    fc_capture c{}; bool open = false, failed = false; double retry = 0;
    uint64_t pos = 0; int quiet = 0;
};

struct Session {
    sockaddr_in addr; Channel ch; Id peer; std::string name; Id challenge;
    bool verified = false, wants_mic = false; double seen; Player player;
    Session(const sockaddr_in &a, const fc_platform &P, const Peer &p)
        : addr(a), ch(P, p.key), peer(p.id), name(p.name), seen(now()) { P.random(challenge.data(), 16); }
};

struct Host { Id id; std::string name; sockaddr_in addr; double seen; };

struct Pairing {
    int state = FC_PAIR_NONE; int code = 0;
    Id peer{}; std::string name; sockaddr_in addr{};
    Key priv{}, pub{}, commit{}, key{}; Id nonce{};
    Bytes reply; double since = 0; bool have_key = false;
};
} // namespace

struct fc_engine {
    fc_platform P; int role; uint16_t port; std::string name, path, manual; bool broadcast;
    std::mutex mu; std::thread th; bool stopping = false;
    SOCKET sock = INVALID_SOCKET; std::string error;
    Id self{}; std::vector<Peer> peers;
    bool share_mic, share_speaker;
    Pairing pair;
    Sender cap; // host: microphone; receiver: system audio
    double next_tick = 0;
    double idle_sleep = 300, last_client = now(); // host: when a receiver was last connected
    uint8_t rx[2048], plain[2048], tx[2048];

    // host
    std::vector<std::unique_ptr<Session>> sessions;
    std::vector<std::pair<Id, float>> gains;
    std::vector<std::pair<Id, double>> blocked;
    // receiver
    std::vector<Host> hosts;
    std::unique_ptr<Channel> ch; Id host_id{}, challenge{}; sockaddr_in host_addr{};
    bool connected = false, host_mic = false, host_speaker = false, out_missing = false, asked = false;
    double seen = 0, rtt = 0, last_hello = 0, last_probe = 0, started = 0; std::string host_name; size_t next_host = 0;
    Player mic_out;

    // ---- storage ----
    static bool hex(const std::string &s, uint8_t *out, size_t n) {
        if (s.size() != n * 2) return false;
        for (size_t i = 0; i < n; i++) { unsigned v; if (sscanf(s.c_str() + i * 2, "%2x", &v) != 1) return false; out[i] = (uint8_t)v; }
        return true;
    }
    static FILE *fopen_utf8(const std::string &p, const char *mode) {
#ifdef _WIN32
        wchar_t w[1024], m[8];
        MultiByteToWideChar(CP_UTF8, 0, p.c_str(), -1, w, 1024);
        MultiByteToWideChar(CP_UTF8, 0, mode, -1, m, 8);
        return _wfopen(w, m);
#else
        return fopen(p.c_str(), mode);
#endif
    }
    void load() {
        bool have = false;
        if (FILE *f = fopen_utf8(path, "rb")) {
            char line[512];
            while (fgets(line, sizeof line, f)) {
                char a[80] = "", b[80] = ""; int r = 0, off = 0;
                if (sscanf(line, "self %79s", a) == 1) have = hex(a, self.data(), 16);
                else if (sscanf(line, "peer %d %79s %79s %n", &r, a, b, &off) == 3 && r == role) {
                    Peer p; p.name = off ? line + off : "";
                    while (!p.name.empty() && (p.name.back() == '\n' || p.name.back() == '\r')) p.name.pop_back();
                    if (hex(a, p.id.data(), 16) && hex(b, p.key.data(), 32)) peers.push_back(p);
                }
            }
            fclose(f);
        }
        if (!have) { P.random(self.data(), 16); save(); }
    }
    void save() {
        auto H = [](const uint8_t *d, size_t n) { std::string s; char b[3]; for (size_t i = 0; i < n; i++) { snprintf(b, 3, "%02x", d[i]); s += b; } return s; };
        // keep pairings that belong to the other role
        std::string other;
        if (FILE *f = fopen_utf8(path, "rb")) {
            char line[512]; int r;
            while (fgets(line, sizeof line, f)) if (sscanf(line, "peer %d", &r) == 1 && r != role) other += line;
            fclose(f);
        }
        std::string tmp = path + ".tmp";
        FILE *f = fopen_utf8(tmp, "wb");
        if (!f) { error = "Cannot save pairing data"; return; }
#ifndef _WIN32
        fchmod(fileno(f), 0600);
#endif
        fprintf(f, "self %s\n%s", H(self.data(), 16).c_str(), other.c_str());
        for (auto &p : peers) fprintf(f, "peer %d %s %s %s\n", role, H(p.id.data(), 16).c_str(), H(p.key.data(), 32).c_str(), p.name.c_str());
        bool ok = fclose(f) == 0;
#ifdef _WIN32
        wchar_t a[1024], b[1024];
        MultiByteToWideChar(CP_UTF8, 0, tmp.c_str(), -1, a, 1024);
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, b, 1024);
        ok = ok && MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING);
#else
        ok = ok && rename(tmp.c_str(), path.c_str()) == 0;
#endif
        if (!ok) error = "Cannot save pairing data";
    }
    Peer *find_peer(const Id &id) { for (auto &p : peers) if (p.id == id) return &p; return nullptr; }
    void add_peer(const Peer &p) {
        peers.erase(std::remove_if(peers.begin(), peers.end(), [&](auto &x) { return x.id == p.id; }), peers.end());
        peers.push_back(p); save();
    }

    // ---- network ----
    void open_socket() {
        sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (sock == INVALID_SOCKET) { error = "Cannot create a network socket"; return; }
        int on = 1, size = 1 << 18, tos = 0xB8; // EF: voice priority on Wi-Fi
        setsockopt(sock, SOL_SOCKET, SO_BROADCAST, (const char *)&on, sizeof on);
        setsockopt(sock, SOL_SOCKET, SO_RCVBUF, (const char *)&size, sizeof size);
        setsockopt(sock, IPPROTO_IP, IP_TOS, (const char *)&tos, sizeof tos);
#ifdef _WIN32
        u_long nb = 1; ioctlsocket(sock, FIONBIO, &nb);
        BOOL no = FALSE; DWORD got = 0; // keep recvfrom from failing when the peer's port is closed
        WSAIoctl(sock, _WSAIOW(IOC_VENDOR, 12), &no, sizeof no, nullptr, 0, &got, nullptr, nullptr);
#else
        fcntl(sock, F_SETFL, O_NONBLOCK);
        fcntl(sock, F_SETFD, FD_CLOEXEC);
        int svc = NET_SERVICE_TYPE_VO; setsockopt(sock, SOL_SOCKET, SO_NET_SERVICE_TYPE, &svc, sizeof svc);
#endif
        sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_ANY);
        a.sin_port = htons(role == FC_HOST ? port : 0);
        if (bind(sock, (sockaddr *)&a, sizeof a) != 0) {
            closesocket(sock); sock = INVALID_SOCKET;
            error = "Port " + std::to_string(port) + " is in use, retrying";
        } else error.clear();
    }
    void send_raw(const sockaddr_in &to, const uint8_t *d, size_t n) {
        if (sock != INVALID_SOCKET && n) sendto(sock, (const char *)d, (int)n, 0, (const sockaddr *)&to, sizeof to);
    }
    void send_plain(const sockaddr_in &to, Type t, const Bytes &body) {
        Bytes b{0xAF, 0x10, 2, t}; b.insert(b.end(), body.begin(), body.end());
        send_raw(to, b.data(), b.size());
    }
    void send_sealed(const sockaddr_in &to, Channel &c, Type t, const Bytes &body) { send_raw(to, tx, c.seal(t, body.data(), body.size(), tx)); }

    std::vector<sockaddr_in> probe_targets() {
        std::vector<sockaddr_in> v;
        auto add = [&](uint32_t ip) {
            sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(port); a.sin_addr.s_addr = ip;
            for (auto &x : v) if (same(x, a)) return;
            v.push_back(a);
        };
        if (!manual.empty()) {
            in_addr ip;
            if (inet_pton(AF_INET, manual.c_str(), &ip) == 1) add(ip.s_addr);
        }
        if (host_addr.sin_addr.s_addr) add(host_addr.sin_addr.s_addr);
        if (!broadcast) return v;
#ifdef _WIN32
        INTERFACE_INFO list[32]; DWORD got = 0;
        if (WSAIoctl(sock, SIO_GET_INTERFACE_LIST, nullptr, 0, list, sizeof list, &got, nullptr, nullptr) == 0)
            for (DWORD i = 0; i < got / sizeof(INTERFACE_INFO); i++) {
                if (!(list[i].iiFlags & IFF_UP) || (list[i].iiFlags & IFF_LOOPBACK)) continue;
                add(list[i].iiAddress.AddressIn.sin_addr.s_addr | ~list[i].iiNetmask.AddressIn.sin_addr.s_addr);
            }
#else
        ifaddrs *l = nullptr;
        if (getifaddrs(&l) == 0) {
            for (auto i = l; i; i = i->ifa_next)
                if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET && (i->ifa_flags & IFF_UP) &&
                    (i->ifa_flags & IFF_BROADCAST) && i->ifa_broadaddr)
                    add(((sockaddr_in *)i->ifa_broadaddr)->sin_addr.s_addr);
            freeifaddrs(l);
        }
#endif
        return v;
    }

    // ---- audio devices ----
    void close(Player &p) { if (p.open) P.close_player(P.ctx, &p.p); p.open = false; }
    void close(Sender &s) { if (s.open) P.close_capture(P.ctx, &s.c); s.open = false; }
    bool play(Player &p, int kind, const uint8_t *d, size_t n, float gain) {
        Reader r{d, n};
        auto pos = r.get<uint64_t>(); auto rate = r.get<uint32_t>(); int chs = r.get<uint8_t>();
        if (!r.ok || (chs != 1 && chs != 2) || rate < 8000 || rate > 192000 || !r.n || r.n % (2 * chs)) return true;
        if (!p.open || p.rate != rate || p.channels != chs) {
            if (now() < p.retry) return false;
            close(p);
            p.open = P.open_player(P.ctx, kind, chs, rate, &p.p);
            if (!p.open) { p.retry = now() + 1; return false; }
            p.rate = rate; p.channels = chs;
            af_stream_set_gain(p.p.core, gain);
        }
        int16_t pcm[MAX_PKT / 2];
        if (r.n > sizeof pcm) return true;
        memcpy(pcm, r.p, r.n);
        af_stream_push(p.p.core, pos, pcm, (int)(r.n / (2 * chs)));
        return true;
    }
    void want_capture(bool need, int kind) {
        if (!need) { close(cap); cap.failed = false; cap.retry = 0; }
        else if (!cap.open && now() >= cap.retry) {
            cap.open = P.open_capture(P.ctx, kind, &cap.c);
            cap.failed = !cap.open; cap.quiet = 0;
            if (!cap.open) cap.retry = now() + 2;
        }
    }
    template <class F> void drain(F emit) {
        if (!cap.open) return;
        uint8_t buf[13 + FRAMES * 4];
        int16_t pcm[FRAMES * 2];
        while (af_capture_read(cap.c.core, pcm, FRAMES)) {
            int n = FRAMES * cap.c.channels;
            // stop sending after 1 s of digital silence to save CPU and bandwidth
            cap.quiet = std::any_of(pcm, pcm + n, [](int16_t v) { return v != 0; }) ? 0 : std::min(cap.quiet + 1, 1000);
            if (cap.quiet < 200) {
                memcpy(buf, &cap.pos, 8); memcpy(buf + 8, &cap.c.rate, 4); buf[12] = (uint8_t)cap.c.channels;
                memcpy(buf + 13, pcm, n * 2);
                emit(buf, 13 + n * 2);
            }
            cap.pos += FRAMES;
        }
    }

    // ---- pairing ----
    // commit before revealing public keys, so a man in the middle cannot search for a matching 4-digit code
    void derive_pair(const Id &client, const Id &host, const Key &pkc, const Key &pkh, const Id &nc, const Id &nh, const Key &theirs) {
        Key shared;
        pair.have_key = P.x25519(pair.priv.data(), theirs.data(), shared.data());
        Bytes info; put_name(info, "AudioFlow pair"); put(info, client); put(info, host); put(info, pkc); put(info, pkh);
        Bytes salt; put(salt, nc); put(salt, nh);
        if (pair.have_key) P.hkdf(shared.data(), 32, salt.data(), salt.size(), info.data(), info.size(), pair.key.data());
        Bytes sas; put_name(sas, "AudioFlow code"); put(sas, client); put(sas, host); put(sas, pkc); put(sas, pkh); put(sas, nc); put(sas, nh);
        uint8_t h[32]; P.sha256(sas.data(), sas.size(), h);
        uint32_t v; memcpy(&v, h, 4);
        pair.code = v % 10000;
    }
    void pair_fail(int s) { auto n = pair.name; pair = Pairing(); pair.state = s; pair.name = n; pair.since = now(); }

    void start_pair(const Host &h) {
        pair = Pairing();
        if (!P.x25519_keypair(pair.priv.data(), pair.pub.data())) return;
        P.random(pair.nonce.data(), 16);
        Bytes c; put(c, pair.pub); put(c, pair.nonce);
        P.sha256(c.data(), c.size(), pair.commit.data());
        pair.state = FC_PAIR_REQUESTING; pair.peer = h.id; pair.name = h.name; pair.addr = h.addr; pair.since = now();
        disconnect();
    }

    void host_plain(Type t, Reader r, const sockaddr_in &from) {
        if (t == PROBE) {
            Bytes b; put(b, self); put_name(b, name);
            send_plain(from, ANNOUNCE, b);
        } else if (t == PAIR_REQ) {
            Id id = r.get<Id>(); Key commit = r.get<Key>();
            if (!r.ok) return;
            for (auto &b : blocked) if (b.first == id && now() < b.second) { Bytes x; put(x, id); send_plain(from, PAIR_REJECT, x); return; }
            bool busy = pair.state == FC_PAIR_REQUESTING || pair.state == FC_PAIR_CONFIRM;
            if (busy && !(pair.commit == commit && pair.peer == id)) return; // one request at a time
            if (!busy) {
                pair = Pairing();
                if (!P.x25519_keypair(pair.priv.data(), pair.pub.data())) return;
                P.random(pair.nonce.data(), 16);
                pair.state = FC_PAIR_REQUESTING; pair.peer = id; pair.commit = commit; pair.name = r.name(); pair.addr = from; pair.since = now();
            }
            Bytes b; put(b, self); put(b, commit); put(b, pair.pub); put(b, pair.nonce);
            send_plain(from, PAIR_RSP, b);
        } else if (t == PAIR_REVEAL && pair.state == FC_PAIR_REQUESTING) {
            Id id = r.get<Id>(); Key pk = r.get<Key>(); Id nc = r.get<Id>();
            if (!r.ok || id != pair.peer) return;
            Bytes c; put(c, pk); put(c, nc);
            Key h; P.sha256(c.data(), c.size(), h.data());
            if (h != pair.commit) return;
            derive_pair(id, self, pk, pair.pub, nc, pair.nonce, pk);
            if (!pair.have_key) { pair = Pairing(); return; }
            pair.state = FC_PAIR_CONFIRM; pair.since = now();
        }
    }
    void client_plain(Type t, Reader r, const sockaddr_in &from) {
        if (t == ANNOUNCE) {
            Id id = r.get<Id>();
            if (!r.ok) return;
            Host h{id, r.name(), from, now()};
            for (auto &x : hosts) if (x.id == id) { x = h; return; }
            if (hosts.size() < FC_MAX_HOSTS) hosts.push_back(h);
        } else if (t == PAIR_RSP && pair.state == FC_PAIR_REQUESTING) {
            Id id = r.get<Id>(); Key commit = r.get<Key>(), pk = r.get<Key>(); Id nh = r.get<Id>();
            if (!r.ok || id != pair.peer || commit != pair.commit) return;
            derive_pair(self, id, pair.pub, pk, pair.nonce, nh, pk);
            if (!pair.have_key) { pair_fail(FC_PAIR_REJECTED); return; }
            pair.addr = from; pair.state = FC_PAIR_CONFIRM; pair.since = now(); // accept only one response from the host
            put(pair.reply, self); put(pair.reply, pair.pub); put(pair.reply, pair.nonce);
            send_plain(from, PAIR_REVEAL, pair.reply);
            connect({pair.peer, pair.name, from, now()}, pair.key);
        } else if (t == PAIR_REJECT && (pair.state == FC_PAIR_CONFIRM || pair.state == FC_PAIR_REQUESTING)) {
            if (r.get<Id>() == self && r.ok && from.sin_addr.s_addr == pair.addr.sin_addr.s_addr) { disconnect(); pair_fail(FC_PAIR_REJECTED); }
        }
    }

    // ---- host ----
    float gain_of(const Id &id) { for (auto &g : gains) if (g.first == id) return g.second; return 1; }
    void drop(size_t i, bool bye) {
        auto &s = *sessions[i];
        if (bye && s.verified) send_sealed(s.addr, s.ch, BYE, {});
        close(s.player);
        sessions.erase(sessions.begin() + i);
    }
    void host_mic_update() {
        bool need = share_mic && std::any_of(sessions.begin(), sessions.end(), [](auto &s) { return s->verified && s->wants_mic; });
        want_capture(need, FC_MIC);
    }
    void host_sealed(const uint8_t *d, size_t n, const sockaddr_in &from) {
        // a reconnecting receiver may reuse its port, so an old and a new session may briefly share an address
        Type t = (Type)d[3]; size_t i = 0; int len = -1;
        for (; i < sessions.size(); i++)
            if (same(sessions[i]->addr, from) && (len = sessions[i]->ch.open(d, n, plain)) >= 0) break;
        if (len < 0 && t == HELLO && sessions.size() < FC_MAX_CLIENTS)
            for (auto &p : peers) {
                auto s = std::make_unique<Session>(from, P, p);
                if ((len = s->ch.open(d, n, plain)) >= 0) { i = sessions.size(); sessions.push_back(std::move(s)); break; }
            }
        if (len < 0 || i >= sessions.size()) return;
        Session &s = *sessions[i];
        Reader r{plain, (size_t)len};
        if (t == HELLO) {
            Id c = r.get<Id>(); double time = r.get<double>(); uint8_t flags = r.get<uint8_t>();
            if (!r.ok) return;
            if (c == s.challenge) { // echoes our random challenge, so it is not a replay
                s.wants_mic = flags & 1; s.name = r.name(); s.seen = now();
                bool fresh = !s.verified;
                s.verified = s.ch.locked = true;
                Session *keep = &s;
                if (fresh) for (size_t k = sessions.size(); k-- > 0;) // sessions left over from before the peer restarted
                    if (sessions[k].get() != keep && sessions[k]->peer == keep->peer) drop(k, false);
                host_mic_update();
                welcome(*keep, time);
            } else welcome(s, time);
        } else if (!s.verified) return;
        else if (t == SPEAKER) { s.seen = now(); if (share_speaker) play(s.player, FC_SPEAKER, plain, len, gain_of(s.peer)); }
        else if (t == BYE) { drop(i, false); host_mic_update(); }
    }
    void welcome(Session &s, double time) {
        Bytes b; put(b, s.ch.peer_sid); put(b, s.challenge); put(b, time);
        put(b, (uint8_t)((share_mic ? 1 : 0) | (share_speaker ? 2 : 0))); put_name(b, name);
        send_sealed(s.addr, s.ch, WELCOME, b);
    }

    // ---- receiver ----
    void connect(const Host &h, const Key &k) {
        disconnect();
        ch = std::make_unique<Channel>(P, k);
        host_id = h.id; host_addr = h.addr; host_name = h.name; challenge = Id{}; seen = now();
        hello();
    }
    void disconnect() {
        if (connected && ch) send_sealed(host_addr, *ch, BYE, {});
        ch.reset(); connected = false; host_mic = host_speaker = false; out_missing = false;
        close(mic_out); close(cap);
    }
    void hello() {
        if (!ch) return;
        Bytes b; put(b, challenge); put(b, now()); put(b, (uint8_t)(share_mic ? 1 : 0)); put_name(b, name);
        send_sealed(host_addr, *ch, HELLO, b);
        last_hello = now();
    }
    void client_speaker_update() { want_capture(connected && share_speaker && host_speaker, FC_SPEAKER); }
    void client_sealed(const uint8_t *d, size_t n, const sockaddr_in &from) {
        if (!ch || !same(from, host_addr)) return;
        int len = ch->open(d, n, plain);
        if (len < 0) return;
        Reader r{plain, (size_t)len};
        Type t = (Type)d[3];
        if (t == WELCOME) {
            Id mine = r.get<Id>(), c = r.get<Id>(); double time = r.get<double>(); uint8_t f = r.get<uint8_t>();
            if (!r.ok || mine != ch->sid) return;
            ch->locked = true; seen = now(); challenge = c;
            double s = seen - time; rtt = connected ? rtt * 0.8 + s * 0.2 : s;
            host_name = r.name(); host_mic = f & 1; host_speaker = f & 2;
            if (!connected) {
                connected = true;
                if (pair.state == FC_PAIR_CONFIRM && pair.peer == host_id) { // the host clicked Allow
                    add_peer({host_id, pair.key, host_name});
                    pair = Pairing();
                }
                hello();
            }
            if (!host_mic) close(mic_out);
            client_speaker_update();
        } else if (!connected) return;
        else if (t == MIC) { seen = now(); if (share_mic) out_missing = !play(mic_out, FC_MIC, plain, len, 1); }
        else if (t == BYE) { connected = false; disconnect(); }
    }

    // ---- main loop ----
    void receive() {
        for (int k = 0; k < 64; k++) {
            sockaddr_in from{}; socklen_t fl = sizeof from;
            int n = (int)recvfrom(sock, (char *)rx, sizeof rx, 0, (sockaddr *)&from, &fl);
            if (n < 0) return;
            if (n < 4 || rx[0] != 0xAF || rx[1] != 0x10 || rx[2] != 2) continue;
            if (rx[3] >= PROBE) {
                Reader r{rx + 4, (size_t)n - 4};
                if (role == FC_HOST) host_plain((Type)rx[3], r, from); else client_plain((Type)rx[3], r, from);
            } else if (role == FC_HOST) host_sealed(rx, n, from);
            else client_sealed(rx, n, from);
        }
    }
    void housekeep() {
        double t = now();
        if (sock == INVALID_SOCKET) open_socket();
        if (pair.state == FC_PAIR_CONFIRM && t - pair.since > PAIR_TTL) { if (role == FC_CLIENT) disconnect(); pair_fail(FC_PAIR_TIMEOUT); }
        if (pair.state == FC_PAIR_REQUESTING && t - pair.since > (role == FC_HOST ? 5 : 15)) pair_fail(role == FC_HOST ? FC_PAIR_NONE : FC_PAIR_TIMEOUT);
        if (role == FC_HOST) {
            for (size_t i = sessions.size(); i-- > 0;) if (t - sessions[i]->seen > 5) drop(i, false);
            for (auto &s : sessions) if (s->verified) last_client = t;
            host_mic_update();
            return;
        }
        hosts.erase(std::remove_if(hosts.begin(), hosts.end(), [&](auto &h) { return t - h.seen > 8; }), hosts.end());
        if (!connected && t - last_probe > 1) {
            last_probe = t;
            Bytes b; put(b, self); put_name(b, name);
            for (auto &a : probe_targets()) send_plain(a, PROBE, b);
        }
        if (pair.state == FC_PAIR_REQUESTING) {
            Bytes b; put(b, self); put(b, pair.commit); put_name(b, name);
            send_plain(pair.addr, PAIR_REQ, b);
        } else if (pair.state == FC_PAIR_CONFIRM) {
            send_plain(pair.addr, PAIR_REVEAL, pair.reply);
            hello(); // the host does not answer until Allow is clicked
        } else if (ch) {
            if (t - seen > 3) { connected = false; disconnect(); }
            else if (t - last_hello > (connected ? 1 : 0.2)) hello();
        } else {
            std::vector<Host> known;
            for (auto &h : hosts) if (find_peer(h.id)) known.push_back(h);
            if (!known.empty()) { auto h = known[next_host++ % known.size()]; connect(h, find_peer(h.id)->key); }
            // never paired and exactly one host on the LAN: ask once, after 1.5 s to make sure there is no other host
            else if (peers.empty() && !asked && pair.state == FC_PAIR_NONE && hosts.size() == 1 && t - started > 1.5) { asked = true; start_pair(hosts[0]); }
        }
        client_speaker_update();
    }
    void run() {
#ifdef _WIN32
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        timeBeginPeriod(1);
#elif defined(__APPLE__)
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
        started = now();
        for (;;) {
            int wait; SOCKET fd;
            {
                std::lock_guard<std::mutex> l(mu);
                if (stopping) break;
                if (sock != INVALID_SOCKET) receive();
                if (now() >= next_tick) { housekeep(); next_tick = now() + 0.25; }
                if (role == FC_HOST) drain([&](const uint8_t *d, size_t n) {
                    for (auto &s : sessions) if (s->verified && s->wants_mic) send_raw(s->addr, tx, s->ch.seal(MIC, d, n, tx));
                });
                else drain([&](const uint8_t *d, size_t n) { if (ch) send_raw(host_addr, tx, ch->seal(SPEAKER, d, n, tx)); });
                wait = cap.open ? 5 : std::max(1, (int)((next_tick - now()) * 1000) + 1);
                fd = sock;
            }
            if (fd == INVALID_SOCKET) { std::this_thread::sleep_for(std::chrono::milliseconds(wait)); continue; }
            pollfd p{}; p.fd = fd; p.events = POLLIN;
            poll(&p, 1, wait);
        }
        std::lock_guard<std::mutex> l(mu);
        while (!sessions.empty()) drop(sessions.size() - 1, true);
        disconnect();
        close(cap);
        if (sock != INVALID_SOCKET) closesocket(sock);
#ifdef _WIN32
        timeEndPeriod(1);
#endif
    }
};

using Lock = std::lock_guard<std::mutex>;
static Id make_id(const uint8_t *p) { Id i; memcpy(i.data(), p, 16); return i; }

fc_engine *fc_start(const fc_config *c, const fc_platform *p) {
#ifdef _WIN32
    WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
#endif
    auto e = new fc_engine();
    e->P = *p; e->role = c->role; e->port = c->port; e->name = c->name; e->path = c->state_path;
    e->manual = c->manual_host ? c->manual_host : ""; e->broadcast = c->broadcast;
    e->share_mic = c->mic; e->share_speaker = c->speaker;
    if (c->idle_sleep_s > 0) e->idle_sleep = c->idle_sleep_s;
    e->load();
    e->th = std::thread([e] { e->run(); });
    return e;
}
void fc_stop(fc_engine *e) {
    if (!e) return;
    { Lock l(e->mu); e->stopping = true; }
    e->th.join();
    delete e;
}
void fc_set_share(fc_engine *e, bool mic, bool speaker) {
    Lock l(e->mu);
    e->share_mic = mic; e->share_speaker = speaker;
    if (e->role == FC_HOST) {
        if (!speaker) for (auto &s : e->sessions) e->close(s->player);
        e->host_mic_update();
        for (auto &s : e->sessions) if (s->verified) e->welcome(*s, now()); // tell receivers right away
    } else {
        if (!mic) { e->close(e->mic_out); e->out_missing = false; }
        if (e->connected) e->hello();
        e->client_speaker_update();
    }
}
void fc_set_gain(fc_engine *e, const uint8_t id[16], float g) {
    Lock l(e->mu); Id i = make_id(id);
    e->gains.erase(std::remove_if(e->gains.begin(), e->gains.end(), [&](auto &x) { return x.first == i; }), e->gains.end());
    e->gains.push_back({i, g});
    for (auto &s : e->sessions) if (s->peer == i && s->player.open) af_stream_set_gain(s->player.p.core, g);
}
void fc_reopen_audio(fc_engine *e) {
    Lock l(e->mu);
    e->close(e->cap); e->cap.retry = 0;
    e->close(e->mic_out); e->mic_out.retry = 0;
    for (auto &s : e->sessions) { e->close(s->player); s->player.retry = 0; }
    e->next_tick = 0;
}
void fc_get_status(fc_engine *e, fc_status *o) {
    Lock l(e->mu);
    *o = fc_status{};
    snprintf(o->error, sizeof o->error, "%s", e->error.c_str());
    o->pair_state = e->pair.state; o->pair_code = e->pair.code; copy_name(o->pair_name, e->pair.name);
    for (auto &s : e->sessions) if (s->verified && o->n_clients < FC_MAX_CLIENTS) {
        auto &c = o->clients[o->n_clients++];
        memcpy(c.id, s->peer.data(), 16); copy_name(c.name, s->name);
        c.has_speaker = s->player.open;
        if (c.has_speaker) c.speaker = af_stream_stats(s->player.p.core);
    }
    bool host = e->role == FC_HOST;
    o->keep_awake = host ? o->n_clients > 0 || now() - e->last_client < e->idle_sleep : e->connected;
    o->mic_live = host && e->cap.open; o->mic_failed = host && e->cap.failed;
    if (o->mic_live) o->mic_peak = af_capture_take_peak(e->cap.c.core);
    o->connected = e->connected; copy_name(o->host_name, e->host_name); o->rtt_ms = e->rtt * 1000;
    o->host_mic = e->host_mic; o->host_speaker = e->host_speaker;
    o->has_mic = e->mic_out.open; o->mic_out_missing = e->out_missing;
    if (o->has_mic) o->mic = af_stream_stats(e->mic_out.p.core);
    o->speaker_live = !host && e->cap.open; o->speaker_failed = !host && e->cap.failed;
    for (auto &h : e->hosts) {
        auto &x = o->hosts[o->n_hosts++];
        memcpy(x.id, h.id.data(), 16); copy_name(x.name, h.name); x.paired = e->find_peer(h.id) != nullptr;
    }
}
void fc_pair(fc_engine *e, const uint8_t id[16]) {
    Lock l(e->mu);
    for (auto &h : e->hosts) if (h.id == make_id(id)) { e->asked = true; e->start_pair(h); e->next_tick = 0; return; }
}
void fc_pair_answer(fc_engine *e, bool allow) {
    Lock l(e->mu);
    if (e->role != FC_HOST || e->pair.state != FC_PAIR_CONFIRM) return;
    if (allow) e->add_peer({e->pair.peer, e->pair.key, e->pair.name});
    else {
        e->blocked.push_back({e->pair.peer, now() + 30}); // no more prompts for 30 s
        if (e->blocked.size() > 64) e->blocked.erase(e->blocked.begin());
        Bytes b; put(b, e->pair.peer); e->send_plain(e->pair.addr, PAIR_REJECT, b);
    }
    e->pair = Pairing();
}
void fc_pair_cancel(fc_engine *e) {
    Lock l(e->mu);
    if (e->pair.state == FC_PAIR_CONFIRM && e->role == FC_CLIENT) e->disconnect();
    e->pair = Pairing(); e->asked = true;
}
int fc_peers(fc_engine *e, fc_host_info *o, int max) {
    Lock l(e->mu); int n = 0;
    for (auto &p : e->peers) if (n < max) { memcpy(o[n].id, p.id.data(), 16); copy_name(o[n].name, p.name); o[n++].paired = true; }
    return n;
}
void fc_forget(fc_engine *e, const uint8_t id[16]) {
    Lock l(e->mu); Id i = make_id(id);
    e->peers.erase(std::remove_if(e->peers.begin(), e->peers.end(), [&](auto &p) { return p.id == i; }), e->peers.end());
    e->save();
    for (size_t k = e->sessions.size(); k-- > 0;) if (e->sessions[k]->peer == i) e->drop(k, true);
    if (e->role == FC_CLIENT && e->host_id == i) { e->disconnect(); e->asked = true; }
}

// Standard test vectors, so both platforms' crypto agrees (RFC 7748 / 5869 / 8439)
bool fc_check_crypto(const fc_platform *P) {
    auto H = [](const char *s) { Bytes b(strlen(s) / 2); fc_engine::hex(s, b.data(), b.size()); return b; };
    uint8_t out[32];
    auto priv = H("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a");
    auto pub = H("de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f");
    if (!P->x25519(priv.data(), pub.data(), out) || memcmp(out, H("4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742").data(), 32)) return false;
    Bytes ikm(22, 0x0b); auto salt = H("000102030405060708090a0b0c"), info = H("f0f1f2f3f4f5f6f7f8f9");
    P->hkdf(ikm.data(), 22, salt.data(), 13, info.data(), 10, out);
    if (memcmp(out, H("3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf").data(), 32)) return false;
    P->sha256((const uint8_t *)"abc", 3, out);
    if (memcmp(out, H("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad").data(), 32)) return false;
    Bytes key(32); for (int i = 0; i < 32; i++) key[i] = (uint8_t)(0x80 + i);
    auto nn = H("070000004041424344454647"), aad = H("50515253c0c1c2c3c4c5c6c7");
    const char *msg = "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";
    size_t n = strlen(msg); Bytes c(n + 16), m(n);
    if (!P->seal(key.data(), nn.data(), aad.data(), 12, (const uint8_t *)msg, n, c.data())) return false;
    if (memcmp(&c[n], H("1ae10b594f09e26a7e902ecbd0600691").data(), 16)) return false;
    if (!P->open(key.data(), nn.data(), aad.data(), 12, c.data(), c.size(), m.data()) || memcmp(m.data(), msg, n)) return false;
    c[5] ^= 1;
    if (P->open(key.data(), nn.data(), aad.data(), 12, c.data(), c.size(), m.data())) return false;
    uint8_t a[32], A[32], b[32], B[32], s1[32], s2[32];
    return P->x25519_keypair(a, A) && P->x25519_keypair(b, B) && P->x25519(a, B, s1) && P->x25519(b, A, s2) && !memcmp(s1, s2, 32);
}
