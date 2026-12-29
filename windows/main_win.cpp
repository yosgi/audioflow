// Tray app with the same features as the Mac menu, as host or receiver.
#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <cstdio>
#include <string>
#include <vector>
#include "audio_win.h"

static const wchar_t *KEY = L"Software\\AudioFlow", *RUN = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
enum { WM_TRAY = WM_APP + 1, ID_MIC = 1, ID_SPK, ID_MUTE, ID_AUTO, ID_HOST, ID_CLIENT, ID_ROLE, ID_QUIT, ID_LANG, ID_PAIR = 100, ID_FORGET = 200, ID_VOL = 1000 };

static HWND wnd; static NOTIFYICONDATAW tray; static fc_engine *engine; static fc_status st;
static int zh, role, mic = 1, spk = 1, mute = 1; static bool asking; static std::wstring devs; static UINT taskbar;
static fc_host_info peers[32];

static const wchar_t *T(const wchar_t *en, const wchar_t *cn) { return zh ? cn : en; }
static DWORD get(const wchar_t *n, DWORD d) { DWORD v = d, s = sizeof v; RegGetValueW(HKEY_CURRENT_USER, KEY, n, RRF_RT_REG_DWORD, nullptr, &v, &s); return v; }
static void put(const wchar_t *n, DWORD v) { RegSetKeyValueW(HKEY_CURRENT_USER, KEY, n, REG_DWORD, &v, sizeof v); }
static std::wstring W(const char *s) { int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0); std::wstring w(n, 0); MultiByteToWideChar(CP_UTF8, 0, s, -1, &w[0], n); w.resize(n - 1); return w; }
static std::string U(const wchar_t *s) { int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr); std::string u(n, 0); WideCharToMultiByte(CP_UTF8, 0, s, -1, &u[0], n, nullptr, nullptr); u.resize(n - 1); return u; }
static std::wstring hex(const uint8_t *id) { wchar_t b[33]; for (int i = 0; i < 16; i++) swprintf(b + i * 2, 3, L"%02x", id[i]); return b; }
static bool auto_on() { return RegGetValueW(HKEY_CURRENT_USER, RUN, L"AudioFlow", RRF_RT_REG_SZ, nullptr, nullptr, nullptr) == ERROR_SUCCESS; }

static void restart() {
    fc_stop(engine); engine = nullptr; st = fc_status{};
    if (role && (mic || spk)) {
        PWSTR dir = nullptr; wchar_t name[64]; DWORD n = 64;
        if (SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &dir) != S_OK) return;
        std::wstring d = std::wstring(dir) + L"\\AudioFlow"; CoTaskMemFree(dir);
        CreateDirectoryW(d.c_str(), nullptr);
        if (!GetComputerNameW(name, &n)) wcscpy(name, L"Windows");
        std::string nm = U(name), path = U((d + L"\\state").c_str());
        fc_platform p{}; fill_crypto(&p); fill_audio(&p);
        fc_config c{}; c.role = role; c.port = FC_PORT; c.name = nm.c_str(); c.state_path = path.c_str();
        c.broadcast = true; c.mic = mic; c.speaker = spk;
        engine = fc_start(&c, &p);
        int k = fc_peers(engine, peers, 32);
        for (int i = 0; i < k; i++) fc_set_gain(engine, peers[i].id, get(hex(peers[i].id).c_str(), 100) / 100.0f);
    } else SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
}

