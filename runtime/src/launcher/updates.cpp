// SuperWonders Update (launcher/updates.h): the launcher's UPDATES page, the check, and the install. After Savage Wind's SW
// Update (github.com/Revivedx/SavageWindRecomp, MIT: runtime/platform/windows_update.c, runtime/post_update.c), with its
// plain logic ported as launcher/update_core.c and its SHA-256 / P-256 as launcher/update_crypto.c.
//
// What it does, and the only things it does:
//   - asks GitHub for the list of releases of the repository in update.ini (next to the program) and picks the newest
//     one newer than this copy (VERSION) with this platform's file: SuperWonders-v<version>-Windows-x64.zip,
//     SuperWonders-v<version>-Linux-x64.AppImage (the Linux release; a portable SuperWonders-v<version>-Linux-x64.tar.gz
//     updates as Windows does). Pre-releases only for a copy that is one.
//   - an AppImage is replaced as one file, in place (launcher/update_appimage.c, Savage Wind's): downloaded next to
//     it, checked, started once (--update-health), swapped in, the old one kept as <file>.old until the next start.
//   - downloads it and checks it against the SHA-256 GitHub publishes for it (required), and against its .sig when a
//     release key is set: the repository owner's public key, in update.ini (pubkey=) or built in
//     (SUPERWONDERS_UPDATE_PUBKEY). ECDSA P-256, X then Y in hex: tools/sign_update.py --public. With a key, a release
//     without a .sig, or with one that doesn't check out, is never installed; without one, the SHA-256 alone.
//     docs/RELEASES.md says how an owner makes the key and signs releases.
//   - unpacks it to update/staging with the system's tar, and checks every file against the release's file list
//     (superwonders-manifest.txt: size, SHA-256, a safe relative path)
//   - moves the old files to update/backup and the new ones into place, keeping a journal: if anything fails, or the
//     install is cut off, the files go back as they were (at once, or at the next start)
//   - starts the new version's launcher, which builds the game code again if the new game-build kit needs it
// It never touches anything the old and new file lists don't name: the data folder (saves, settings, the game code
// built from the player's files), mods, and anything else a player keeps here are left alone.
//
// Off when there is no repository in update.ini (the default: nothing is published yet), and when a launcher installed
// this copy and updates it (update_core.c uc_launcher_installed, SUPERWONDERS_MANAGED=<name>, RETCOMM_HOME).
//
// Test hooks: SUPERWONDERS_UPDATE_REPO=<owner/name> (instead of update.ini), SUPERWONDERS_UPDATE_API=<base URL> (a local
// mock of api.github.com: tools/mock_release.py; an http URL is allowed only on 127.0.0.1 / localhost, and then the
// downloads may come from there too), SUPERWONDERS_UPDATE_AS=<version> (pretend to be that version),
// SUPERWONDERS_UPDATE_TEST=check|apply (the launcher checks, or checks and installs, at once).
#include "launcher/updates.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#include <winhttp.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <nx/gamelib.h>
#include <nx/runtime.h>

#include "imgui.h"
#include "launcher/update_core.h"
#include "launcher/update_crypto.h"
#if !defined(_WIN32)
#include "launcher/update_appimage.h"
#endif
#include "overlay/option_rows.h"
#include "overlay/overlay.h"
#include "overlay/overlay_ui.h"
#include "platform.h"

namespace fs = std::filesystem;

namespace nx::launcher {

namespace {

namespace rows = overlay::rows;
namespace ui = overlay::ui;

#if defined(_WIN32)
bool appimage() { return false; }
#else
bool appimage() { return appimage_path() != nullptr; }  // (only when $APPIMAGE is this program's own)
#endif
const char* suffix() {
#if defined(_WIN32)
    return "-Windows-x64.zip";
#else
    return appimage() ? "-Linux-x64.AppImage" : "-Linux-x64.tar.gz";
#endif
}

constexpr const char* kManifest = "superwonders-manifest.txt";

fs::path u8(const std::string& s) { return fs::path(reinterpret_cast<const char8_t*>(s.c_str())); }
std::string str(const fs::path& p) {
    auto s = p.u8string();
    return std::string(reinterpret_cast<const char*>(s.data()), s.size());
}
std::string env(const char* n) {
    const char* e = std::getenv(n);
    return e ? e : "";
}
bool read_text(const fs::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

// ---- where things are ----
fs::path prog() { return u8(program_dir()); }
// The download and the journal: next to the program, or in the data folder for an AppImage (its folder is the
// AppImage's read-only mount).
fs::path work() { return appimage() ? u8(plat::data_root()) / "update" : prog() / "update"; }

std::string current_version() {
    std::string v = env("SUPERWONDERS_UPDATE_AS");
    return v.empty() ? NX_VERSION_STRING : v;
}

std::string repo() {
    std::string r = env("SUPERWONDERS_UPDATE_REPO");
    if (!r.empty()) return r;
    std::ifstream f(prog() / "update.ini");
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("repo=", 0) == 0) r = line.substr(5);
    }
    return r;
}

// The repository owner's release key: built in (SUPERWONDERS_UPDATE_PUBKEY), else update.ini's pubkey=. "" when there
// is none (the SHA-256 alone is checked). *bad: update.ini names one that isn't 128 hex digits, and then nothing is
// installed rather than falling back to the checksum alone.
std::string pubkey(bool* bad = nullptr) {
    if (bad) *bad = false;
#ifdef SUPERWONDERS_UPDATE_PUBKEY
    return SUPERWONDERS_UPDATE_PUBKEY;
#else
    std::string k;
    std::ifstream f(prog() / "update.ini");
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("pubkey=", 0) == 0) k = line.substr(7);
    }
    uint8_t raw[64];
    if (!k.empty() && !uc_hex_decode(k.c_str(), raw, 64)) {
        if (bad) *bad = true;
        return {};
    }
    return k;