static std::wstring status_text() {
    wchar_t b[256];
    if (!role) return T(L"What is this computer?", L"这台电脑是哪一种？");
    if (!engine) return T(L"Sharing stopped", L"已停止分享");
    if (st.error[0]) return W(st.error);
    if (role == FC_HOST) { if (!st.n_clients) return T(L"Waiting for receivers", L"等待接收端连接"); swprintf(b, 256, T(L"%d connected", L"已连接 %d 台"), st.n_clients); return b; }
    if (st.connected) return T(L"Connected to ", L"已连接：") + W(st.host_name);
    std::wstring n = W(st.pair_name);
    switch (st.pair_state) {
    case FC_PAIR_REQUESTING: return T(L"Asking ", L"正在请求 ") + n + L"…";
    case FC_PAIR_CONFIRM: swprintf(b, 256, T(L"Click Allow on %ls (code %04d)", L"请在“%ls”上点“允许”（校验数字 %04d）"), n.c_str(), st.pair_code); return b;
    case FC_PAIR_REJECTED: return n + T(L" declined", L" 拒绝了请求");
    case FC_PAIR_TIMEOUT: return n + T(L" did not respond", L" 没有回应");
    }
    return st.n_hosts ? T(L"Host found, please choose", L"找到主机，请选择") : T(L"Looking for a host…", L"正在查找主机…");
}

static void ask_pair() {
    if (asking || role != FC_HOST || st.pair_state != FC_PAIR_CONFIRM) return;
    asking = true;
    wchar_t t[512];
    swprintf(t, 512, T(L"Allow %ls to use this PC's microphone and speakers?\n\nCode: %04d (you can compare it with the code in the other computer's menu; optional)", L"允许“%ls”使用这台电脑的麦克风和音响？\n\n校验数字：%04d（可以和对方菜单里的数字对照，不对照也能用）"), W(st.pair_name).c_str(), st.pair_code);
    bool ok = MessageBoxW(wnd, t, L"AudioFlow", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2 | MB_TOPMOST | MB_SETFOREGROUND) == IDYES;
    if (engine) fc_pair_answer(engine, ok);
    asking = false;
}

static void tick() {
    if (engine) fc_get_status(engine, &st);
    auto now = default_device_ids();
    if (now != devs) { if (engine && !devs.empty()) fc_reopen_audio(engine); devs = now; }
    bool awake = engine && (role == FC_HOST || st.connected);
    SetThreadExecutionState(ES_CONTINUOUS | (awake ? ES_SYSTEM_REQUIRED : 0));
    std::wstring s = L"AudioFlow: " + status_text();
    if (s.size() > 127) s.resize(127);
    if (s != tray.szTip) { wcscpy(tray.szTip, s.c_str()); Shell_NotifyIconW(NIM_MODIFY, &tray); }
    ask_pair();
}