#endif
}

bool loopback(const std::string& url) {
    for (const char* p : {"http://127.0.0.1:", "http://127.0.0.1/", "http://localhost:", "http://localhost/"})
        if (url.rfind(p, 0) == 0) return true;
    return false;
}

std::string api_base() {
    std::string a = env("SUPERWONDERS_UPDATE_API");
    if (!a.empty() && loopback(a)) return a;
    if (!a.empty()) log("update: SUPERWONDERS_UPDATE_API=%s is not a local address: ignored", a.c_str());
    return "https://api.github.com";
}

// Downloads only from GitHub over HTTPS, or from the local mock when the API is one.
bool allowed_url(const std::string& url) {
    if (loopback(api_base()) && loopback(url)) return true;
    for (const char* p : {"https://github.com/", "https://objects.githubusercontent.com/",
                          "https://release-assets.githubusercontent.com/", "https://api.github.com/"})
        if (url.rfind(p, 0) == 0) return true;
    return false;
}

// ---- a launcher installed this copy? ----
std::string managed_by() {
    std::string m = env("SUPERWONDERS_MANAGED");
    if (!m.empty() && m != "0") return m;
#if defined(_WIN32)
    const fs::path dir = prog();
#else
    const fs::path dir = appimage() ? u8(appimage_path()).parent_path() : prog();
#endif
    const fs::path up = dir.parent_path();
    auto has = [](const char* d, const char* name) {
        std::error_code ec;
        return fs::exists(u8(d) / name, ec);
    };
    std::string retro = env("RETCOMM_HOME");
    if (!retro.empty()) {
        std::string d = str(dir), r = str(u8(retro) / "apps");
        std::replace(d.begin(), d.end(), '\\', '/'), std::replace(r.begin(), r.end(), '\\', '/');
        if (d.rfind(r + "/", 0) == 0) return "Retro Launcher";
    }
    const std::string rl = env("RECOMPLAUNCHER");
    const char* who = uc_launcher_installed(str(dir).c_str(), up == dir ? "" : str(up).c_str(), has, rl.c_str());
    return who ? who : "";
}

// ---- HTTP: GET into a string or a file, with progress ----
#if defined(_WIN32)
std::wstring wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(size_t(std::max(1, n)) - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w;
}

// to: a file, or null for `body`. false: why says what went wrong.
bool http_get(const std::string& url, std::string* body, const fs::path* to, std::atomic<float>* progress,
              uint64_t expect, std::string& why) {
    std::wstring w = wide(url);
    URL_COMPONENTS uc{sizeof uc};
    wchar_t host[256] = {}, path[4096] = {};
    uc.lpszHostName = host, uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path, uc.dwUrlPathLength = 4096;
    if (!WinHttpCrackUrl(w.c_str(), 0, 0, &uc)) return why = "bad address " + url, false;
    HINTERNET s = WinHttpOpen(L"SuperWonders-Update", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                              WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET c = s ? WinHttpConnect(s, host, uc.nPort, 0) : nullptr;
    const bool tls = uc.nScheme == INTERNET_SCHEME_HTTPS;
    HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                         tls ? WINHTTP_FLAG_SECURE : 0)
                    : nullptr;
    DWORD status = 0, size = sizeof status;
    bool ok = r && WinHttpSendRequest(r, L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n",
                                      DWORD(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
              WinHttpReceiveResponse(r, nullptr) &&
              WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                                  &status, &size, WINHTTP_NO_HEADER_INDEX);
    if (!ok) why = "no connection (error " + std::to_string(GetLastError()) + ")";
    else if (status != 200) ok = false, why = "the server answered " + std::to_string(status);
    std::ofstream out;
    if (ok && to) {
        out.open(*to, std::ios::binary | std::ios::trunc);
        if (!out) ok = false, why = "can't write " + str(*to);
    }
    uint64_t got = 0;
    for (DWORD n = 0; ok && WinHttpQueryDataAvailable(r, &n) && n;) {
        std::string chunk(n, '\0');
        DWORD read = 0;
        if (!WinHttpReadData(r, chunk.data(), n, &read)) {
            ok = false, why = "the download was cut off";
            break;
        }
        chunk.resize(read);
        got += read;
        if (to) out.write(chunk.data(), std::streamsize(chunk.size()));
        else body->append(chunk);
        if (progress && expect) *progress = float(double(got) / double(expect));
    }
    for (HINTERNET h : {r, c, s})
        if (h) WinHttpCloseHandle(h);
    return ok;
}

int run_wait(const std::vector<std::string>& args) {
    std::wstring cmd;
    for (const std::string& a : args) cmd += (cmd.empty() ? L"\"" : L" \"") + wide(a) + L"\"";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return -1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess), CloseHandle(pi.hThread);
    return int(code);
}

void start_detached(const std::vector<std::string>& args) {
    std::wstring cmd;
    for (const std::string& a : args) cmd += (cmd.empty() ? L"\"" : L" \"") + wide(a) + L"\"";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, wide(str(prog())).c_str(), &si, &pi))
        CloseHandle(pi.hProcess), CloseHandle(pi.hThread);
}

std::string tar_program() {
    char sys[MAX_PATH] = "C:\\Windows\\System32";
    GetSystemDirectoryA(sys, MAX_PATH);
    return std::string(sys) + "\\tar.exe";  // (Windows 10 and later: bsdtar, which unpacks zips too)
}
#else
int run_wait(const std::vector<std::string>& args) {
    pid_t pid = fork();
    if (pid == 0) {
        std::vector<char*> argv;
        for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    if (pid < 0) return -1;
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

void start_detached(const std::vector<std::string>& args) {
    if (fork() == 0) {
        setsid();
        if (fork() != 0) _exit(0);
        std::vector<char*> argv;
        for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        execv(argv[0], argv.data());
        _exit(127);
    }
}

// The system's curl (as Savage Wind's AppImage updater does): there is no HTTP library in the program.
bool http_get(const std::string& url, std::string* body, const fs::path* to, std::atomic<float>* progress,
              uint64_t expect, std::string& why) {
    const fs::path out = to ? *to : work() / "response.json";
    std::error_code ec;
    fs::create_directories(out.parent_path(), ec);
    std::atomic<bool> done{false};
    std::thread watch([&] {  // progress: the file's size against the size GitHub gave
        while (!done && progress && expect) {
            std::error_code e2;
            const uint64_t n = fs::exists(out, e2) ? fs::file_size(out, e2) : 0;
            *progress = float(double(n) / double(expect));
            usleep(100000);
        }
    });
    const int code = run_wait({"curl", "-fsSL", "--proto", "=https,http", "--max-time", "1800", "-H",
                               "Accept: application/vnd.github+json", "-A", "SuperWonders-Update", "-o", str(out), url});
    done = true;
    watch.join();
    if (code != 0) {
        why = code == 127 || code < 0 ? "curl isn't installed" : "the download failed (curl exit " + std::to_string(code) + ")";
        return false;
    }
    if (body && !read_text(out, *body)) return why = "can't read the answer", false;
    return true;
}

std::string tar_program() { return "tar"; }
#endif

// ---- the state the page shows ----
enum class St { Off, Managed, Idle, Checking, Current, Available, Applying, Restarting, Failed };
struct State {
    std::mutex lock;
    St st = St::Idle;
    std::string message;  // what happened / why
    std::string managed;
    UcRelease rel{};
    std::atomic<float> progress{0};
    std::string step;
    std::thread worker;
    bool auto_check = true;  // launcher.ini update_check
};
State g;

void set(St st, const std::string& msg = "") {
    std::lock_guard lk(g.lock);
    g.st = st, g.message = msg;
    log("update: %s", msg.empty() ? "state changed" : msg.c_str());
}

// ---- the journal: what moved where, so a cut-off install can be undone ----
fs::path journal_path() { return work() / "journal.txt"; }

void undo(const std::vector<std::string>& lines) {
    std::error_code ec;
    for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
        const std::string& l = *it;
        if (l.size() < 3) continue;
        const fs::path rel = u8(l.substr(2));
        if (l[0] == 'n') fs::remove(prog() / rel, ec);                                   // a new file placed: removed
        if (l[0] == 'b') fs::rename(work() / "backup" / rel, prog() / rel, ec);         // an old one moved: put back
    }
}

std::vector<std::string> read_journal() {
    std::vector<std::string> lines;
    std::ifstream f(journal_path());
    for (std::string l; std::getline(f, l);)
        if (!l.empty()) lines.push_back(l);
    return lines;
}

// At start: finish or undo an install (post_update.c in Savage Wind).
void tidy_at_start() {
    std::error_code ec;
#if !defined(_WIN32)
    if (appimage() && appimage_has_old()) {  // (this is the new version, running: the old file goes)
        appimage_remove_old();
        log("update: the update to %s finished; removed the previous AppImage", NX_VERSION_STRING);
    }
#endif
    if (!fs::exists(journal_path(), ec)) return;
    std::vector<std::string> lines = read_journal();
    if (!lines.empty() && lines.back() == "done") {
        fs::remove_all(work(), ec);  // the new version runs: the old files and the download go
        log("update: the update to %s finished; removed the previous version's files", NX_VERSION_STRING);
    } else {
        undo(lines);  // cut off halfway (a crash, a power cut): the previous version back
        fs::remove_all(work(), ec);
        log("update: an update was cut off; the previous version was put back (%zu steps undone)", lines.size());
    }
}

// ---- the check ----
void check_now() {
    const std::string r = repo();
    if (r.empty()) return set(St::Off, "no release repository is set for this build (update.ini)");
    set(St::Checking, "checking " + r);
    std::string json, why;
    const std::string url = api_base() + "/repos/" + r + "/releases?per_page=30";
    if (!http_get(url, &json, nullptr, nullptr, 0, why)) return set(St::Failed, "couldn't check for updates: " + why);
    UcRelease rel{};
    int skipped = 0;
    bool bad_key = false;
    const bool need_sig = !pubkey(&bad_key).empty();
    if (bad_key) return set(St::Failed, "update.ini's pubkey isn't a release key (128 hex digits): no updates until it's fixed");
    switch (uc_pick_release(json.c_str(), current_version().c_str(), suffix(), need_sig, &rel, &skipped)) {
        case UC_PICK_BAD_JSON: return set(St::Failed, "the answer wasn't GitHub's list of releases");
        case UC_PICK_CURRENT:
            return set(St::Current, skipped ? "a newer release has no checksum" + std::string(need_sig ? " or signature" : "") +
                                                  ", so it isn't offered"
                                            : "this is the newest version");
        case UC_PICK_UPDATE: {
            std::lock_guard lk(g.lock);
            g.rel = rel;
        }
            return set(St::Available, std::string("version ") + rel.version + " is available");
    }
}

// ---- the install ----
bool sha256_hex(const fs::path& p, char out[65]) {
    uint8_t h[32];
    if (!uc_sha256_file(str(p).c_str(), h)) return false;
    for (int i = 0; i < 32; i++) std::snprintf(out + 2 * i, 3, "%02x", h[i]);
    return true;
}

bool fail(const std::string& why) {
    set(St::Failed, why);
    // (nothing was swapped yet when this is called before the install: the download and what it unpacked go)
    std::error_code ec;
    if (!fs::exists(journal_path(), ec)) fs::remove_all(work(), ec);
    return false;
}

bool apply_now() {
    UcRelease rel;
    {
        std::lock_guard lk(g.lock);
        rel = g.rel;
    }
#if !defined(_WIN32)
    if (appimage()) {
        if (!allowed_url(rel.zip_url)) return fail("the release's file isn't on GitHub: " + std::string(rel.zip_url));
        std::error_code ec;
        fs::create_directories(work(), ec);
        g.step = "Downloading", g.progress = 0;
        set(St::Applying, std::string("downloading ") + rel.zip_name);
        static volatile float progress;
        progress = 0;
        std::atomic<bool> done{false};
        std::thread follow([&] {
            while (!done) g.progress = progress, plat::sleep_ns(100'000'000);
        });
        UpdateProblem p{};
        const std::string key = pubkey();
        const bool ok = appimage_install(str(work()).c_str(), &rel, key.empty() ? nullptr : key.c_str(), &progress, &p);
        done = true;
        follow.join();
        if (!ok) return fail(std::string(p.title) + ": " + p.what);
        log("update: installed %s over %s (AppImage)", rel.version, NX_VERSION_STRING);
        set(St::Restarting, std::string("installed ") + rel.version + ": restarting");
        return true;
    }
#endif
    std::error_code ec;
    fs::remove_all(work(), ec);
    fs::create_directories(work() / "staging", ec);
    const fs::path archive = work() / rel.zip_name;

    // 1. download, check the checksum (and the signature, when there is a release key)
    g.step = "Downloading", g.progress = 0;
    set(St::Applying, std::string("downloading ") + rel.zip_name);
    if (!allowed_url(rel.zip_url)) return fail("the release's file isn't on GitHub: " + std::string(rel.zip_url));
    std::string why;
    if (!http_get(rel.zip_url, nullptr, &archive, &g.progress, rel.zip_size, why)) return fail("download: " + why);
    g.step = "Checking", g.progress = 1;
    char hex[65];
    if (!sha256_hex(archive, hex) || std::strcmp(hex, rel.digest) != 0)
        return fail("the download doesn't match its checksum: nothing was changed");
    if (const std::string key = pubkey(); !key.empty()) {
        std::string sig;
        const fs::path sig_file = work() / "release.sig";
        uint8_t pub[64], s[64], h[32];
        if (!allowed_url(rel.sig_url) || !http_get(rel.sig_url, nullptr, &sig_file, nullptr, 0, why) ||
            !read_text(sig_file, sig))
            return fail("couldn't download the release's signature");
        while (!sig.empty() && (sig.back() == '\n' || sig.back() == '\r')) sig.pop_back();
        if (!uc_hex_decode(key.c_str(), pub, 64) || !uc_hex_decode(sig.c_str(), s, 64) ||
            !uc_sha256_file(str(archive).c_str(), h) || !uc_p256_verify(h, s, pub))
            return fail("the release's signature doesn't check out: nothing was changed");
    }

    // 2. unpack, and check every file against the release's own list
    g.step = "Unpacking";
    if (run_wait({tar_program(), "-xf", str(archive), "-C", str(work() / "staging")}) != 0)
        return fail("couldn't unpack " + std::string(rel.zip_name));
    const fs::path staged = work() / "staging" / "SuperWonders";
    std::string text;
    UcManifest next{}, prev{};
    char err[256] = "";
    if (!read_text(staged / kManifest, text) || !uc_manifest_parse(text.c_str(), &next, err, sizeof err))
        return fail("the release's file list is missing or wrong: " + std::string(err));
    g.step = "Checking files";
    for (int i = 0; i < next.count; i++) {
        const UcFile& f = next.files[i];
        const fs::path p = staged / u8(f.path);
        if (!fs::is_regular_file(p, ec) || fs::file_size(p, ec) != f.size || !sha256_hex(p, hex) ||
            std::strcmp(hex, f.sha256) != 0) {
            uc_manifest_free(&next);
            return fail(std::string("a file in the release doesn't match its list: ") + f.path);
        }
        g.progress = float(i + 1) / float(next.count);
    }
    const bool have_prev = read_text(prog() / kManifest, text) && uc_manifest_parse(text.c_str(), &prev, err, sizeof err);

    // 3. the swap, journalled: old files to backup/, new ones into place (files in use are renamed, which Windows allows)
    g.step = "Installing", g.progress = 0;
    std::ofstream journal(journal_path(), std::ios::trunc);
    std::vector<std::string> done;
    auto note = [&](char kind, const std::string& rel_path) {
        done.push_back(std::string(1, kind) + " " + rel_path);
        journal << done.back() << "\n";
        journal.flush();
    };
    auto move_aside = [&](const std::string& rel_path) {
        const fs::path from = prog() / u8(rel_path);
        if (!fs::exists(from, ec)) return true;
        const fs::path to = work() / "backup" / u8(rel_path);
        fs::create_directories(to.parent_path(), ec);
        fs::rename(from, to, ec);
        if (ec) return false;
        note('b', rel_path);
        return true;
    };
    std::vector<std::string> names;
    for (int i = 0; i < next.count; i++) names.push_back(next.files[i].path);
    names.push_back(kManifest);
    bool ok = true;
    for (size_t i = 0; ok && i < names.size(); i++) {
        const std::string& n = names[i];
        if (!move_aside(n)) {
            ok = fail("couldn't move " + n + " aside (is SuperWonders running twice?)");
            break;
        }
        const fs::path to = prog() / u8(n);
        fs::create_directories(to.parent_path(), ec);
        fs::rename(staged / u8(n), to, ec);
        if (ec) ok = fail("couldn't put " + n + " in place");
        else note('n', n);
        g.progress = float(i + 1) / float(names.size());
    }
    // what the previous version shipped and this one doesn't: aside too (never anything the lists don't name)
    if (ok && have_prev)
        for (int i = 0; i < prev.count; i++)
            if (!uc_manifest_find(&next, prev.files[i].path) && !move_aside(prev.files[i].path))
                log("update: couldn't move %s aside; left in place", prev.files[i].path);
    uc_manifest_free(&next);
    if (have_prev) uc_manifest_free(&prev);
    if (!ok) {
        journal.close();
        undo(done);
        fs::remove_all(work(), ec);
        return false;  // (fail() set the message; the previous version is back)
    }
    journal << "done\n";
    journal.close();
    log("update: installed %s over %s", rel.version, NX_VERSION_STRING);
    set(St::Restarting, std::string("installed ") + rel.version + ": restarting");
    return true;
}

void worker(bool apply) {
    check_now();
    bool restart = false;
    {
        std::lock_guard lk(g.lock);
        apply = apply && g.st == St::Available;
    }
    if (apply) restart = apply_now();
    if (restart) {
        // The new version's launcher (--config): it finishes the update and builds the game code if it needs to.
#if !defined(_WIN32)
        if (appimage()) {
            UpdateProblem p{};
            appimage_relaunch(&p);  // (returns only if it couldn't)
            set(St::Failed, std::string(p.title) + ": " + p.what);
            return;
        }
#endif
#if defined(_WIN32)
        start_detached({str(prog() / "wonder-launcher.exe"), "--config"});
#else
        start_detached({str(prog() / "wonder"), "--config"});
#endif
        plat::sleep_ns(300'000'000);
        plat::exit_process(0);
    }
}

void start(bool apply) {
    {
        std::lock_guard lk(g.lock);
        if (g.st == St::Checking || g.st == St::Applying || g.st == St::Restarting || g.st == St::Off ||
            g.st == St::Managed)
            return;
    }
    if (g.worker.joinable()) g.worker.join();
    g.worker = std::thread(worker, apply);
}

}  // namespace