static void show_menu() {
    if (engine) fc_get_status(engine, &st);
    HMENU m = CreatePopupMenu();
    auto add = [&](UINT id, const std::wstring &t, bool on = false, bool enabled = true) {
        std::wstring e; for (auto c : t) { e += c; if (c == L'&') e += c; } // & would become a keyboard shortcut
        AppendMenuW(m, MF_STRING | (on ? MF_CHECKED : 0) | (enabled ? 0 : MF_GRAYED), id, e.c_str());
    };
    auto sep = [&] { AppendMenuW(m, MF_SEPARATOR, 0, nullptr); };
    add(0, status_text(), false, false); sep();
    if (!role) { add(ID_HOST, T(L"Host: the mic and speakers are plugged in here", L"主机：麦克风和音响插在这台上")); add(ID_CLIENT, T(L"Receiver: use the host's mic and speakers", L"接收端：借用主机的麦克风和音响")); }
    else {
        bool h = role == FC_HOST;
        add(ID_MIC, h ? T(L"Share Microphone", L"分享麦克风") : T(L"Use Host Microphone", L"使用主机的麦克风"), mic);
        add(ID_SPK, h ? T(L"Share Speakers", L"分享音响") : T(L"Play Audio on Host Speakers", L"声音送到主机的音响"), spk);
        if (!h) {
            add(ID_MUTE, T(L"Mute This PC While Sending", L"送出时本机静音"), mute);
            if (mic && !has_virtual_cable()) add(0, T(L"VB-CABLE virtual audio driver is not installed", L"还没安装 VB-CABLE 虚拟声卡"), false, false);
            if (st.connected && mic && !st.host_mic) add(0, T(L"The host is not sharing its microphone", L"主机没有分享麦克风"), false, false);
            if (st.connected && spk && !st.host_speaker) add(0, T(L"The host is not sharing its speakers", L"主机没有分享音响"), false, false);
            if (st.has_mic) { wchar_t b[128]; swprintf(b, 128, T(L"Round trip %.0f ms · Buffer %.0f ms · Dropouts %llu", L"往返 %.0f ms · 缓冲 %.0f ms · 断流 %llu 次"), st.rtt_ms, st.mic.buffered_ms, (unsigned long long)st.mic.underruns); add(0, b, false, false); }
            for (int i = 0; i < st.n_hosts; i++) if (!st.hosts[i].paired) add(ID_PAIR + i, T(L"Connect to ", L"连接 ") + W(st.hosts[i].name));
        } else {
            if (st.mic_failed) add(0, T(L"Cannot open the microphone. Check the connection and permission", L"麦克风打不开，请检查连接和麦克风权限"), false, false);
            for (int i = 0; i < st.n_clients; i++) {
                HMENU v = CreatePopupMenu(); DWORD cur = get(hex(st.clients[i].id).c_str(), 100);
                for (int p = 100; p >= 0; p -= 10) AppendMenuW(v, MF_STRING | (cur == (DWORD)p ? MF_CHECKED : 0), ID_VOL + i * 16 + p / 10, (std::to_wstring(p) + L"%").c_str());
                AppendMenuW(m, MF_POPUP, (UINT_PTR)v, (W(st.clients[i].name) + T(L" volume", L" 音量")).c_str());
            }
        }
        int k = engine ? fc_peers(engine, peers, 32) : 0;
        if (k) {
            HMENU f = CreatePopupMenu();
            for (int i = 0; i < k; i++) AppendMenuW(f, MF_STRING, ID_FORGET + i, (T(L"Remove ", L"移除 ") + W(peers[i].name)).c_str());
            sep(); AppendMenuW(m, MF_POPUP, (UINT_PTR)f, T(L"Paired Computers", L"已配对的电脑"));
        }
    }
    sep(); add(ID_AUTO, T(L"Launch at Startup", L"开机启动"), auto_on());
    add(ID_LANG, zh ? L"Switch to English" : L"切换到中文");
    if (role) add(ID_ROLE, T(L"Change Role", L"更换角色"));
    add(ID_QUIT, T(L"Quit AudioFlow", L"退出 AudioFlow"));
    POINT p; GetCursorPos(&p); SetForegroundWindow(wnd);
    int id = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, wnd, nullptr);
    PostMessageW(wnd, WM_NULL, 0, 0); DestroyMenu(m);

    auto share = [&] { put(L"mic", mic); put(L"speaker", spk); if (engine && (mic || spk)) fc_set_share(engine, mic, spk); else restart(); };
    if (id == ID_MIC) { mic = !mic; share(); }
    else if (id == ID_SPK) { spk = !spk; share(); }
    else if (id == ID_MUTE) { mute = !mute; put(L"mute", mute); set_mute_local(mute); }
    else if (id == ID_HOST || id == ID_CLIENT || id == ID_ROLE) { role = id == ID_ROLE ? 0 : id == ID_HOST ? FC_HOST : FC_CLIENT; put(L"role", role); restart(); }
    else if (id == ID_AUTO) {
        if (auto_on()) RegDeleteKeyValueW(HKEY_CURRENT_USER, RUN, L"AudioFlow");
        else { wchar_t e[MAX_PATH]; GetModuleFileNameW(nullptr, e, MAX_PATH); std::wstring q = L"\"" + std::wstring(e) + L"\""; RegSetKeyValueW(HKEY_CURRENT_USER, RUN, L"AudioFlow", REG_SZ, q.c_str(), (DWORD)((q.size() + 1) * 2)); }
    }
    else if (id == ID_LANG) { zh = !zh; put(L"chinese", zh); tick(); }
    else if (id == ID_QUIT) DestroyWindow(wnd);
    else if (id >= ID_VOL && engine) { int i = (id - ID_VOL) / 16, v = (id - ID_VOL) % 16 * 10; if (i < st.n_clients) { put(hex(st.clients[i].id).c_str(), v); fc_set_gain(engine, st.clients[i].id, v / 100.0f); } }
    else if (id >= ID_FORGET && id < ID_FORGET + 32 && engine) { if (MessageBoxW(wnd, T(L"It disconnects right away and must be paired again to reconnect.", L"移除后会立即断开，以后要用需要重新配对。"), L"AudioFlow", MB_OKCANCEL) == IDOK && engine) fc_forget(engine, peers[id - ID_FORGET].id); }
    else if (id >= ID_PAIR && id < ID_PAIR + FC_MAX_HOSTS && engine) fc_pair(engine, st.hosts[id - ID_PAIR].id);
}

static LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_TRAY && (LOWORD(l) == WM_LBUTTONUP || LOWORD(l) == WM_RBUTTONUP)) { if (!asking) show_menu(); return 0; }
    if (msg == WM_TIMER) { tick(); return 0; }
    if (msg == WM_POWERBROADCAST && w == PBT_APMRESUMEAUTOMATIC) { restart(); return TRUE; }
    if (msg == WM_ENDSESSION && w) { fc_stop(engine); engine = nullptr; return 0; }
    if (msg == WM_DESTROY) { Shell_NotifyIconW(NIM_DELETE, &tray); fc_stop(engine); engine = nullptr; PostQuitMessage(0); return 0; }
    if (taskbar && msg == taskbar) { Shell_NotifyIconW(NIM_ADD, &tray); return 0; } // Explorer restarted
    return DefWindowProcW(h, msg, w, l);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR cmd, int) {
    if (wcsstr(cmd, L"--selftest")) {
        fc_platform p{}; fill_crypto(&p); bool ok = fc_check_crypto(&p);
        MessageBoxW(nullptr, ok ? T(L"Crypto self-test passed", L"加密自测通过") : T(L"Crypto self-test FAILED", L"加密自测失败"), L"AudioFlow", MB_OK); return ok ? 0 : 1;
    }
    CreateMutexW(nullptr, TRUE, L"Local\\AudioFlow");
    if (GetLastError() == ERROR_ALREADY_EXISTS) { // already running: open its menu instead
        AllowSetForegroundWindow(ASFW_ANY);
        if (HWND w = FindWindowW(L"AudioFlow", nullptr)) PostMessageW(w, WM_TRAY, 0, WM_LBUTTONUP);
        return 0;
    }
    zh = get(L"chinese", 0); role = get(L"role", 0); mic = get(L"mic", 1); spk = get(L"speaker", 1); mute = get(L"mute", 1); set_mute_local(mute);
    WNDCLASSW c{}; c.lpfnWndProc = proc; c.hInstance = inst; c.lpszClassName = L"AudioFlow"; RegisterClassW(&c);
    wnd = CreateWindowW(L"AudioFlow", L"AudioFlow", 0, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
    taskbar = RegisterWindowMessageW(L"TaskbarCreated");
    tray.cbSize = sizeof tray; tray.hWnd = wnd; tray.uID = 1; tray.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP; tray.uCallbackMessage = WM_TRAY;
    SHSTOCKICONINFO ic{}; ic.cbSize = sizeof ic;
    tray.hIcon = SUCCEEDED(SHGetStockIconInfo(SIID_AUDIOFILES, SHGSI_ICON | SHGSI_SMALLICON, &ic)) ? ic.hIcon : LoadIconW(nullptr, (LPCWSTR)IDI_APPLICATION);
    wcscpy(tray.szTip, L"AudioFlow"); Shell_NotifyIconW(NIM_ADD, &tray);
    if (!role) { // first run: there is no window, so point at the tray icon
        NOTIFYICONDATAW n = tray; n.uFlags = NIF_INFO; n.dwInfoFlags = NIIF_INFO;
        wcscpy(n.szInfoTitle, L"AudioFlow is running");
        wcscpy(n.szInfo, L"Click its icon in the taskbar corner (it may be under ^) to set it up.");
        Shell_NotifyIconW(NIM_MODIFY, &n);
    }
    restart(); SetTimer(wnd, 1, 1000, nullptr);
    MSG m; while (GetMessageW(&m, nullptr, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    return 0;
}