void updates_init(bool config_mode) {
    tidy_at_start();
    g.managed = managed_by();
    if (!g.managed.empty()) {
        set(St::Managed, g.managed + " installed this copy and keeps it up to date");
        return;
    }
    if (repo().empty()) {
        set(St::Off, "no release repository is set for this build (update.ini)");
        return;
    }
    const std::string test = env("SUPERWONDERS_UPDATE_TEST");
    if (test == "apply") start(true);
    else if (test == "check" || config_mode) start(false);  // (the configuration screen checks in the background)
}

bool updates_busy() {
    std::lock_guard lk(g.lock);
    return g.st == St::Checking || g.st == St::Applying || g.st == St::Restarting;
}

void page_updates(float k) {
    struct UpdatesPageText {
        const char* sec_super3d;
        const char* sec_wonders;
        const char* this_version;
        const char* this_ver_desc_3d;
        const char* this_ver_desc_w;
        const char* updates;
        const char* not_set_up;
        const char* off_desc;
        const char* managed_fmt_3d;
        const char* managed_fmt_w;
        const char* checking;
        const char* checking_desc;
        const char* version_prefix;
        const char* update_now;
        const char* whats_new;
        const char* whats_new_desc;
        const char* restarting;
        const char* check_updates;
        const char* last_check;
        const char* avail_desc_1;
        const char* avail_desc_2;
    };
    static constexpr UpdatesPageText kUpdatesText[13] = {
        // 0: English
        {"Super3D Update", "SuperWonders Update", "This version",
         "The version of Super3D you have.", "The version of SuperWonders you have.",
         "Updates", "Not set up",
         "This build has no release repository set (update.ini next to the program), so it doesn't check for updates.",
         " installed this copy of Super3D and keeps it up to date, so Super3D Update stays out of its way: two updaters on one folder would fight over its files.",
         " installed this copy of SuperWonders and keeps it up to date, so SuperWonders Update stays out of its way: two updaters on one folder would fight over its files.",
         "Checking...", "Asking GitHub for the newest release.", "Version ", "Update now",
         "What's new", "The release's notes, in your browser.", "Restarting...", "Check for updates", "Last check: ",
         "Downloads ", ", checks it, installs it over this copy and restarts. Your saves, settings, mods and the game set up from your files stay as they are; the game code is built again only if the new version needs it."},
        // 1: Italiano
        {"Aggiornamento Super3D", "Aggiornamento SuperWonders", "Versione attuale",
         "La versione di Super3D in uso.", "La versione di SuperWonders in uso.",
         "Aggiornamenti", "Non configurati",
         "Questa build non ha un repository di rilascio configurato (update.ini accanto al programma), quindi non controlla gli aggiornamenti.",
         " ha installato questa copia di Super3D e la mantiene aggiornata, quindi Aggiornamento Super3D non interferisce: due updater sulla stessa cartella andrebbero in conflitto.",
         " ha installato questa copia di SuperWonders e la mantiene aggiornata, quindi Aggiornamento SuperWonders non interferisce: due updater sulla stessa cartella andrebbero in conflitto.",
         "Controllo in corso...", "Richiesta a GitHub dell'ultima versione.", "Versione ", "Aggiorna ora",
         "Novità", "Le note di rilascio, nel browser.", "Riavvio in corso...", "Controlla aggiornamenti", "Ultimo controllo: ",
         "Scarica ", ", lo verifica, lo installa sopra questa copia e riavvia. Salvataggi, impostazioni, mod e file di gioco restano intatti; il codice di gioco viene ricompilato solo se la nuova versione lo richiede."},
        // 2: Deutsch
        {"Super3D-Update", "SuperWonders-Update", "Diese Version",
         "Die installierte Version von Super3D.", "Die installierte Version von SuperWonders.",
         "Updates", "Nicht eingerichtet",
         "Für diesen Build ist kein Release-Repository festgelegt (update.ini neben dem Programm), daher wird nicht nach Updates gesucht.",
         " hat diese Kopie von Super3D installiert und hält sie aktuell, daher hält sich Super3D-Update heraus: Zwei Updater im selben Ordner würden sich gegenseitig stören.",
         " hat diese Kopie von SuperWonders installiert und hält sie aktuell, daher hält sich SuperWonders-Update heraus: Zwei Updater im selben Ordner würden sich gegenseitig stören.",
         "Suche läuft...", "GitHub wird nach dem neuesten Release gefragt.", "Version ", "Jetzt aktualisieren",
         "Was ist neu", "Die Versionshinweise im Browser.", "Neustart...", "Nach Updates suchen", "Letzte Prüfung: ",
         "Lädt ", " herunter, prüft es, installiert es über diese Kopie und startet neu. Spielstände, Einstellungen, Mods und Spieldateien bleiben erhalten; der Spielcode wird nur bei Bedarf neu erstellt."},
        // 3: Français
        {"Mise à jour Super3D", "Mise à jour SuperWonders", "Version actuelle",
         "La version de Super3D que vous utilisez.", "La version de SuperWonders que vous utilisez.",
         "Mises à jour", "Non configuré",
         "Cette version n'a aucun dépôt de publication configuré (update.ini à côté du programme), elle ne recherche donc pas de mises à jour.",
         " a installé cette copie de Super3D et la maintient à jour, donc Mise à jour Super3D n'intervient pas : deux programmes de mise à jour sur un même dossier entreraient en conflit.",
         " a installé cette copie de SuperWonders et la maintient à jour, donc Mise à jour SuperWonders n'intervient pas : deux programmes de mise à jour sur un même dossier entreraient en conflit.",
         "Vérification...", "Demande de la dernière version à GitHub.", "Version ", "Mettre à jour",
         "Nouveautés", "Les notes de version, dans votre navigateur.", "Redémarrage...", "Rechercher des mises à jour", "Dernière vérification : ",
         "Télécharge ", ", le vérifie, l'installe par-dessus cette copie et redémarre. Vos sauvegardes, paramètres, mods et fichiers du jeu restent intacts ; le code du jeu n'est recompilé que si la nouvelle version l'exige."},
        // 4: Español
        {"Actualización de Super3D", "Actualización de SuperWonders", "Esta versión",
         "La versión de Super3D que tienes.", "La versión de SuperWonders que tienes.",
         "Actualizaciones", "Sin configurar",
         "Esta compilación no tiene ningún repositorio de versiones configurado (update.ini junto al programa), por lo que no busca actualizaciones.",
         " instaló esta copia de Super3D y la mantiene actualizada, así que Actualización de Super3D no interfiere: dos actualizadores en la misma carpeta entrarían en conflicto.",
         " instaló esta copia de SuperWonders y la mantiene actualizada, así que Actualización de SuperWonders no interfiere: dos actualizadores en la misma carpeta entrarían en conflicto.",
         "Comprobando...", "Consultando a GitHub la versión más reciente.", "Versión ", "Actualizar ahora",
         "Novedades", "Las notas de la versión, en tu navegador.", "Reiniciando...", "Buscar actualizaciones", "Última comprobación: ",
         "Descarga ", ", lo comprueba, lo instala sobre esta copia y reinicia. Tus partidas, ajustes, mods y archivos del juego se conservan; el código solo se recompila si la nueva versión lo necesita."},
        // 5: 한국어
        {"Super3D 업데이트", "SuperWonders 업데이트", "현재 버전",
         "현재 사용 중인 Super3D 버전입니다.", "현재 사용 중인 SuperWonders 버전입니다.",
         "업데이트", "설정되지 않음",
         "이 빌드에는 릴리스 저장소가 설정되어 있지 않아(프로그램 옆의 update.ini) 업데이트를 확인하지 않습니다.",
         "가 이 Super3D 사본을 설치하고 최신 상태로 유지하므로 Super3D 업데이트는 개입하지 않습니다. 한 폴더에 두 업데이터가 있으면 충돌합니다.",
         "가 이 SuperWonders 사본을 설치하고 최신 상태로 유지하므로 SuperWonders 업데이트는 개입하지 않습니다. 한 폴더에 두 업데이터가 있으면 충돌합니다.",
         "확인 중...", "GitHub에 최신 릴리스를 요청하고 있습니다.", "버전 ", "지금 업데이트",
         "새로운 기능", "브라우저에서 릴리스 노트를 봅니다.", "다시 시작하는 중...", "업데이트 확인", "마지막 확인: ",
         "다운로드: ", " — 확인 후 이 사본에 덮어써 설치하고 다시 시작합니다. 저장 데이터, 설정, 모드 및 게임 파일은 유지되며, 새 버전에 필요한 경우에만 게임 코드를 다시 빌드합니다."},
        // 6: 日本語
        {"Super3D アップデート", "SuperWonders アップデート", "現在のバージョン",
         "お使いの Super3D のバージョンです。", "お使いの SuperWonders のバージョンです。",
         "アップデート", "未設定",
         "このビルドにはリリースリポジトリが設定されていないため（プログラム横の update.ini）、更新を確認しません。",
         " がこの Super3D をインストールして最新に保っているため、Super3D アップデートは介入しません（同じフォルダーで2つのアップデータが競合するため）。",
         " がこの SuperWonders をインストールして最新に保っているため、SuperWonders アップデートは介入しません（同じフォルダーで2つのアップデータが競合するため）。",
         "確認中...", "GitHub に最新リリースを問い合わせています。", "バージョン ", "今すぐ更新",
         "更新内容", "ブラウザーでリリースノートを開きます。", "再起動中...", "アップデートを確認", "前回の確認: ",
         "ダウンロード: ", " — 検証後、このコピーに上書きインストールして再起動します。セーブデータ、設定、MOD、ゲームファイルは維持され、必要な場合のみゲームコードを再ビルドします。"},
        // 7: العربية
        {"تحديث Super3D", "تحديث SuperWonders", "هذا الإصدار",
         "إصدار Super3D المثبت لديك.", "إصدار SuperWonders المثبت لديك.",
         "التحديثات", "غير مُعدّ",
         "لم يتم تعيين مستودع إصدارات لهذه النسخة (update.ini بجانب البرنامج)، لذا لا تتحقق من التحديثات.",
         " قام بتثبيت هذه النسخة من Super3D ويحافظ على تحديثها، لذا يتنحى تحديث Super3D جانباً لتجنب تعارض محدّثين على نفس المجلد.",
         " قام بتثبيت هذه النسخة من SuperWonders ويحافظ على تحديثها، لذا يتنحى تحديث SuperWonders جانباً لتجنب تعارض محدّثين على نفس المجلد.",
         "جارٍ التحقق...", "جارٍ سؤال GitHub عن أحدث إصدار.", "الإصدار ", "تحديث الآن",
         "ما الجديد", "ملاحظات الإصدار في متصفحك.", "جارٍ إعادة التشغيل...", "التحقق من التحديثات", "آخر تحقق: ",
         "يقوم بتنزيل ", "، ثم يتحقق منه ويثبته فوق هذه النسخة ويعيد التشغيل. تبقى ملفات الحفظ والإعدادات والتعديلات وملفات اللعبة كما هي؛ ولا يُعاد بناء كود اللعبة إلا إذا تطلب الإصدار الجديد ذلك."},
        // 8: Русский
        {"Обновление Super3D", "Обновление SuperWonders", "Текущая версия",
         "Используемая версия Super3D.", "Используемая версия SuperWonders.",
         "Обновления", "Не настроено",
         "Для этой сборки не задан репозиторий релизов (update.ini рядом с программой), поэтому проверка обновлений отключена.",
         " установил эту копию Super3D и поддерживает её в актуальном состоянии, поэтому Обновление Super3D не вмешивается, чтобы два загрузчика не конфликтовали.",
         " установил эту копию SuperWonders и поддерживает её в актуальном состоянии, поэтому Обновление SuperWonders не вмешивается, чтобы два загрузчика не конфликтовали.",
         "Проверка...", "Запрос последнего релиза на GitHub.", "Версия ", "Обновить сейчас",
         "Что нового", "Примечания к релизу в браузере.", "Перезапуск...", "Проверить обновления", "Последняя проверка: ",
         "Загружает ", ", проверяет, устанавливает поверх этой копии и перезапускает. Сохранения, настройки, моды и файлы игры останутся на месте; пересборка кода игры выполняется только при необходимости."},
        // 9: Türkçe
        {"Super3D Güncellemesi", "SuperWonders Güncellemesi", "Bu sürüm",
         "Sahip olduğunuz Super3D sürümü.", "Sahip olduğunuz SuperWonders sürümü.",
         "Güncellemeler", "Kurulmadı",
         "Bu derleme için bir sürüm deposu ayarlanmamış (programın yanındaki update.ini), bu yüzden güncellemeleri denetlemiyor.",
         " bu Super3D kopyasını yükledi ve güncel tutuyor, bu nedenle Super3D Güncellemesi araya girmez: aynı klasörde iki güncelleyici çakışır.",
         " bu SuperWonders kopyasını yükledi ve güncel tutuyor, bu nedenle SuperWonders Güncellemesi araya girmez: aynı klasörde iki güncelleyici çakışır.",
         "Denetleniyor...", "GitHub'dan en yeni sürüm soruluyor.", "Sürüm ", "Şimdi güncelle",
         "Yenilikler", "Sürüm notları tarayıcınızda açılır.", "Yeniden başlatılıyor...", "Güncellemeleri denetle", "Son denetim: ",
         "İndirilir: ", ", doğrulanır, bu kopyanın üzerine kurulur ve yeniden başlatılır. Kayıtlarınız, ayarlarınız, modlarınız ve oyun dosyalarınız korunur; oyun kodu yalnızca yeni sürüm gerektirirse yeniden derlenir."},
        // 10: Nederlands
        {"Super3D-update", "SuperWonders-update", "Deze versie",
         "De versie van Super3D die je hebt.", "De versie van SuperWonders die je hebt.",
         "Updates", "Niet ingesteld",
         "Deze build heeft geen release-repository ingesteld (update.ini naast het programma) en controleert dus niet op updates.",
         " heeft deze kopie van Super3D geïnstalleerd en houdt hem up-to-date, dus Super3D-update bemoeit zich er niet mee: twee updaters in één map zouden conflicteren.",
         " heeft deze kopie van SuperWonders geïnstalleerd en houdt hem up-to-date, dus SuperWonders-update bemoeit zich er niet mee: twee updaters in één map zouden conflicteren.",
         "Controleren...", "GitHub vragen om de nieuwste release.", "Versie ", "Nu bijwerken",
         "Wat is er nieuw", "De release-opmerkingen in je browser.", "Opnieuw opstarten...", "Controleren op updates", "Laatste controle: ",
         "Downloadt ", ", controleert het, installeert het over deze kopie en start opnieuw op. Je opgeslagen spellen, instellingen, mods en spelbestanden blijven behouden; de spelcode wordt alleen opnieuw gebouwd als de nieuwe versie dat vereist."},
        // 11: 简体中文
        {"Super3D 更新", "SuperWonders 更新", "当前版本",
         "你正在使用的 Super3D 版本。", "你正在使用的 SuperWonders 版本。",
         "更新", "未配置",
         "此构建未设置发布仓库（程序旁的 update.ini），因此不会检查更新。",
         " 已安装此 Super3D 副本并负责保持更新，因此 Super3D 更新不会介入：同一文件夹中的两个更新器会发生冲突。",
         " 已安装此 SuperWonders 副本并负责保持更新，因此 SuperWonders 更新不会介入：同一文件夹中的两个更新器会发生冲突。",
         "正在检查...", "正在向 GitHub 查询最新版本。", "版本 ", "立即更新",
         "更新日志", "在浏览器中查看发布说明。", "正在重启...", "检查更新", "上次检查：",
         "将下载 ", "，校验后覆盖安装到此副本并重启。你的存档、设置、模组和游戏文件都会保留；仅当新版本需要时才会重新编译游戏代码。"},
        // 12: 繁體中文
        {"Super3D 更新", "SuperWonders 更新", "目前版本",
         "你正在使用的 Super3D 版本。", "你正在使用的 SuperWonders 版本。",
         "更新", "未設定",
         "此建置未設定發布儲存庫（程式旁的 update.ini），因此不會檢查更新。",
         " 已安裝此 Super3D 複本並負責維持更新，因此 Super3D 更新不會介入：同一資料夾中的兩個更新器會發生衝突。",
         " 已安裝此 SuperWonders 複本並負責維持更新，因此 SuperWonders 更新不會介入：同一資料夾中的兩個更新器會發生衝突。",
         "正在檢查...", "正在向 GitHub 查詢最新版本。", "版本 ", "立即更新",
         "更新日誌", "在瀏覽器中檢視發布說明。", "正在重新啟動...", "檢查更新", "上次檢查：",
         "將下載 ", "，驗證後覆寫安裝至此複本並重新啟動。你的存檔、設定、模組與遊戲檔案都會保留；僅當新版本需要時才會重新編譯遊戲程式碼。"},
    };
    const int lang = std::clamp(overlay::menu_language(), 0, 12);
    const UpdatesPageText& ut = kUpdatesText[lang];
    St st;
    std::string msg, managed;
    UcRelease rel;
    {
        std::lock_guard lk(g.lock);
        st = g.st, msg = g.message, managed = g.managed, rel = g.rel;
    }
    rows::begin("##updates", ImGui::GetContentRegionAvail().y);
    rows::section(ut.sec_wonders);
    rows::action(ut.this_version, current_version().c_str(), ut.this_ver_desc_w, true);
    switch (st) {
        case St::Off:
            rows::disable_next();
            rows::action(ut.updates, ut.not_set_up, ut.off_desc, true);
            break;
        case St::Managed: {
            const std::string d = managed + ut.managed_fmt_w;
            rows::disable_next();
            rows::action(ut.updates, managed.c_str(), d.c_str(), true);
            break;
        }
        case St::Checking:
            rows::disable_next();
            rows::action(ut.checking, "", ut.checking_desc, true);
            break;
        case St::Available: {
            const std::string v = std::string(ut.version_prefix) + rel.version, size = std::to_string(rel.zip_size >> 20) + " MB";
            const std::string d = ut.avail_desc_1 + std::string(rel.zip_name) + " (" + size + ")" + ut.avail_desc_2;
            if (rows::action(ut.update_now, v.c_str(), d.c_str(), true, true)) start(true);
            if (rel.page_url[0] && rows::action(ut.whats_new, "", ut.whats_new_desc, true))
                plat::open_folder(rel.page_url);
            break;
        }
        case St::Applying:
        case St::Restarting: {
            rows::end();
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const ImVec2 p = ImGui::GetCursorScreenPos(), avail = ImGui::GetContentRegionAvail();
            ImGui::TextUnformatted(st == St::Restarting ? ut.restarting : g.step.c_str());
            const ImVec2 a(p.x, p.y + 50 * k), b(p.x + avail.x * 0.54f, p.y + 74 * k);
            ui::progress_bar(dl, a, b, g.progress);
            return;
        }
        default:
            if (rows::action(ut.check_updates, "",
                             (msg.empty() ? std::string(ut.checking_desc) : std::string(ut.last_check) + msg + ".").c_str(),
                             true))
                start(false);
            break;
    }
    if (st == St::Failed || st == St::Current) rows::page_note(msg.c_str());
    rows::end();
}

}  // namespace nx::launcher
