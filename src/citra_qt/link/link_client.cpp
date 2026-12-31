// Copyright Azahar-Link contributors
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

// 3DS Link client, see link_client.h. Ported from melonDS-Link (LinkClient.cpp);
// the picture is the 3DS bottom screen (320x240) instead of the DS screen.

// the socket headers first: on Windows winsock2.h must come before windows.h
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <qos2.h>
#include <timeapi.h>
typedef SOCKET sock_t;
#define closesock closesocket
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int sock_t;
#define closesock close
#endif

#include <algorithm>
#include <chrono>
#include <ctime>
#include <cstring>
#include <future>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <thread>
#include <map>
#include <random>
#include <span>

#include <QCoreApplication>
#include <QDateTime>
#include <QLocale>
#include <QMetaObject>
#include <fmt/format.h>

#include "citra_qt/link/link_activity.h"
#include "citra_qt/link/link_activity_sync.h"
#include "citra_qt/link/link_client.h"
#include "citra_qt/link/link_save.h"
#include "citra_qt/link/lz4/lz4.h"
#include "citra_qt/uisettings.h"
#include "common/settings.h"
#include "common/thread.h"
#include "common/file_util.h"
#include "core/hle/service/hid/hid.h"
#include "video_core/renderer_base.h"

#include "common/common_types.h"

// (common/zstd_compression.h pulls in boost serialization; only this one is needed)
namespace Common::Compression {
std::vector<u8> CompressDataZSTD(std::span<const u8> source, s32 compression_level);
}


namespace Link {

namespace {

// the 3DS bottom screen
constexpr int kWidth = 320;
constexpr int kHeight = 240;
// with the top screen (see VideoCore::LinkCapture): the capture, and the coded picture height
using CaptureMode = VideoCore::LinkCapture;
// the coded picture's height for a capture mode: the top screen (400 rows, 800 with both
// eyes), then the bottom one (320 rows) unless it is left out
int CodedHeight(uint32_t mode) {
    if (!(mode & CaptureMode::ModeTop)) {
        return LINK_H264_HEIGHT;
    }
    return ((mode & CaptureMode::ModeStereo) ? 800 : 400) +
           ((mode & CaptureMode::ModeNoBottom) ? 0 : LINK_H264_HEIGHT);
}
// H.264: bits a second of picture data (the parity comes on top, about half as much
// again). The 3DS WiFi is 802.11b/g: a few MB/s at best and much less with other traffic;
// Moonlight-N3DS streams steadily at 1.5-3 Mbit/s. At most: with the top screen by its
// setting (sharper / balanced / smoother - what each got with a 30 fps game before, when the
// encoder counted 60 frames a second), the bottom screen alone (its "smoother": less)
constexpr int kH264MinRate = 1'000'000;
constexpr int kH264StartRate = 2'500'000;
constexpr int kH264TopMax[3] = {4'000'000, 3'000'000, 2'000'000};
// The values are for up to 30 frames a second; above that the same bits per frame (a 60 fps
// game keeps the picture quality it had before)
int H264RateMax(uint32_t mode, int profile, int fps) {
    const int base = (mode & CaptureMode::ModeTop) ? kH264TopMax[std::clamp(profile, 0, 2)]
                                                   : (profile == 2 ? 2'000'000 : 3'000'000);
    return fps > 30 ? base / 30 * fps : base;
}
constexpr int kTilesX = kWidth / 8;
constexpr int kTiles = kTilesX * (kHeight / 8);
static_assert(kTiles <= static_cast<int>(LINK_MAX_TILES), "tile index does not fit");
// Tiles of all screens, numbered one after the other: the bottom screen, then the top
// screen's left eye and its right eye (on the 3DS: LINK_TILE_SCREEN_*, see LinkProto.h)
constexpr int kTopTilesX = LINK_TOP_TILES_X;
constexpr int kTopTiles = LINK_TOP_TILES;
constexpr int kAllTiles = kTiles + 2 * kTopTiles;
static_assert(kTopTiles <= static_cast<int>(LINK_TILE_INDEX_MASK) + 1, "tile index does not fit");

int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void NetInit() {
#ifdef _WIN32
    static bool done = false;
    if (!done) {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
        done = true;
    }
#endif
}

void SetNonBlocking(sock_t s, bool nb) {
#ifdef _WIN32
    u_long mode = nb ? 1 : 0;
    ioctlsocket(s, FIONBIO, &mode);
#else
    int flags = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, nb ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK));
#endif
}

// wait until the socket is readable (dir = 0) or writable (dir = 1)
bool WaitSock(sock_t s, int dir, int timeout_ms) {
#ifdef _WIN32
    WSAPOLLFD p = {};
    p.fd = s;
    p.events = dir ? POLLWRNORM : POLLRDNORM;
    return WSAPoll(&p, 1, timeout_ms) > 0;
#else
    pollfd p = {};
    p.fd = s;
    p.events = dir ? POLLOUT : POLLIN;
    return poll(&p, 1, timeout_ms) > 0;
#endif
}

bool Resolve(const std::string& host, uint16_t port, sockaddr_in& out) {
    addrinfo hints = {};
    hints.ai_family = AF_INET;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) {
        return false;
    }
    out = *reinterpret_cast<sockaddr_in*>(res->ai_addr);
    out.sin_port = htons(port);
    freeaddrinfo(res);
    return true;
}

// WaitSock in short slices, so the end of the connection (`abort`) does not wait for the
// whole timeout: on Windows a shutdown() from another thread does not wake WSAPoll
bool WaitSockAbort(sock_t s, int dir, int timeout_ms, const std::atomic<bool>* abort) {
    if (!abort) {
        return WaitSock(s, dir, timeout_ms);
    }
    for (int left = timeout_ms; left > 0; left -= 100) {
        if (abort->load()) {
            return false;
        }
        if (WaitSock(s, dir, std::min(left, 100))) {
            return !abort->load();
        }
    }
    return false;
}

bool SendAll(sock_t s, const void* buf, size_t len, int timeout_ms = 5000,
             const std::atomic<bool>* abort = nullptr) {
    const char* p = static_cast<const char*>(buf);
    while (len > 0) {
        if (!WaitSockAbort(s, 1, timeout_ms, abort)) {
            return false;
        }
        const int n = send(s, p, static_cast<int>(len), 0);
        if (n <= 0) {
            return false;
        }
        p += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

bool RecvAll(sock_t s, void* buf, size_t len, int timeout_ms = 10000,
             const std::atomic<bool>* abort = nullptr) {
    char* p = static_cast<char*>(buf);
    while (len > 0) {
        if (!WaitSockAbort(s, 0, timeout_ms, abort)) {
            return false;
        }
        const int n = recv(s, p, static_cast<int>(len), 0);
        if (n <= 0) {
            return false;
        }
        p += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

} // namespace

std::string Format(std::string text, const std::string& a, const std::string& b) {
    auto put = [&](const char* mark, const std::string& value) {
        const size_t pos = text.find(mark);
        if (pos != std::string::npos) {
            text.replace(pos, 2, value);
        }
    };
    put("%1", a);
    put("%2", b);
    return text;
}

namespace {
namespace fs = std::filesystem;

fs::path U8Path(const std::string& s) {
    return fs::path(std::u8string(s.begin(), s.end()));
}

std::string g_link_dir;           // <user>/Azahar-Link/ (set once, see LinkDir)
std::vector<std::string> g_moved; // what the move from 3ds-link did, for the log

// Renames `from` to `to` inside `dir` if an entry with exactly the name `from` exists
// (Windows does not tell "backups" and "Backups" apart, so not by fs::exists)
void RenameEntry(const fs::path& dir, const std::string& from, const std::string& to) {
    std::error_code ec;
    bool found = false;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (e.path().filename().u8string() == std::u8string(from.begin(), from.end())) {
            found = true;
            break;
        }
    }
    if (!found) {
        return;
    }
    const fs::path a = dir / U8Path(from), b = dir / U8Path(to), tmp = dir / U8Path(to + ".tmp");
    fs::rename(a, tmp, ec);
    if (!ec) {
        fs::rename(tmp, b, ec);
    }
    g_moved.push_back(fmt::format("{} -> {}: {}", from, to, ec ? ec.message() : "ok"));
}

// The link's folder, the same layout as melonDS-Link: Backups, Debug (log), Sync (what the
// 3DS had at the last sync). It used to be <user>/3ds-link with backups, cache and the log
// directly in it: moved over once, by renaming (nothing is copied, nothing deleted).
void PrepareLinkDir() {
    const std::string user = FileUtil::GetUserPath(FileUtil::UserPath::UserDir);
    const fs::path old_dir = U8Path(user + "3ds-link"), dir = U8Path(user + "Azahar-Link");
    std::error_code ec;
    if (fs::is_directory(old_dir, ec) && !fs::exists(dir, ec)) {
        fs::rename(old_dir, dir, ec);
        g_moved.push_back(fmt::format("3ds-link -> Azahar-Link: {}", ec ? ec.message() : "ok"));
        if (ec) {
            g_link_dir = user + "3ds-link/"; // could not be moved (in use?): keep using it
            return;
        }
    }
    g_link_dir = user + "Azahar-Link/";
    if (fs::is_directory(dir, ec)) {
        RenameEntry(dir, "backups", "Backups");
        RenameEntry(dir, "cache", "Sync");
        const fs::path debug = dir / "Debug";
        std::vector<std::string> loose;
        for (const auto& e : fs::directory_iterator(dir, ec)) {
            const std::string name = std::string(reinterpret_cast<const char*>(
                e.path().filename().u8string().c_str()));
            if (e.is_regular_file() &&
                (name.rfind("link-log", 0) == 0 || name.rfind("colour-probe", 0) == 0)) {
                loose.push_back(name);
            }
        }
        for (const std::string& name : loose) {
            fs::create_directories(debug, ec);
            fs::rename(dir / U8Path(name), debug / U8Path(name), ec);
            g_moved.push_back(fmt::format("{} -> Debug: {}", name, ec ? ec.message() : "ok"));
        }
    }
}

// Writes the log lines in its own thread: even appending to a file (opening, writing,
// closing, maybe a virus scanner looking) took long enough in the picture's thread to put
// a picture one refresh late on the 3DS every 10 s, when the statistics are written.
void LogWriter(std::deque<std::string>& queue, std::mutex& m, std::condition_variable& cv) {
    const std::string dir = LinkDir("Debug");
    const std::string path = dir + "link-log.txt";
    FileUtil::CreateFullPath(dir);
    // over 2 MB: start again, the old one is kept once (as in melonDS-Link)
    if (FileUtil::Exists(path) && FileUtil::GetSize(path) > 2 * 1024 * 1024) {
        FileUtil::Delete(dir + "link-log.old.txt");
        FileUtil::Rename(path, dir + "link-log.old.txt");
    }
    for (;;) {
        std::string text;
        {
            std::unique_lock lock{m};
            cv.wait(lock, [&] { return !queue.empty(); });
            while (!queue.empty()) {
                text += queue.front();
                queue.pop_front();
            }
        }
        FileUtil::IOFile file(path, "ab");
        if (file.IsOpen()) {
            file.WriteBytes(text.data(), text.size());
        }
    }
}
} // namespace

std::string LinkDir(const std::string& sub) {
    static std::once_flag once;
    std::call_once(once, [] {
        PrepareLinkDir();
        for (const std::string& m : g_moved) {
            Log("folder: " + m);
        }
    });
    return sub.empty() ? g_link_dir : g_link_dir + sub + "/";
}

static std::atomic<bool> g_logging{true};
bool Logging() {
    return g_logging.load(std::memory_order_relaxed);
}
void SetLogging(bool on) {
    if (on == g_logging.load()) {
        return;
    }
    if (!on) {
        Log("log: switched off");
    }
    g_logging = on;
    if (on) {
        Log("log: switched on");
    }
}

// when Azahar started (as early as it goes: when this file's globals are set up), for the
// log: how long the start up to the connection and the game list takes
static const auto kStarted = std::chrono::steady_clock::now();
std::string SinceStart() {
    const double s =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - kStarted).count();
    return fmt::format("{:.1f} s after Azahar started", s);
}

void Log(const std::string& line) {
    if (!Logging()) {
        return;
    }
    static std::mutex m;
    static std::condition_variable cv;
    static std::deque<std::string> queue;
    static std::once_flag started;
    std::call_once(started, [] {
        std::thread(LogWriter, std::ref(queue), std::ref(m), std::ref(cv)).detach();
    });
    const std::time_t t = std::time(nullptr);
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", std::localtime(&t));
    {
        std::scoped_lock lock{m};
        queue.push_back(std::string(stamp) + "  " + line + "\n");
    }
    cv.notify_one();
}

static std::mutex g_lang_mutex;
static std::string g_lang; // "" = Azahar's
void SetLanguage(const std::string& code) {
    std::scoped_lock lock{g_lang_mutex};
    g_lang = code;
}
std::string Language() {
    {
        std::scoped_lock lock{g_lang_mutex};
        if (!g_lang.empty()) {
            return g_lang;
        }
    }
    QString lang = UISettings::values.language;
    if (lang.isEmpty()) {
        lang = QLocale::system().name();
    }
    return lang.startsWith(QStringLiteral("de")) ? "de" : "en";
}

// "Features and controls" (# heading, - point), built like the one of melonDS-Link
#define HELP_EN                                                                                    \
    "# On the 3DS\n"                                                                               \
    "- HOME: 3DS Link menu (shows only what fits; the game gets no button of it) - game: back to " \
    "the game, game list, end the game on the PC, save backups · take a screenshot and what it "  \
    "shows · picture: bottom picture on/off, top picture on/off/off (dark), bottom/top DS size, " \
    "picture timing, picture glitches · 3DS: battery/WiFi at the top, sound while fast "          \
    "forwarding, pause the game in the menu · clock, play time, language, quit the app\n"         \
    "- HOME in the menu: the HOME Menu of the 3DS; HOME there brings the app back (wait a moment " \
    "before pressing HOME again)\n"                                                                \
    "- L + R + A: confirms everything that cannot be undone (other game, end the game, load a "    \
    "backup, quit) - B goes back\n"                                                                \
    "- Hold up/down: moves quickly through lists and menus\n"                                      \
    "- 3DS game list: the games installed on this 3DS and those of Azahar's game list; \"PC\" = "  \
    "in Azahar's game list (can be started), grey = only on this 3DS\n"                            \
    "- Game list: L/R switches between \"DS - melonDS\" and \"3DS - Azahar\"; A start, X "         \
    "favourite, Y reload; the game played last at the very top (triangle), then favourites, and "  \
    "in both parts what is on the PC first\n"                                                      \
    "- Picking the game that runs only goes back to it - it is never restarted\n"                  \
    "- ZL + ZR together: fast forward (the game gets neither button then); with \"Fast forward "   \
    "by double tap\" in the 3DS Link menu: press twice, once more ends it\n"                       \
    "- melonDS and Azahar can both be connected; the game you play decides which one gets the "    \
    "buttons\n"                                                                                    \
    "- Closing the 3DS pauses the game (setting); after opening it continues by itself - in the "  \
    "same emulator, where you left off\n"                                                          \
    "# Picture on the 3DS\n"                                                                       \
    "- Both screens come from the PC, the top one in 3D too (3D slider)\n"                         \
    "- Method: video (H.264, New 3DS only, smoother) or tiles (any 3DS, without loss)\n"           \
    "# Saves\n"                                                                                    \
    "- When a game starts, its save comes from the 3DS (setting); every save in the game goes "    \
    "back to the 3DS, and once more when the game stops\n"                                         \
    "- The save on the 3DS before is kept on the PC as a backup\n"                                 \
    "- Before a game starts: if its update on the 3DS and on the PC differ, Azahar says so (a "    \
    "save of a newer version can be a problem for an older one)\n"                                 \
    "- Put a backup back: 3DS menu \"Save backups\"\n"                                             \
    "# In Azahar (menu 3DS Link)\n"                                                                \
    "- Open folder: Backups, Screenshots, Debug (in Azahar's user folder, Azahar-Link); Play "     \
    "time (%APPDATA%\\3DS-Link, shared with melonDS)\n"                                            \
    "- Connection: connect automatically on start; pause the game when the 3DS disconnects or is " \
    "closed; screen black while it is closed; keyboard and controllers of the PC\n"                \
    "- Take from the 3DS (on every connect): clock, Miis, missing system data (Mii graphics, "     \
    "fonts); \"System data now...\": the console data and settings (user name, birthday, "         \
    "language, country), as Azahar's own \"Set Up System Files\"; the Miis at once\n"              \
    "- Clock: time jump by days or hours (at once, like RTChanger), remove the lock in two "       \
    "steps; connecting with a time jump asks to undo it first\n"                                   \
    "- Picture on the 3DS: method, quality (sharper / balanced / smoother), WiFi priority\n"       \
    "- Picture on the PC: 3DS battery and WiFi on the screen (kind to OLED screens, if wanted "    \
    "only in fullscreen or a big window); full screen without G-Sync / FreeSync (OpenGL; with "    \
    "Vulkan always): full refresh rate, colors as on the desktop on an OLED\n"                     \
    "- Saves and backups: when the save comes from / goes to the 3DS, how many backups are kept; " \
    "repair the save on the 3DS (\"save damaged\")\n"                                              \
    "- Play time: open the dashboard, record play time on this PC, send it to the 3DS; while the " \
    "3DS notes the game in its Activity Log (setting on the 3DS), this PC does not count it "      \
    "again\n"                                                                                      \
    "- Messages in Azahar: each kind can be switched off; battery hints at 30/20/10 %\n"           \
    "- Language, Debug (write log; complete only once Azahar is closed)\n"                         \
    "# Good to know\n"                                                                             \
    "- The 3DS got a new address from the router: 3DS Link > Connection > \"Look for the 3DS on "  \
    "the network when it does not answer\" finds it by itself (off by default; the router must "   \
    "let devices see each other). Several 3DS: 3DS Link > Connection > Saved 3DS...\n"             \
    "- Graphics: Vulkan rather than OpenGL (Emulation > Configure... > Graphics > Graphics API) "  \
    "- with OpenGL the outlines are shifted in some games, e.g. Pokemon Rumble World\n"            \
    "- Sharper picture: Emulation > Configure... > Graphics > Enhancements > raise the Internal "  \
    "Resolution; the Texture Filter xBRZ also smooths edges in the textures\n"                     \
    "- Fast forward (ZL + ZR) uses Azahar's turbo speed (Emulation > Configure... > General > "    \
    "Turbo Speed Limit); for normal sound while doing it: Emulation > Configure... > Audio > "     \
    "Enable audio stretching\n"                                                                    \
    "- Screenshots from the 3DS menu are Azahar's own, in its resolution; they go to the "         \
    "Screenshots folder\n"                                                                         \
    "- The manual in a game (via the HOME Menu) does not exist in Azahar; the game simply goes "   \
    "on\n"                                                                                         \
    "- Remove an installed update or DLC: right-click the game > Uninstall > Update / DLC (the "   \
    "save stays)\n"
#define HELP_DE                                                                                         \
    "# Auf dem 3DS\n"                                                                                   \
    "- HOME: 3DS-Link-Menü (zeigt nur, was gerade passt; das Spiel bekommt keine Taste davon) – "    \
    "Spiel: zurück zum Spiel, Spieleliste, Spiel am PC beenden, Spielstand-Backups · Screenshot "     \
    "machen und was er zeigt · Bild: Bild unten an/aus, Bild oben an/aus/aus (dunkel), DS-Größe "    \
    "unten/oben, Bild-Takt, Bildfehler · 3DS: Akku/WLAN oben, Ton beim Vorspulen, Spiel im Menü "     \
    "pausieren · Uhrzeit, Spielzeit, Sprache, App beenden\n"                                           \
    "- HOME im Menü: HOME-Menü des 3DS; HOME dort holt die App zurück (danach einen Moment "         \
    "warten, bevor du wieder HOME drückst)\n"                                                          \
    "- L + R + A: bestätigt alles, was sich nicht rückgängig machen lässt (anderes Spiel, Spiel "   \
    "beenden, Backup laden, beenden) – B geht zurück\n"                                              \
    "- Steuerkreuz hoch/runter halten: läuft schnell durch Listen und Menüs\n"                        \
    "- Spieleliste 3DS: die auf diesem 3DS installierten Spiele und die aus Azahars Spieleliste; "      \
    "„PC“ = in Azahars Spieleliste (startbar), grau = nur auf diesem 3DS\n"                         \
    "- Spieleliste: L/R wechselt zwischen „DS – melonDS“ und „3DS – Azahar“; A starten, X " \
    "Favorit, Y neu laden; das zuletzt gespielte Spiel ganz oben (Dreieck), dann die Favoriten, "       \
    "und in beiden Teilen zuerst, was am PC ist\n"                                                      \
    "- Das laufende Spiel auswählen führt nur zurück ins Spiel – es wird nie neu gestartet\n"      \
    "- ZL + ZR zusammen: Vorspulen (das Spiel bekommt dann keine der beiden Tasten); mit "              \
    "„Vorspulen mit Doppeltipp“ im 3DS-Link-Menü: zweimal kurz drücken, noch einmal beendet es\n" \
    "- melonDS und Azahar können gleichzeitig verbunden sein; das Spiel, das du spielst, "             \
    "bestimmt, wer die Tasten bekommt\n"                                                                \
    "- Zuklappen pausiert das Spiel (Einstellung); nach dem Aufklappen geht es von selbst weiter "      \
    "– im selben Emulator, dort, wo du warst\n"                                                       \
    "# Bild auf dem 3DS\n"                                                                              \
    "- Beide Bildschirme kommen vom PC, oben auch in 3D (3D-Regler)\n"                                  \
    "- Verfahren: Video (H.264, nur New 3DS, flüssiger) oder Kacheln (jeder 3DS, verlustfrei)\n"       \
    "# Spielstände\n"                                                                                  \
    "- Beim Spielstart kommt der Spielstand vom 3DS (Einstellung); jedes Speichern im Spiel geht "      \
    "an den 3DS zurück, und noch einmal beim Beenden\n"                                                \
    "- Der vorherige Spielstand des 3DS bleibt am PC als Backup\n"                                      \
    "- Vor dem Spielstart: Ist das Update des Spiels auf dem 3DS und am PC verschieden, sagt "          \
    "Azahar das (ein Spielstand einer neueren Version kann in einer älteren Probleme machen)\n"        \
    "- Backup zurückspielen: 3DS-Menü „Spielstand-Backups“\n"                                     \
    "# In Azahar (Menü 3DS Link)\n"                                                                    \
    "- Ordner öffnen: Backups, Screenshots, Debug (in Azahars Benutzerordner, Azahar-Link); "          \
    "Spielzeit (%APPDATA%\\3DS-Link, gemeinsam mit melonDS)\n"                                          \
    "- Verbindung: beim Start automatisch verbinden; Spiel pausieren beim Trennen oder "                \
    "Zuklappen; Bild schwarz, solange zugeklappt; Tastatur und Controller am PC\n"                      \
    "- Vom 3DS übernehmen (bei jedem Verbinden): Uhrzeit, Miis, fehlende Systemdaten "                 \
    "(Mii-Grafik, Schriften); „Systemdaten jetzt...“: Konsolendaten und Einstellungen "             \
    "(Nutzername, Geburtstag, Sprache, Land), wie Azahars eigenes „Systemdateien einrichten“; "     \
    "Miis auch sofort\n"                                                                                \
    "- Uhrzeit: Zeitsprung um Tage oder Stunden (sofort, wie RTChanger), Sperre entfernen in "          \
    "zwei Schritten; Verbinden mit Zeitsprung fragt erst nach dem Zurückstellen\n"                     \
    "- Bild auf dem 3DS: Verfahren, Qualität (schärfer / ausgewogen / flüssiger), "                  \
    "WLAN-Priorität\n"                                                                                 \
    "- Bild am PC: 3DS-Akku und WLAN im Bild (OLED-schonend, auf Wunsch nur im Vollbild oder "          \
    "großen Fenster); Vollbild ohne G-Sync / FreeSync (OpenGL; mit Vulkan immer): volle "              \
    "Bildrate, auf einem OLED Farben wie auf dem Desktop\n"                                             \
    "- Spielstände und Backups: wann der Spielstand vom / zum 3DS geht, wie viele Backups "            \
    "bleiben; Spielstand auf dem 3DS reparieren („Speicherdaten defekt“)\n"                         \
    "- Spielzeit: Dashboard öffnen, Spielzeit auf diesem PC erfassen, an den 3DS senden; trägt "      \
    "der 3DS das Spiel in sein Aktivitätslog ein (Einstellung auf dem 3DS), zählt dieser PC es "      \
    "nicht noch einmal\n"                                                                               \
    "- Hinweise in Azahar: jede Art einzeln abschaltbar; Akku-Hinweise bei 30/20/10 %\n"                \
    "- Sprache, Debug (Log schreiben; vollständig erst, wenn Azahar geschlossen ist)\n"                \
    "# Gut zu wissen\n"                                                                                 \
    "- Der 3DS hat vom Router eine neue Adresse bekommen: 3DS Link > Verbindung > „3DS im Netz "      \
    "suchen, wenn er nicht antwortet“ findet ihn von selbst (standardmäßig aus; der Router muss "   \
    "die Geräte einander sehen lassen). Mehrere 3DS: 3DS Link > Verbindung > Gespeicherte "            \
    "3DS...\n"                                                                                          \
    "- Grafik: Vulkan statt OpenGL (Emulation > Konfigurieren... > Grafik > Grafik-API) – mit "       \
    "OpenGL sind in manchen Spielen die Umrisse verschoben, z. B. in Pokémon Rumble World\n"           \
    "- Schärferes Bild: Emulation > Konfigurieren... > Grafik > Verbesserungen > Interne "             \
    "Auflösung erhöhen; der Texturenfilter xBRZ glättet zusätzlich Kanten in den Texturen\n"        \
    "- Vorspulen (ZL + ZR) nutzt Azahars Turbogeschwindigkeit (Emulation > Konfigurieren... > "         \
    "Allgemein > Turbogeschwindigkeitslimit); damit der Ton dabei normal klingt: Emulation > "          \
    "Konfigurieren... > Ton > Audiodehnung aktivieren\n"                                                \
    "- Screenshots vom 3DS-Menü aus macht Azahar in seiner Auflösung; sie landen im Ordner "          \
    "Screenshots\n"                                                                                     \
    "- Die Anleitung im Spiel (über das HOME-Menü) gibt es in Azahar nicht; das Spiel läuft "        \
    "danach einfach weiter\n"                                                                           \
    "- Installiertes Update oder DLC löschen: Rechtsklick auf das Spiel > Deinstallieren > "           \
    "Update / DLC (der Spielstand bleibt)\n"

std::string Text(const char* key) {
    struct Entry {
        const char* en;
        const char* de;
    };
    static const std::map<std::string, Entry> texts = {
        {"menu", {"3DS Link", "3DS Link"}},
        {"debug", {"Debug", "Debug"}},
        {"folders", {"Open folder", "Ordner öffnen"}},
        {"group_clock", {"Clock", "Uhrzeit"}},
        {"jump_day", {"%1 day", "%1 Tag"}},
        {"jump_days", {"%1 days", "%1 Tage"}},
        {"jump_hour", {"%1 hour", "%1 Stunde"}},
        {"jump_hours", {"%1 hours", "%1 Stunden"}},
        {"jump_fwdh", {"1 hour forward", "1 Stunde vor"}},
        {"jump_backh", {"1 hour back", "1 Stunde zurück"}},
        {"jump_none", {"Time jump: none (real time)", "Zeitsprung: keiner (echte Zeit)"}},
        {"jump_info", {"Time jump: %1", "Zeitsprung: %1"}},
        {"jump_fwd", {"1 day forward", "1 Tag vor"}},
        {"jump_back", {"1 day back", "1 Tag zurück"}},
        {"jump_set", {"Set days...", "Tage festlegen..."}},
        {"jump_set_ask",
         {"Days ahead of the real time (negative: behind):",
          "Tage vor der echten Zeit (negativ: zurück):"}},
        {"jump_reset", {"Back to the real time", "Zurück auf echte Zeit"}},
        {"jump_real", {"Clock: real time again", "Uhrzeit: wieder echte Zeit"}},
        {"jump_now", {"Time jump: %1 (applies at once)", "Zeitsprung: %1 (gilt sofort)"}},
        {"penalty_1",
         {"Remove the lock - step 1: %1 days back...",
          "Sperre entfernen – Schritt 1: %1 Tage zurück..."}},
        {"penalty_1_ask",
         {"The clock goes %1 days behind the real time.\n\nThen start the game "
          "(or log in) until it shows the lock, and choose step 2: back to the "
          "real time - the lock is gone.\n\nGo on?",
          "Die Uhr geht %1 Tage hinter die echte Zeit.\n\nDann das Spiel starten "
          "(bzw. einloggen), bis die Sperre erscheint, und Schritt 2 wählen: zurück "
          "auf echte Zeit – die Sperre ist weg.\n\nWeiter?"}},
        {"penalty_2",
         {"Remove the lock - step 2: back to the real time",
          "Sperre entfernen – Schritt 2: zurück auf echte Zeit"}},
        {"penalty_done",
         {"Lock removed: the clock shows the real time again",
          "Sperre entfernt: die Uhr zeigt wieder die echte Zeit"}},
        {"penalty_days",
         {"Days for \"Remove the lock\": %1...", "Tage für „Sperre entfernen“: %1..."}},
        {"penalty_days_ask",
         {"How many days behind the real time step 1 goes:",
          "Wie viele Tage Schritt 1 hinter die echte Zeit geht:"}},
        {"jump_connect",
         {"A time jump is on (%1). The 3DS would get saves of another day.\n\n"
          "Back to the real time and connect?",
          "Ein Zeitsprung ist aktiv (%1). Der 3DS bekäme Spielstände von einem "
          "anderen Tag.\n\nZurück auf echte Zeit und verbinden?"}},
        {"jump_reminder",
         {"The time jump is still on (%1).\n\nBefore you play on the 3DS: "
          "3DS Link > Clock > Remove the lock (or back to the real time).",
          "Der Zeitsprung ist noch aktiv (%1).\n\nBevor du am 3DS weiterspielst: "
          "3DS Link > Uhrzeit > Sperre entfernen (oder zurück auf echte Zeit)."}},
        {"busy_3ds",
         {"Another Azahar is connected to the 3DS - waiting until it is free",
          "Ein anderes Azahar ist mit dem 3DS verbunden – warte, bis er frei ist"}},
        {"timejump_3ds",
         {"3DS: a time jump is on there - undo it in the 3DS app first (Clock)",
          "3DS: dort ist ein Zeitsprung aktiv – erst in der 3DS-App zurückstellen (Uhrzeit)"}},
        {"folder_backups", {"Backups", "Backups"}},
        {"folder_screenshots", {"Screenshots", "Screenshots"}},
        {"folder_debug", {"Debug (log)", "Debug (Log)"}},
        {"group_connection", {"Connection", "Verbindung"}},
        {"group_take", {"Take from the 3DS", "Vom 3DS übernehmen"}},
        {"group_video", {"Picture on the 3DS", "Bild auf dem 3DS"}},
        {"group_pc", {"Picture on the PC", "Bild am PC"}},
        {"group_playtime", {"Play time", "Spielzeit"}},
        {"open_dashboard", {"Open dashboard", "Dashboard öffnen"}},
        {"opt_playtime_send", {"Send play time to the 3DS", "Spielzeit an den 3DS senden"}},
        {"opt_playtime", {"Record play time on this PC", "Spielzeit auf diesem PC erfassen"}},
        {"folder_playtime", {"Play time", "Spielzeit"}},
        {"group_saves", {"Saves and backups", "Spielstände und Backups"}},
        {"backups_title", {"Save backups", "Spielstand-Backups"}},
        {"opt_pause_loss",
         {"Pause the game when the 3DS disconnects",
          "Spiel pausieren, wenn der 3DS getrennt wird"}},
        {"opt_pause_lid",
         {"Pause the game when the 3DS is closed",
          "Spiel pausieren, wenn der 3DS zugeklappt wird"}},
        {"opt_blackout",
         {"Screen black while the 3DS is closed (game paused)",
          "Bild schwarz, solange der 3DS zugeklappt ist (Spiel pausiert)"}},
        {"opt_novrr",
         {"Full screen without G-Sync / FreeSync (OpenGL)",
          "Vollbild ohne G-Sync / FreeSync (OpenGL)"}},
        {"status_menu", {"Show 3DS battery and WiFi", "3DS-Akku und WLAN anzeigen"}},
        {"status_off", {"Off", "Aus"}},
        {"status_always", {"Always", "Immer"}},
        {"status_moving",
         {"Always, moving slightly (kind to OLED screens)",
          "Immer, leicht wandernd (schont OLED-Bildschirme)"}},
        {"status_wander",
         {"Always, moving slowly over a bigger area (OLED, safest)",
          "Immer, wandert langsam über einen größeren Bereich (OLED, am sichersten)"}},
        {"status_every", {"Briefly every %1 minutes", "Alle %1 Minuten kurz"}},
        {"status_show_battery", {"Battery", "Akku"}},
        {"status_show_wifi", {"WiFi", "WLAN"}},
        {"status_big_only",
         {"Only in fullscreen or a big window", "Nur im Vollbild oder großen Fenster"}},
        {"status_charging", {"(charging)", "(lädt)"}},
        {"osd_battery", {"3DS battery: %1", "3DS-Akku: %1"}},
        {"osd_wifi", {"3DS WiFi: %1", "3DS-WLAN: %1"}},
        {"osd_ff", {"Fast forward", "Vorspulen"}},
        {"osd_ff_mute", {"Fast forward (no sound)", "Vorspulen (ohne Ton)"}},
        {"wifi0", {"very weak", "sehr schwach"}},
        {"wifi1", {"weak", "schwach"}},
        {"wifi2", {"good", "gut"}},
        {"wifi3", {"very good", "sehr gut"}},
        {"notes_menu", {"Messages in Azahar", "Hinweise in Azahar"}},
        {"notes_connection", {"Connected / disconnected", "Verbunden / getrennt"}},
        {"notes_save",
         {"Save written to / loaded from the 3DS",
          "Spielstand auf den 3DS geschrieben / vom 3DS geladen"}},
        {"notes_pause", {"Game paused / continues", "Spiel pausiert / geht weiter"}},
        {"notes_battery", {"Battery low", "Akku schwach"}},
        {"notes_screenshot", {"Screenshot saved", "Screenshot gespeichert"}},
        {"shot_saved", {"3DS Link: screenshot saved: %1", "3DS Link: Screenshot gespeichert: %1"}},
        {"shot_saved_3ds", {"Screenshot saved", "Screenshot gespeichert"}},
        {"save_writing_3ds",
         {"Writing save - don't switch off the 3DS",
          "Spielstand wird geschrieben – 3DS nicht ausschalten"}},
        {"save_written_3ds", {"Save written %1", "Spielstand geschrieben %1"}},
        {"save_not_written_3ds",
         {"Save not written - see Azahar", "Spielstand nicht geschrieben – siehe Azahar"}},
        {"shot_failed", {"3DS Link: screenshot failed", "3DS Link: Screenshot fehlgeschlagen"}},
        {"pause_loss",
         {"3DS Link: game paused - the 3DS is gone (continues when you are back in "
          "the game on the 3DS)",
          "3DS Link: Spiel pausiert – der 3DS ist weg (geht weiter, sobald du am 3DS "
          "wieder im Spiel bist)"}},
        {"pause_lid",
         {"3DS Link: game paused - the 3DS was closed",
          "3DS Link: Spiel pausiert – der 3DS wurde zugeklappt"}},
        {"pause_resumed", {"3DS Link: game continues", "3DS Link: Spiel geht weiter"}},
        {"battery_30",
         {"3DS battery at %1 % - you may want to plug in the charger.",
          "3DS-Akku bei %1 % – am besten schon mal das Ladekabel anschließen."}},
        {"battery_20",
         {"3DS battery at %1 % - please plug in the charger.",
          "3DS-Akku bei %1 % – bitte das Ladekabel anschließen."}},
        {"battery_10",
         {"3DS battery at %1 % - it will turn off soon. Better save now.",
          "3DS-Akku bei %1 % – der 3DS geht bald aus. Speichere am besten jetzt."}},
        {"battery_low_3ds",
         {"Battery %1 % - please plug in the charger", "Akku %1 % – bitte Ladekabel anschließen"}},
        {"battery_10_3ds",
         {"Battery %1 % - turning off soon, save now!",
          "Akku %1 % – geht bald aus, jetzt speichern!"}},
        {"language", {"Language", "Sprache"}},
        {"help", {"Features and controls...", "Funktionen und Bedienung..."}},
        {"help_title",
         {"Azahar Link - features and controls", "Azahar Link - Funktionen und Bedienung"}},
        {"help_text", {HELP_EN, HELP_DE}},
        {"log_write", {"Write log", "Log schreiben"}},
        {"ask_differ",
         {"The saves on the PC and on the 3DS differ",
          "Die Spielstände am PC und auf dem 3DS sind verschieden"}},
        {"ask_newer", {"The save on the PC is newer", "Der Spielstand am PC ist neuer"}},
        {"ask_both",
         {"Both saves were changed (on the PC and on the 3DS)",
          "Beide Spielstände wurden geändert (am PC und auf dem 3DS)"}},
        {"ask_pcdate", {"PC save: %1", "PC-Spielstand: %1"}},
        {"ask_note",
         {"The other one is kept as a backup on the PC.",
          "Der andere wird am PC als Backup aufgehoben."}},
        {"ask_usepc",
         {"Use the PC save (copy it to the 3DS)", "PC-Spielstand nehmen (auf den 3DS kopieren)"}},
        {"ask_use3ds", {"Keep the 3DS save", "3DS-Spielstand behalten"}},
        {"ask_on_3ds",
         {"Please answer the question on the 3DS...",
          "Bitte die Frage auf dem 3DS beantworten..."}},
        {"ask_cancelled",
         {"The question on the 3DS was not answered.",
          "Die Frage auf dem 3DS wurde nicht beantwortet."}},
        {"save_kept_pc", {"The PC save is kept", "Der PC-Spielstand wird behalten"}},
        {"save_kept_pc_done",
         {"The PC save was kept and written to the 3DS",
          "Der PC-Spielstand wurde behalten und auf den 3DS geschrieben"}},
        {"restore_no_save",
         {"The 3DS has no save for this game yet - start it on the 3DS once.",
          "Auf dem 3DS gibt es noch keinen Spielstand - das Spiel einmal auf "
          "dem 3DS starten."}},
        {"restore_running", {"End the game in Azahar first", "Erst das Spiel in Azahar beenden"}},
        {"restore_gone",
         {"The backup list is out of date - open it again",
          "Die Backup-Liste ist veraltet - bitte neu öffnen"}},
        {"restore_done3ds", {"Backup loaded", "Backup geladen"}},
        {"restore_done",
         {"Backup loaded into Azahar and onto the 3DS",
          "Backup in Azahar und auf den 3DS geladen"}},
        {"restore_failed", {"Backup not loaded", "Backup nicht geladen"}},
        {"connect", {"Connect to 3DS...", "Mit 3DS verbinden..."}},
        {"disconnect", {"Disconnect", "Trennen"}},
        {"autoconnect", {"Connect automatically on start", "Beim Start automatisch verbinden"}},
        {"update_none", {"none", "keins"}},
        {"update_encrypted",
         {"v%1, but encrypted - Azahar cannot use it",
          "v%1, aber verschlüsselt – Azahar kann es nicht nutzen"}},
        {"update_differ_title", {"Different update", "Anderes Update"}},
        {"update_differ",
         {"The game's update differs: on the 3DS %1, on the PC %2.\n\nA save written by a newer "
          "version can be a problem for an older one. Start anyway?\n\n(The same version on both: "
          "install the update on the PC too.)",
          "Das Update des Spiels ist verschieden: auf dem 3DS %1, am PC %2.\n\nEin Spielstand, den "
          "eine neuere Version geschrieben hat, kann in einer älteren Probleme machen. Trotzdem "
          "starten?\n\n(Gleiche Version auf beiden: das Update auch am PC installieren.)"}},
        {"opt_use_saved",
         {"On start try all saved 3DS", "Beim Start alle gespeicherten 3DS versuchen"}},
        {"edit_saved", {"Saved 3DS...", "Gespeicherte 3DS..."}},
        {"edit_saved_title", {"Saved 3DS", "Gespeicherte 3DS"}},
        {"edit_saved_intro",
         {"With \"On start try all saved 3DS\" on, connecting on start tries these one after the "
          "other until one answers. \"Connect...\" still connects to the one address typed.",
          "Ist „Beim Start alle gespeicherten 3DS versuchen“ an, versucht das Verbinden beim Start "
          "diese "
          "nacheinander, bis einer antwortet. „Verbinden...“ verbindet weiter mit der einen "
          "eingegebenen Adresse."}},
        {"saved_name", {"Name", "Name"}},
        {"saved_ip", {"IP address", "IP-Adresse"}},
        {"saved_add", {"Add", "Hinzufügen"}},
        {"saved_remove", {"Remove", "Entfernen"}},
        {"opt_find3ds",
         {"Look for the 3DS on the network when it does not answer",
          "3DS im Netz suchen, wenn er nicht antwortet"}},
        {"found_3ds",
         {"3DS found at %1 - connecting there", "3DS unter %1 gefunden – verbinde dorthin"}},
        {"ask_ip_title", {"Connect to 3DS", "Mit 3DS verbinden"}},
        {"ask_ip",
         {"IP address of the 3DS (shown at the top of the 3DS screen in the 3DS Link app):",
          "IP-Adresse des 3DS (steht oben auf dem 3DS-Bildschirm in der 3DS-Link-App):"}},
        {"connected", {"3DS connected (%1, %2)", "3DS verbunden (%1, %2)"}},
        {"lost",
         {"Connection to the 3DS lost - reconnecting...",
          "Verbindung zum 3DS verloren - verbinde neu..."}},
        {"badaddr", {"Invalid address: %1", "Ungültige Adresse: %1"}},
        {"no_answer",
         {"No answer from the 3DS at %1. Is 3DS Link running there, is the address right (it "
          "is shown at the top of the 3DS), and is no VPN on? Trying on.",
          "Keine Antwort vom 3DS unter %1. Läuft dort 3DS Link, stimmt die Adresse (sie steht "
          "oben auf dem 3DS), und ist kein VPN an? Es wird weiter versucht."}},
        {"status_no_answer",
         {"no answer - 3DS Link running there? Address right? VPN off?",
          "keine Antwort – 3DS Link an? Adresse richtig? VPN aus?"}},
        {"status_no_answer_net",
         {"no answer - this PC is in another network (VPN?)",
          "keine Antwort – dieser PC ist in einem anderen Netz (VPN?)"}},
        {"no_answer_net",
         {"No answer from the 3DS at %1. This PC is in another network (its address: %2) - is "
          "a VPN on, or is the 3DS in another WiFi? Trying on.",
          "Keine Antwort vom 3DS unter %1. Dieser PC ist in einem anderen Netz (seine Adresse: "
          "%2) – ist ein VPN an oder der 3DS in einem anderen WLAN? Es wird weiter versucht."}},
        {"version",
         {"The 3DS Link app on the 3DS does not match this Azahar version. Please "
          "install the matching app.",
          "Die 3DS-Link-App auf dem 3DS passt nicht zu dieser Azahar-Version. Bitte "
          "die passende App installieren."}},
        {"status_connecting", {"3DS: connecting...", "3DS: verbinde..."}},
        {"status_on", {"3DS: connected", "3DS: verbunden"}},
        {"status_closed", {"3DS: closed", "3DS: zugeklappt"}},
        {"battery", {"battery %1%", "Akku %1 %"}},
        {"charging", {"charging", "lädt"}},
        {"status_3ds", {"Azahar: connected", "Azahar: verbunden"}},
        {"clock_set",
         {"Azahar now uses the clock of the 3DS (%1)",
          "Azahar nutzt jetzt die Uhrzeit des 3DS (%1)"}},
        {"clock_restart",
         {"Azahar now uses the clock of the 3DS (%1) - restart the game for it",
          "Azahar nutzt jetzt die Uhrzeit des 3DS (%1) - dafür das Spiel neu starten"}},
        {"clock_old_app",
         {"For the clock, please update the 3DS Link app on the 3DS",
          "Für die Uhrzeit bitte die 3DS-Link-App auf dem 3DS aktualisieren"}},
        {"save_ask_title", {"Save from the 3DS?", "Spielstand vom 3DS?"}},
        {"save_ask",
         {"The 3DS is connected. Load the save of this game from the 3DS?\n\n"
          "Azahar's save is kept as a backup first. Nothing is written to the 3DS.",
          "Der 3DS ist verbunden. Den Spielstand dieses Spiels vom 3DS laden?\n\n"
          "Azahars Spielstand wird vorher als Backup aufgehoben. Auf den 3DS wird nichts "
          "geschrieben."}},
        {"save_ask_load", {"Load from the 3DS", "Vom 3DS laden"}},
        {"save_ask_pc", {"Use the PC save", "PC-Spielstand nutzen"}},
        {"save_progress_title", {"3DS Link", "3DS Link"}},
        {"save_reading", {"Reading the save", "Lese Spielstand"}},
        {"save_reading_ext", {"Reading extra data", "Lese Extradaten"}},
        {"save_arc_save", {"save", "Spielstand"}},
        {"save_arc_ext", {"extra data", "Extradaten"}},
        {"save_backup", {"Making the backup...", "Lege das Backup an..."}},
        {"save_writing",
         {"Putting the save into Azahar...", "Übernehme den Spielstand in Azahar..."}},
        {"save_done", {"Save loaded from the 3DS (%1 KB)", "Spielstand vom 3DS geladen (%1 KB)"}},
        {"save_done_ext",
         {"Save and extra data loaded from the 3DS (%1 KB)",
          "Spielstand und Extradaten vom 3DS geladen (%1 KB)"}},
        {"save_same",
         {"The save in Azahar is already the one on the 3DS",
          "Der Spielstand in Azahar ist schon der vom 3DS"}},
        {"save_none",
         {"The 3DS has no save for this game (title ID %1). Starting with the PC "
          "save.",
          "Auf dem 3DS gibt es keinen Spielstand für dieses Spiel (Title-ID %1). Es "
          "startet mit dem Spielstand vom PC."}},
        {"save_diag",
         {"Installed on the 3DS: %1. Codes of the 3DS: %2",
          "Auf dem 3DS installiert: %1. Codes des 3DS: %2"}},
        {"yes_sd", {"yes (SD card)", "ja (SD-Karte)"}},
        {"yes_card", {"yes (game card)", "ja (Modul)"}},
        {"no", {"no", "nein"}},
        {"save_failed_title", {"Save from the 3DS", "Spielstand vom 3DS"}},
        {"save_failed",
         {"The save could not be loaded from the 3DS:\n%1\n\nAzahar's save is "
          "unchanged. Start with it?",
          "Der Spielstand konnte nicht vom 3DS geladen werden:\n%1\n\nAzahars "
          "Spielstand ist unverändert. Damit starten?"}},
        {"save_conn_lost",
         {"the connection to the 3DS was lost", "die Verbindung zum 3DS ist abgebrochen"}},
        {"save_old_app",
         {"the 3DS Link app on the 3DS is too old", "die 3DS-Link-App auf dem 3DS ist zu alt"}},
        {"save_read_failed", {"reading failed", "Lesen fehlgeschlagen"}},
        {"save_bad_name", {"unusual file name", "ungewöhnlicher Dateiname"}},
        {"save_write_failed", {"could not write %1", "konnte %1 nicht schreiben"}},
        {"sys_done",
         {"System data taken from the 3DS (%1 parts: Mii graphics, fonts, ...) - "
          "restart the game for it",
          "Systemdaten vom 3DS übernommen (%1 Teile: Mii-Grafik, Schrift, ...) - "
          "dafür das Spiel neu starten"}},
        {"sys_denied",
         {"The 3DS Link app may not read the system data",
          "Die 3DS-Link-App darf die Systemdaten nicht lesen"}},
        {"sys_old_app",
         {"For the system data, please update the 3DS Link app on the 3DS",
          "Für die Systemdaten bitte die 3DS-Link-App auf dem 3DS aktualisieren"}},
        {"settings", {"Settings", "Einstellungen"}},
        {"opt_clock", {"Clock (on every connect)", "Uhrzeit (bei jedem Verbinden)"}},
        {"opt_miis", {"Miis (on every connect)", "Miis (bei jedem Verbinden)"}},
        {"opt_sys",
         {"Missing system data (Mii graphics, fonts)",
          "Fehlende Systemdaten (Mii-Grafik, Schriften)"}},
        {"take_console", {"System data now...", "Systemdaten jetzt..."}},
        {"take_console_ask",
         {"Takes from the connected 3DS into Azahar:\n"
          "- its console data: SecureInfo, LocalFriendCodeSeed, movable.sed, and otp.bin from "
          "Luma3DS's backup on the SD card\n"
          "- its settings: user name, birthday, language, country\n\n"
          "This is what Azahar's own \"Set Up System Files\" takes as well. What Azahar had is "
          "kept in Backups\\system first.",
          "Holt vom verbundenen 3DS in Azahar:\n"
          "- seine Konsolendaten: SecureInfo, LocalFriendCodeSeed, movable.sed und otp.bin aus "
          "dem Backup von Luma3DS auf der SD-Karte\n"
          "- seine Einstellungen: Nutzername, Geburtstag, Sprache, Land\n\n"
          "Das übernimmt auch Azahars eigenes „Systemdateien einrichten“. Was Azahar bisher hatte, "
          "kommt vorher nach Backups\\system."}},
        {"take_console_running",
         {"First end the game - the system data is taken only while no game runs.",
          "Erst das Spiel beenden – die Systemdaten werden nur übernommen, solange kein Spiel "
          "läuft."}},
        {"take_console_none", {"Not connected to a 3DS.", "Nicht mit einem 3DS verbunden."}},
        {"take_console_done", {"System data from the 3DS:", "Systemdaten vom 3DS:"}},
        {"sys_taken", {"taken", "übernommen"}},
        {"sys_same", {"already the same", "schon gleich"}},
        {"sys_failed", {"could not be written", "konnte nicht geschrieben werden"}},
        {"sys_missing", {"not found on the 3DS", "auf dem 3DS nicht gefunden"}},
        {"sys_otp_none",
         {"no Luma3DS backup on the SD card (luma/backups)",
          "kein Backup von Luma3DS auf der SD-Karte (luma/backups)"}},
        {"sys_otp_many",
         {"several Luma3DS backups on the SD card - not taken",
          "mehrere Backups von Luma3DS auf der SD-Karte – nicht übernommen"}},
        {"settings_name", {"User name", "Nutzername"}},
        {"settings_birthday", {"Birthday", "Geburtstag"}},
        {"settings_language", {"Language", "Sprache"}},
        {"settings_country", {"Country", "Land"}},
        {"sys_settings_old",
         {"Settings: the 3DS app is too old for this - please update it",
          "Einstellungen: Die 3DS-Link-App ist dafür zu alt – bitte aktualisieren"}},
        {"sys_settings_failed",
         {"Settings: could not be saved", "Einstellungen: konnten nicht gespeichert werden"}},
        {"opt_save", {"Save when a game starts", "Spielstand beim Spielstart"}},
        {"opt_save_ask", {"Ask", "Fragen"}},
        {"opt_save_always", {"Always load from the 3DS", "Immer vom 3DS laden"}},
        {"opt_save_never", {"Never (use the PC save)", "Nie (Spielstand vom PC nutzen)"}},
        {"opt_write",
         {"Write the save back to the 3DS when the game stops",
          "Spielstand beim Beenden auf den 3DS zurückschreiben"}},
        {"opt_write_ask",
         {"Ask before writing when the game stops", "Beim Beenden vor dem Schreiben fragen"}},
        {"opt_write_live",
         {"Also send it to the 3DS whenever the game saves",
          "Auch bei jedem Speichern im Spiel an den 3DS senden"}},
        {"opt_backup_keep",
         {"Backups: keep the newest %1...", "Backups: die neuesten %1 behalten..."}},
        {"opt_backup_keep_ask",
         {"How many of the newest backups of a game are kept:",
          "Wie viele der neuesten Backups eines Spiels aufgehoben werden:"}},
        {"opt_backup_days",
         {"Daily backups: keep %1 days played...", "Tägliche Backups: %1 Spieltage behalten..."}},
        {"opt_backup_days_ask",
         {"Besides the newest backups, the first backup of each day the "
          "game was played is kept, for this many such days (0 = none):",
          "Zusätzlich zu den neuesten Backups wird das erste Backup jedes "
          "Tages, an dem gespielt wurde, aufgehoben - für so viele Spieltage "
          "(0 = keine):"}},
        {"wifi_prio",
         {"WiFi priority (from the next connect)", "WLAN-Priorität (ab der nächsten Verbindung)"}},
        {"wifi_prio_0", {"Picture preferred (default)", "Bild bevorzugt (Standard)"}},
        {"top_quality", {"Quality", "Qualität"}},
        {"video_method", {"Method", "Verfahren"}},
        {"video_method_h264",
         {"Video (H.264) - New 3DS only, smoother (default)",
          "Video (H.264) – nur New 3DS, flüssiger (Standard)"}},
        {"video_method_tiles",
         {"Tiles - any 3DS, without loss", "Kacheln – jeder 3DS, verlustfrei"}},
        {"top_quality_0", {"Sharper", "Schärfer"}},
        {"top_quality_1", {"Balanced (default)", "Ausgewogen (Standard)"}},
        {"top_quality_2", {"Smoother (less data)", "Flüssiger (weniger Daten)"}},
        {"wifi_prio_1", {"Picture low", "Bild niedrig"}},
        {"wifi_prio_2", {"Picture normal", "Bild normal"}},
        {"opt_pc_input",
         {"Keyboard and controllers of the PC also work while the 3DS is connected",
          "Tastatur und Controller am PC auch bei verbundenem 3DS"}},
        {"live_done",
         {"Save sent to the 3DS (checked)", "Spielstand an den 3DS gesendet (geprüft)"}},
        {"live_stopped",
         {"Sending to the 3DS while playing stopped: %1",
          "Senden an den 3DS während des Spielens angehalten: %1"}},
        {"write_title", {"Save to the 3DS", "Spielstand auf den 3DS"}},
        {"write_ask",
         {"Write the save of this game back to the 3DS?\n\nThe save on the 3DS is "
          "kept as a backup on the PC first.",
          "Den Spielstand dieses Spiels auf den 3DS zurückschreiben?\n\nDer "
          "Spielstand auf dem 3DS wird vorher am PC als Backup aufgehoben."}},
        {"write_no_3ds",
         {"The 3DS is not connected: the save was NOT written back to it.",
          "Der 3DS ist nicht verbunden: Der Spielstand wurde NICHT auf ihn "
          "zurückgeschrieben."}},
        {"write_no_base",
         {"The save was not loaded from the 3DS, so it is not written back.",
          "Der Spielstand wurde nicht vom 3DS geladen, darum wird er nicht "
          "zurückgeschrieben."}},
        {"write_nothing", {"The 3DS has this save already", "Der 3DS hat diesen Spielstand schon"}},
        {"vc_saving",
         {"Waiting until the game has written its save...",
          "Warte, bis das Spiel den Spielstand geschrieben hat..."}},
        {"write_checking",
         {"Checking the save on the 3DS...", "Prüfe den Spielstand auf dem 3DS..."}},
        {"write_conflict",
         {"The save on the 3DS changed since it was loaded (played on the 3DS "
          "meanwhile?). Nothing was written; both saves are unchanged.",
          "Der Spielstand auf dem 3DS hat sich seit dem Laden geändert "
          "(zwischendurch auf dem 3DS gespielt?). Es wurde nichts geschrieben, "
          "beide Spielstände sind unverändert."}},
        {"write_writing", {"Writing", "Schreibe"}},
        {"restore_busy",
         {"A backup is being put back - start the game in a moment.",
          "Ein Backup wird gerade zurückgespielt - das Spiel gleich noch einmal starten."}},
        {"write_changing",
         {"the game is saving right now - again in a moment",
          "das Spiel speichert gerade - gleich noch einmal"}},
        {"write_protected",
         {"this game's save is never written to the 3DS",
          "der Spielstand dieses Spiels wird nie auf den 3DS geschrieben"}},
        {"write_ext_failed",
         {"Extra data not written to the 3DS (%1). Backup: %2",
          "Extradaten nicht auf den 3DS geschrieben (%1). Backup: %2"}},
        {"write_ext_failed_save_ok",
         {"Save written to the 3DS, but not its extra data (%1). Backup: %2",
          "Spielstand auf dem 3DS, Extradaten aber nicht (%1). Backup: %2"}},
        {"write_verifying", {"Checking what was written...", "Prüfe das Geschriebene..."}},
        {"write_verify_failed",
         {"what was written did not check out; the 3DS keeps its save",
          "das Geschriebene stimmte nicht; der 3DS behält seinen Spielstand"}},
        {"save_write_3ds_failed",
         {"writing to the 3DS failed", "Schreiben auf den 3DS fehlgeschlagen"}},
        {"write_done",
         {"Save written back to the 3DS (checked)",
          "Spielstand auf den 3DS zurückgeschrieben (geprüft)"}},
        {"write_failed",
         {"The save could not be written to the 3DS:\n%1",
          "Der Spielstand konnte nicht auf den 3DS geschrieben werden:\n%1"}},
        {"repair",
         {"Repair the save on the 3DS (\"save damaged\")...",
          "Spielstand auf dem 3DS reparieren („Speicherdaten defekt“)..."}},
        {"repair_ask",
         {"Delete the secure value of the save of %1 on the 3DS?\n\nUse this when "
          "the game on the 3DS calls a save written back from Azahar damaged. The "
          "save itself is not changed.",
          "Den Prüfwert (Secure Value) des Spielstands von %1 auf dem 3DS "
          "löschen?\n\nDas hilft, wenn das Spiel auf dem 3DS einen von Azahar "
          "zurückgeschriebenen Spielstand als defekt meldet. Der Spielstand selbst "
          "wird nicht verändert."}},
        {"repair_busy",
         {"The 3DS is just reading or writing a save. Try again in a moment.",
          "Auf dem 3DS wird gerade ein Spielstand gelesen oder geschrieben. Gleich noch einmal "
          "versuchen."}},
        {"repair_none",
         {"No game yet: load a save from the 3DS first.",
          "Noch kein Spiel: zuerst einen Spielstand vom 3DS laden."}},
        {"repair_done",
         {"Done - start the game on the 3DS", "Erledigt - jetzt das Spiel auf dem 3DS starten"}},
        {"repair_failed",
         {"Did not work (%1). Is the 3DS connected and the app up to date?",
          "Hat nicht geklappt (%1). Ist der 3DS verbunden und die App aktuell?"}},
        {"miisync", {"Take the Miis from the 3DS now", "Miis jetzt vom 3DS übernehmen"}},
        {"mii_done",
         {"Miis taken from the 3DS (Mii Maker)", "Miis vom 3DS übernommen (Mii-Maker)"}},
        {"mii_same",
         {"The Miis are already the same as on the 3DS",
          "Die Miis sind schon dieselben wie auf dem 3DS"}},
        {"mii_failed",
         {"Could not read the Miis from the 3DS (%1)", "Konnte die Miis nicht vom 3DS lesen (%1)"}},
        {"mii_old_app",
         {"For the Miis, please update the 3DS Link app on the 3DS",
          "Für die Miis bitte die 3DS-Link-App auf dem 3DS aktualisieren"}},
    };
    const bool german = Language() == "de";
    const auto it = texts.find(key);
    if (it == texts.end()) {
        return key;
    }
    return german ? it->second.de : it->second.en;
}

Client::Client() {
    NetInit();
    linkGfInit(); // the Reed-Solomon tables, before any thread uses them
}

Client::~Client() {
    Disconnect();
}

std::string Client::GetHost() {
    std::scoped_lock lock{host_mutex};
    return current_host;
}

void Client::Connect(const std::string& host, const std::vector<std::string>& others) {
    Disconnect();
    {
        std::scoped_lock lock{host_mutex};
        current_host = host;
        rotate_hosts = others;
    }
    stop_requested = false;
    state = State::Connecting;
    thread = std::thread(&Client::Worker, this, host);
    video_thread = std::thread(&Client::VideoWorker, this);
}

void Client::Disconnect() {
    stop_requested = true;
    ShutdownTcp(); // a request waiting for the 3DS returns at once
    if (thread.joinable()) {
        thread.join();
    }
    if (video_thread.joinable()) {
        video_thread.join();
    }
    have_video_addr = false;
    CloseSockets();
    state = State::Disconnected;
    Service::HID::LinkController::Clear();
    UpdateCapture();
}

// Azahar's turbo (its speed setting "Turbo") while ZL + ZR are held on the 3DS; with the 3DS
// setting "Sound while fast forwarding: off" muted meanwhile
void Client::SetLinkTurbo(bool on, bool mute) {
    std::scoped_lock lock{turbo_mutex};
    if (on == link_turbo) {
        return;
    }
    link_turbo = on;
    if (on) {
        turbo_was_on = Settings::is_temporary_frame_limit;
        Settings::temporary_frame_limit = Settings::values.turbo_limit.GetValue();
        Settings::is_temporary_frame_limit = true;
        turbo_muted = mute && !Settings::values.audio_muted;
        if (turbo_muted) {
            Settings::values.audio_muted = true;
        }
    } else {
        if (!turbo_was_on) {
            Settings::is_temporary_frame_limit = false;
        }
        if (turbo_muted) {
            Settings::values.audio_muted = false;
            turbo_muted = false;
        }
    }
    Log(on ? "3DS: ZL + ZR - turbo" : "3DS: turbo off");
}

// The turbo settings are Azahar's (its hotkey changes them on the GUI thread): the wish goes
// there, the input thread never writes them itself
void Client::WantLinkTurbo(bool on, bool mute) {
    const int want = (on ? 1 : 0) | (mute ? 2 : 0);
    if (turbo_want.exchange(want) == want) {
        return;
    }
    QCoreApplication* app = QCoreApplication::instance();
    if (!app) {
        SetLinkTurbo(on, mute);
        return;
    }
    QMetaObject::invokeMethod(
        app,
        [this] {
            const int w = turbo_want.load();
            SetLinkTurbo((w & 1) != 0, (w & 2) != 0);
        },
        Qt::QueuedConnection);
}

void Client::ShutdownTcp() {
    tcp_abort = true; // (before the shutdown: a wait woken by it sees the flag)
    std::scoped_lock lock{sock_mutex};
    const intptr_t s = tcp_live.load();
    if (s != -1) {
        shutdown(static_cast<sock_t>(s),
#ifdef _WIN32
                 SD_BOTH
#else
                 SHUT_RDWR
#endif
        );
    }
}

void Client::CloseSockets() {
    WantLinkTurbo(false, false); // (the connection ends while ZL + ZR are held)
    std::scoped_lock lock{req_mutex, udp_mutex};
    if (tcp_sock != -1) {
        std::scoped_lock slock{sock_mutex};
        closesock(static_cast<sock_t>(tcp_sock));
        tcp_sock = -1;
        tcp_live = -1;
    }
    tcp_dead = false;
    if (udp_sock != -1) {
        closesock(static_cast<sock_t>(udp_sock));
        udp_sock = -1;
    }
    if (echo_sock != -1) {
        closesock(static_cast<sock_t>(echo_sock));
        echo_sock = -1;
    }
}

// Marks a UDP socket's packets to `to` with a WiFi priority class: "voice" (top) or
// "video" (second; above the other devices' normal traffic, below the buttons). Returns "" or what went wrong.
std::string Client::MarkQos(intptr_t sock, const void* to_sockaddr_in, bool voice, bool background) {
    sockaddr_in to;
    std::memcpy(&to, to_sockaddr_in, sizeof(to));
#ifdef _WIN32
    static HANDLE qos = nullptr;
    if (!qos) {
        QOS_VERSION version{1, 0};
        if (!QOSCreateHandle(&version, &qos)) {
            qos = nullptr;
            return fmt::format("QOSCreateHandle {}", GetLastError());
        }
    }
    QOS_FLOWID flow = 0;
    sockaddr_in dest = to;
    if (!QOSAddSocketToFlow(qos, static_cast<SOCKET>(sock), reinterpret_cast<PSOCKADDR>(&dest),
                            voice        ? QOSTrafficTypeVoice
                            : background ? QOSTrafficTypeBackground
                                         : QOSTrafficTypeAudioVideo,
                            QOS_NON_ADAPTIVE_FLOW, &flow)) {
        return fmt::format("{}", GetLastError());
    }
    return "";
#else
    (void)to;
    const int tos = voice ? 0xC0 : background ? 0x20 : 0xA0;
    if (setsockopt(static_cast<sock_t>(sock), IPPROTO_IP, IP_TOS, &tos, sizeof(tos)) != 0) {
        return fmt::format("{}", errno);
    }
    return "";
#endif
}

static std::atomic<uint32_t> g_muted_notes{0};
bool NoteShown(Note n) {
    return n == Note::Always || !(g_muted_notes.load() & (1u << static_cast<int>(n)));
}
void SetNoteShown(Note n, bool shown) {
    if (shown) {
        g_muted_notes &= ~(1u << static_cast<int>(n));
    } else {
        g_muted_notes |= 1u << static_cast<int>(n);
    }
}

// the options and the time jump (LinkOptionsExt): what the 3DS needs from us
std::vector<uint8_t> Client::OptionsPayload() const {
    std::vector<uint8_t> p(4 + sizeof(LinkOptionsExt));
    const uint32_t opts = options.load();
    std::memcpy(p.data(), &opts, 4);
    LinkOptionsExt ext{};
    ext.timeJump = time_jump.load();
    // the PC's local time (time zone, summer time) as ms since 1900 "as if UTC"
    const QDateTime now = QDateTime::currentDateTime();
    ext.pcLocalMs = now.toMSecsSinceEpoch() + static_cast<int64_t>(now.offsetFromUtc()) * 1000 +
                    2208988800000LL;
    std::memcpy(p.data() + 4, &ext, sizeof(ext));
    return p;
}

// (the connection thread sends them, again and again until the connection is free)
void Client::SetOptions(uint32_t opts) {
    if (options.exchange(opts) == opts) {
        return;
    }
    options_dirty = true;
}

void Client::SetTimeJump(int64_t seconds) {
    if (time_jump.exchange(seconds) == seconds) {
        return;
    }
    options_dirty = true;
}

void Client::PushMessage(const std::string& msg, Note kind) {
    if (!NoteShown(kind)) {
        return;
    }
    std::scoped_lock lock{msg_mutex};
    messages.push_back(msg);
    while (messages.size() > 8) {
        messages.pop_front();
    }
}

std::string Client::ConnectHint() {
    std::scoped_lock lock{msg_mutex};
    return connect_hint;
}

bool Client::PopMessage(std::string& msg) {
    std::scoped_lock lock{msg_mutex};
    if (messages.empty()) {
        return false;
    }
    msg = messages.front();
    messages.pop_front();
    return true;
}

void Client::SetGameName(const std::string& name) {
    std::scoped_lock lock{session_mutex};
    if (name != game_name) {
        game_name = name;
        session_dirty = true;
    }
}

void Client::SetLibrary(const std::string& text) {
    std::scoped_lock lock{library_mutex};
    if (text != library_text) {
        library_text = text;
        library_dirty = true;
    }
}

bool Client::Ask(uint32_t id, const std::string& text) {
    {
        std::scoped_lock lock{event_mutex};
        if (have_answer && answer_id == id) {
            have_answer = false;
        }
    }
    std::vector<uint8_t> payload(4 + text.size());
    std::memcpy(payload.data(), &id, 4);
    std::memcpy(payload.data() + 4, text.data(), text.size());
    uint16_t status = 0;
    return Request(LINK_CMD_ASK, payload.data(), static_cast<uint32_t>(payload.size()), status) &&
           status == LINK_OK;
}

void Client::CancelAsk(uint32_t id) {
    uint16_t status = 0;
    Request(LINK_CMD_ASK, &id, 4, status);
}

bool Client::TakeAnswer(uint32_t id, int& choice) {
    std::scoped_lock lock{event_mutex};
    if (!have_answer || answer_id != id) {
        return false;
    }
    have_answer = false;
    choice = answer_choice;
    return true;
}

bool Client::SetStatusText(const std::string& text) {
    uint16_t status = 0;
    return Request(LINK_CMD_STATUSTEXT, text.data(), static_cast<uint32_t>(text.size()), status) &&
           status == LINK_OK;
}

bool Client::SendBackupList(uint32_t token, const std::string& text) {
    std::vector<uint8_t> payload(4 + text.size());
    std::memcpy(payload.data(), &token, 4);
    std::memcpy(payload.data() + 4, text.data(), text.size());
    uint16_t status = 0;
    return Request(LINK_CMD_BACKUPLIST, payload.data(), static_cast<uint32_t>(payload.size()),
                   status) &&
           status == LINK_OK;
}

bool Client::TakeBackupListRequest(std::string& path) {
    std::scoped_lock lock{event_mutex};
    if (!bak_list_wanted) {
        return false;
    }
    bak_list_wanted = false;
    path = bak_list_path;
    return true;
}

bool Client::TakeRestoreRequest(std::string& path, int& index, uint32_t& token) {
    std::scoped_lock lock{event_mutex};
    if (!restore_wanted) {
        return false;
    }
    restore_wanted = false;
    path = restore_path;
    index = restore_index;
    token = restore_token;
    return true;
}

bool Client::TakeLaunchRequest(std::string& path) {
    if (!launch_wanted.exchange(false)) {
        return false;
    }
    std::scoped_lock lock{library_mutex};
    path = launch_path;
    return true;
}

// the game list for the 3DS tab (never waits for a busy connection)
void Client::SendLibrary() {
    if (library_unsupported) {
        library_dirty = false;
        return;
    }
    std::string text;
    {
        std::scoped_lock lock{library_mutex};
        text = library_text;
    }
    if (text.size() > LINK_MAX_PAYLOAD) {
        text.resize(text.rfind('\n', LINK_MAX_PAYLOAD - 1) + 1);
    }
    library_dirty = false;
    uint16_t status = 0;
    const int res = TryRequest(LINK_CMD_LIBRARY, text.data(), static_cast<uint32_t>(text.size()),
                               status);
    if (res != 1) {
        library_dirty = true; // try again in a moment
    } else if (status == LINK_ERR_BADCMD) {
        library_unsupported = true;
        Log("library: the 3DS app is too old for the 3DS game list");
    } else {
        Log("library: sent " + std::to_string(text.size()) + " bytes (" + SinceStart() + ")");
    }
}

// tell the 3DS which game runs (never waits for a busy connection)
void Client::SendSession() {
    std::vector<uint8_t> payload(1, 0);
    if (launch_failed.exchange(false)) {
        payload[0] = LINK_SESSION_LAUNCH_DONE;
    }
    {
        std::scoped_lock lock{session_mutex};
        payload.insert(payload.end(), game_name.begin(), game_name.end());
    }
    session_dirty = false;
    uint16_t status = 0;
    if (TryRequest(LINK_CMD_SESSION, payload.data(), static_cast<uint32_t>(payload.size()),
                   status) != 1) {
        session_dirty = true; // try again in a moment
    }
}

Client::ConsoleState Client::GetConsoleState() {
    std::scoped_lock lock{console_mutex};
    return console;
}

// the renderer only draws the extra picture while someone looks at it
void Client::UpdateCapture() {
    const bool on = state.load() == State::Connected && video_wanted.load() && !lid_closed.load() &&
                    !idle.load();
    VideoCore::GetLinkCapture().SetEnabled(on);
}

bool Client::Request(uint16_t cmd, const void* payload, uint32_t len, uint16_t& status,
                     std::vector<uint8_t>* out, int timeout_ms) {
    std::scoped_lock lock{req_mutex};
    // saves and games going over the WiFi make picture packets get lost more often
    if (cmd != LINK_CMD_POLLEVENT && cmd != LINK_CMD_PING) {
        busy_ms = NowMs();
    }
    const bool ok = RequestLocked(cmd, payload, len, status, out, timeout_ms);
    if (cmd != LINK_CMD_POLLEVENT && cmd != LINK_CMD_PING) {
        busy_ms = NowMs();
    }
    return ok;
}

int Client::TryRequest(uint16_t cmd, const void* payload, uint32_t len, uint16_t& status,
                       std::vector<uint8_t>* out) {
    std::unique_lock<std::mutex> lock(req_mutex, std::try_to_lock);
    if (!lock.owns_lock()) {
        return -1;
    }
    return RequestLocked(cmd, payload, len, status, out) ? 1 : 0;
}

bool Client::RequestLocked(uint16_t cmd, const void* payload, uint32_t len, uint16_t& status,
                           std::vector<uint8_t>* out, int timeout_ms) {
    if (tcp_sock == -1 || tcp_dead || tcp_abort) {
        return false;
    }
    const sock_t s = static_cast<sock_t>(tcp_sock);

    LinkHeader h = {};
    h.magic = LINK_MAGIC;
    h.cmd = cmd;
    h.seq = seq++;
    h.len = len;
    bool ok = SendAll(s, &h, sizeof(h), 5000, &tcp_abort) &&
              (len == 0 || SendAll(s, payload, len, 5000, &tcp_abort));
    if (ok) {
        LinkHeader r = {};
        // asking for events is answered at once: a silent 3DS (closed, asleep,
        // out of reach) is noticed after 4 s, so reconnecting starts right away. The
        // greeting too (3 s): a port that takes the connection but never greets (still held
        // by the app's last run, or the 3DS has no free slot) must not cost 30 s a try
        const int wait = timeout_ms > 0                                          ? timeout_ms
                         : (cmd == LINK_CMD_POLLEVENT || cmd == LINK_CMD_PING) ? 4000
                         : cmd == LINK_CMD_HELLO                                ? 3000
                                                                                 : 30000;
        // (while the 3DS copies a game to another emulator, it answers late and sends no buttons)
        slow_request = wait > 4000;
        const bool answered = RecvAll(s, &r, sizeof(r), wait, &tcp_abort);
        if (answered) {
            last_reply_ms = NowMs(); // (before the 3 s count again)
        }
        slow_request = false;
        ok = answered && r.magic == LINK_MAGIC && r.seq == h.seq && r.cmd == (cmd | LINK_RESP) &&
             r.len <= LINK_MAX_PAYLOAD;
        if (ok) {
            std::vector<uint8_t> tmp(r.len);
            ok = r.len == 0 || RecvAll(s, tmp.data(), r.len, std::min(wait, 10000), &tcp_abort);
            if (ok) {
                last_reply_ms = NowMs();
                status = r.status;
                if (out) {
                    out->swap(tmp);
                }
                return true;
            }
        }
    }
    // the connection is broken; the worker notices and reports it. The socket stays open
    // until CloseSockets (ShutdownTcp may use it meanwhile from another thread)
    shutdown(s,
#ifdef _WIN32
             SD_BOTH
#else
             SHUT_RDWR
#endif
    );
    tcp_dead = true;
    return false;
}

// The save of this title is never written on the 3DS from here (not by a write back, a
// restored backup or anything else): only reading it is allowed.
bool Client::WriteForbidden(uint16_t cmd, const LinkArchiveReq& archive) {
    (void)cmd;
    (void)archive;
    return false;   // no title shut out (user 11.12.), see SaveWriteProtected
#if 0
    constexpr uint32_t kProtectedLow = 0x00185A00, kProtectedHigh = 0x00040000;
    if (archive.archive != LINK_ARCHIVE_USER_SAVEDATA || archive.lowId != kProtectedLow ||
        archive.highId != kProtectedHigh) {
        return false;
    }
    // ARCCOMMIT with offset 1 throws changes away: harmless
    return cmd == LINK_CMD_ARCWRITE || cmd == LINK_CMD_ARCDELETE || cmd == LINK_CMD_ARCMKDIR ||
           (cmd == LINK_CMD_ARCCOMMIT && archive.offset != 1);
#endif
}

int Client::PollEvents() {
    uint16_t status = 0;
    std::vector<uint8_t> out;
    const int res = TryRequest(LINK_CMD_POLLEVENT, nullptr, 0, status, &out);
    poll_waiting = res == -1; // the play time exchange then lets it go first (a game picked)
    if (res != 1 || status != LINK_OK) {
        return res;
    }
    if (out.size() < sizeof(LinkEvent)) {
        return 1;
    }
    LinkEvent ev;
    std::memcpy(&ev, out.data(), sizeof(ev));
    if (ev.type == LINK_EVENT_VIDEO) {
        const bool on = ev.reserved != 0;
        if (on && !video_wanted) {
            video_resync = true; // the 3DS has nothing: send everything
        }
        video_wanted = on;
        UpdateCapture();
    }
    if (ev.type == LINK_EVENT_LAUNCH) {
        // a game picked on the 3DS: the path from our own game list
        const size_t len = std::min<size_t>(ev.romPathLen, out.size() - sizeof(ev));
        {
            std::scoped_lock lock{library_mutex};
            launch_path.assign(reinterpret_cast<const char*>(out.data() + sizeof(ev)), len);
        }
        launch_wanted = true;
        Log("3DS: start " + std::string(reinterpret_cast<const char*>(out.data() + sizeof(ev)), len));
    } else if (ev.type == LINK_EVENT_SCREENSHOT) {
        screenshot_wanted = static_cast<int>(ev.reserved < LINK_SHOT_MODES ? ev.reserved : LINK_SHOT_BOTH);
        Log("3DS: screenshot");
    } else if (ev.type == LINK_EVENT_STOPGAME) {
        stop_game_wanted = true;
        Log("3DS: end the game");
    } else if (ev.type == LINK_EVENT_RESUME) {
        resume_wanted = true; // back in the game on the 3DS
    } else if (ev.type == LINK_EVENT_LIBRARY) {
        library_wanted = true;
    } else if (ev.type == LINK_EVENT_ANSWER) {
        std::scoped_lock lock{event_mutex};
        have_answer = true;
        answer_id = ev.romSize;
        answer_choice = static_cast<int>(ev.reserved);
    } else if (ev.type == LINK_EVENT_BACKUPS || ev.type == LINK_EVENT_RESTORE) {
        const size_t len = std::min<size_t>(ev.romPathLen, out.size() - sizeof(ev));
        const std::string path(reinterpret_cast<const char*>(out.data() + sizeof(ev)), len);
        std::scoped_lock lock{event_mutex};
        if (ev.type == LINK_EVENT_BACKUPS) {
            bak_list_wanted = true;
            bak_list_path = path;
        } else {
            restore_wanted = true;
            restore_path = path;
            restore_index = static_cast<int>(ev.reserved);
            restore_token = ev.romSize;
        }
    }
    // other events (screenshots...) are melonDS features
    return 1;
}

// The clock of the 3DS: Azahar runs on the same time, so games that remember when they
// were played (and punish a clock that went back) see no jump.
void Client::ReadConsoleClock() {
    uint16_t status = 0;
    std::vector<uint8_t> out;
    if (!Request(LINK_CMD_GETTIME, nullptr, 0, status, &out)) {
        return;
    }
    if (status == LINK_ERR_BADCMD) {
        PushMessage(Text("clock_old_app"));
        return;
    }
    if (status != LINK_OK || out.size() < 8) {
        return;
    }
    uint64_t ms_since_1900 = 0;
    std::memcpy(&ms_since_1900, out.data(), 8);
    constexpr int64_t kSeconds1900To1970 = 2208988800LL;
    const int64_t console = static_cast<int64_t>(ms_since_1900 / 1000) - kSeconds1900To1970;
    const int64_t pc = std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
    uint64_t user_offset = 0;
    if (out.size() >= 16) {
        std::memcpy(&user_offset, out.data() + 8, 8);
    }
    const bool has_user_offset = out.size() >= 16 && user_offset != LINK_TIME_UNKNOWN;
    clock_user_offset = user_offset;
    clock_has_user_offset = has_user_offset;
    clock_delta = console - pc;
    clock_new = true;
    Log("clock: 3DS minus PC (UTC) = " + std::to_string(console - pc) + " s" +
        (has_user_offset ? ", user time offset " + std::to_string(static_cast<int64_t>(user_offset))
                         : std::string(", user time offset unknown (old app)")));
    if (out.size() >= 40) {
        // the clock values next to each other, to find out what they mean
        uint64_t v[5] = {};
        std::memcpy(v, out.data(), sizeof(v));
        const auto as_text = [](uint64_t ms) {
            if (ms == LINK_TIME_UNKNOWN) {
                return std::string("?");
            }
            const std::time_t t = static_cast<std::time_t>(ms / 1000 - 2208988800ULL);
            std::tm tm{};
#ifdef _WIN32
            gmtime_s(&tm, &t);
#else
            gmtime_r(&t, &tm);
#endif
            char buf[32];
            std::strftime(buf, sizeof(buf), "%d.%m.%Y %H:%M:%S", &tm);
            return std::string(buf);
        };
        const auto diff = [](uint64_t a, uint64_t b) {
            if (a == LINK_TIME_UNKNOWN || b == LINK_TIME_UNKNOWN) {
                return std::string("?");
            }
            char buf[64];
            const int64_t d = static_cast<int64_t>(a - b);
            std::snprintf(buf, sizeof(buf), "%lld ms (%.2f h)", static_cast<long long>(d),
                          static_cast<double>(d) / 3'600'000.0);
            return std::string(buf);
        };
        Log("clock: shown " + as_text(v[0]) + " | RTC registers " + as_text(v[2]) +
            " | RTC as the system reads it " + as_text(v[3]));
        Log("clock: shown - RTC registers = " + diff(v[0], v[2]) +
            ", shown - system RTC = " + diff(v[0], v[3]) +
            ", system RTC - RTC registers = " + diff(v[3], v[2]));
        Log("clock: block 0x30001 = " +
            (v[1] == LINK_TIME_UNKNOWN ? std::string("?")
                                       : std::to_string(static_cast<int64_t>(v[1]))) +
            ", block 0x30002 = " +
            (v[4] == LINK_TIME_UNKNOWN ? std::string("?")
                                       : std::to_string(static_cast<int64_t>(v[4]))));
    }
}

// The Mii database of the 3DS (shared extdata F000000B, /CFL_DB.dat) goes to the place
// where Azahar's Mii selector reads it. Games like Pokemon Rumble World need a Mii.
void Client::NoteArcResult(uint16_t status, const std::vector<uint8_t>& out) {
    uint32_t code = 0;
    std::string name;
    if (status != LINK_OK && out.size() >= 4) {
        std::memcpy(&code, out.data(), 4);
        name.assign(reinterpret_cast<const char*>(out.data()) + 4, out.size() - 4);
    }
    last_arc_result = code;
    std::scoped_lock lock{last_arc_mutex};
    last_arc_name = std::move(name);
}

int Client::TitleVersion(uint64_t title_id, uint16_t& version) {
    uint16_t status = 0;
    std::vector<uint8_t> out;
    // (asked on the GUI thread before a game starts; the 3DS answers in milliseconds - a timeout
    // ends the connection, so not too short)
    if (!Request(LINK_CMD_TITLEVER, &title_id, sizeof(title_id), status, &out, 6000)) {
        return -1;
    }
    if (status == LINK_ERR_NOTFOUND) {
        return 0;
    }
    if (status != LINK_OK || out.size() < 2) {
        return -1;
    }
    std::memcpy(&version, out.data(), 2);
    return 1;
}

bool Client::Titles(std::vector<uint64_t>& sd, std::vector<uint64_t>& card, uint16_t& status) {
    std::vector<uint8_t> out;
    if (!Request(LINK_CMD_TITLES, nullptr, 0, status, &out)) {
        return false;
    }
    sd.clear();
    card.clear();
    size_t pos = 0;
    for (auto* list : {&sd, &card}) {
        if (status != LINK_OK || pos + 4 > out.size()) {
            break;
        }
        uint32_t n = 0;
        std::memcpy(&n, out.data() + pos, 4);
        pos += 4;
        for (uint32_t i = 0; i < n && pos + 8 <= out.size(); i++, pos += 8) {
            uint64_t id = 0;
            std::memcpy(&id, out.data() + pos, 8);
            list->push_back(id);
        }
    }
    return true;
}

bool Client::ArcList(const LinkArchiveReq& archive, const std::string& dir,
                     std::vector<DirEntry>& entries, uint16_t& status, bool with_hash) {
    std::vector<uint8_t> req(sizeof(archive));
    std::memcpy(req.data(), &archive, sizeof(archive));
    req.insert(req.end(), dir.begin(), dir.end());
    std::vector<uint8_t> out;
    if (!Request(with_hash ? LINK_CMD_ARCLISTHASH : LINK_CMD_ARCLIST, req.data(),
                 static_cast<uint32_t>(req.size()), status, &out)) {
        return false;
    }
    NoteArcResult(status, out);
    entries.clear();
    size_t pos = 0;
    while (status == LINK_OK && pos + sizeof(LinkDirEntry) <= out.size()) {
        LinkDirEntry de;
        std::memcpy(&de, out.data() + pos, sizeof(de));
        pos += sizeof(de);
        if (pos + de.nameLen > out.size()) {
            break;
        }
        DirEntry e;
        e.name.assign(reinterpret_cast<const char*>(out.data() + pos), de.nameLen);
        e.is_dir = de.isDir != 0;
        e.size = de.size;
        pos += de.nameLen;
        if (with_hash) {
            if (pos + 8 > out.size()) {
                break;
            }
            std::memcpy(&e.hash, out.data() + pos, 8);
            pos += 8;
        }
        entries.push_back(std::move(e));
    }
    if (status == LINK_OK && pos != out.size()) {
        // a cut-off answer: a partial list would make an import miss files
        status = LINK_ERR_IO;
    }
    return true;
}

namespace {
// one LinkArcChunk answer into `data` (appended); false = broken answer
bool TakeChunk(const std::vector<uint8_t>& part, std::vector<uint8_t>& data, uint32_t& total) {
    LinkArcChunk c;
    if (part.size() < sizeof(c)) {
        return false;
    }
    std::memcpy(&c, part.data(), sizeof(c));
    if (c.totalSize > 64 * 1024 * 1024 || c.rawLen > LINK_ARCZ_MAX_CHUNK) {
        return false;
    }
    total = c.totalSize;
    const size_t at = data.size();
    data.resize(at + c.rawLen);
    const char* src = reinterpret_cast<const char*>(part.data() + sizeof(c));
    const int src_len = static_cast<int>(part.size() - sizeof(c));
    if (c.mode == LINK_BLOCK_LZ4) {
        return LZ4_decompress_safe(src, reinterpret_cast<char*>(data.data() + at), src_len,
                                   static_cast<int>(c.rawLen)) == static_cast<int>(c.rawLen);
    }
    if (c.mode != LINK_BLOCK_RAW || static_cast<uint32_t>(src_len) != c.rawLen) {
        return false;
    }
    if (c.rawLen) {
        std::memcpy(data.data() + at, src, c.rawLen);
    }
    return true;
}
} // namespace

bool Client::ArcWrite(const LinkArchiveReq& archive, const std::string& path,
                      const std::vector<uint8_t>& data, bool create, uint16_t& status) {
    if (WriteForbidden(LINK_CMD_ARCWRITE, archive)) {
        Log("save: write to the protected save refused (" + path + ")");
        last_arc_result = 0;
        status = LINK_ERR_DENIED;
        return true;
    }
    size_t pos = 0;
    do {
        const size_t len = std::min<size_t>(data.size() - pos, LINK_ARCZ_MAX_CHUNK);
        LinkArcWriteReq w{};
        w.archive = archive;
        w.archive.offset = static_cast<uint32_t>(pos);
        w.archive.length = static_cast<uint32_t>(len);
        w.fileSize = static_cast<uint32_t>(data.size());
        w.pathLen = static_cast<uint16_t>(path.size());
        w.flags = (create && pos == 0) ? LINK_AW_CREATE : 0;
        std::vector<uint8_t> req(sizeof(w));
        std::memcpy(req.data(), &w, sizeof(w));
        req.insert(req.end(), path.begin(), path.end());
        req.insert(req.end(), data.begin() + static_cast<std::ptrdiff_t>(pos),
                   data.begin() + static_cast<std::ptrdiff_t>(pos + len));
        std::vector<uint8_t> out;
        if (!Request(LINK_CMD_ARCWRITE, req.data(), static_cast<uint32_t>(req.size()), status,
                     &out)) {
            return false;
        }
        NoteArcResult(status, out);
        if (status != LINK_OK) {
            return true;
        }
        pos += len;
    } while (pos < data.size());
    return true;
}

bool Client::ArcSimple(uint16_t cmd, const LinkArchiveReq& archive, const std::string& path,
                       uint16_t& status) {
    if (WriteForbidden(cmd, archive)) {
        Log("save: change of the protected save refused (" + path + ")");
        last_arc_result = 0;
        status = LINK_ERR_DENIED;
        return true;
    }
    std::vector<uint8_t> req(sizeof(archive));
    std::memcpy(req.data(), &archive, sizeof(archive));
    req.insert(req.end(), path.begin(), path.end());
    std::vector<uint8_t> out;
    if (!Request(cmd, req.data(), static_cast<uint32_t>(req.size()), status, &out)) {
        return false;
    }
    NoteArcResult(status, out);
    return true;
}

bool Client::ArcReadPart(const LinkArchiveReq& archive, const std::string& path, uint32_t offset,
                         uint32_t length, std::vector<uint8_t>& data, uint16_t& status) {
    LinkArchiveReq ar = archive;
    ar.offset = offset;
    ar.length = length;
    std::vector<uint8_t> req(sizeof(ar));
    std::memcpy(req.data(), &ar, sizeof(ar));
    req.insert(req.end(), path.begin(), path.end());
    std::vector<uint8_t> part;
    if (!Request(LINK_CMD_ARCREADZ, req.data(), static_cast<uint32_t>(req.size()), status,
                 &part)) {
        return false;
    }
    data.clear();
    uint32_t total = 0;
    if (status == LINK_OK && !TakeChunk(part, data, total)) {
        status = LINK_ERR_IO;
    }
    if (status != LINK_OK) {
        NoteArcResult(status, part);
    }
    return true;
}

bool Client::ReadSystemRomfs(uint64_t title_id, std::vector<uint8_t>& data, uint16_t& status) {
    data.clear();
    uint32_t total = 0;
    do {
        LinkRomfsReq r{};
        r.titleId = title_id;
        r.mediaType = LINK_MEDIA_NAND;
        r.offset = static_cast<uint32_t>(data.size());
        r.length = LINK_ARCZ_MAX_CHUNK;
        std::vector<uint8_t> part;
        if (!Request(LINK_CMD_SYSROMFS, &r, sizeof(r), status, &part)) {
            return false;
        }
        if (status != LINK_OK) {
            NoteArcResult(status, part);
            return true;
        }
        const size_t before = data.size();
        if (!TakeChunk(part, data, total)) {
            status = LINK_ERR_IO;
            return true;
        }
        if (data.size() == before) {
            break;
        }
    } while (data.size() < total);
    if (data.size() != total) {
        status = LINK_ERR_IO;
    }
    return true;
}

bool Client::ArcHash(const LinkArchiveReq& archive, const std::string& path, uint64_t& size,
                     uint64_t& hash, uint16_t& status) {
    std::vector<uint8_t> req(sizeof(archive));
    std::memcpy(req.data(), &archive, sizeof(archive));
    req.insert(req.end(), path.begin(), path.end());
    std::vector<uint8_t> out;
    if (!Request(LINK_CMD_ARCHASH, req.data(), static_cast<uint32_t>(req.size()), status, &out)) {
        return false;
    }
    NoteArcResult(status, out);
    if (status == LINK_OK) {
        if (out.size() < 16) {
            status = LINK_ERR_IO;
        } else {
            std::memcpy(&size, out.data(), 8);
            std::memcpy(&hash, out.data() + 8, 8);
        }
    }
    return true;
}

bool Client::ArcRead(const LinkArchiveReq& archive, const std::string& path,
                     std::vector<uint8_t>& data, uint16_t& status) {
    data.clear();
    // compressed pieces (saves are often mostly empty); older apps only know ARCREAD
    while (arc_compressed) {
        LinkArchiveReq ar = archive;
        ar.offset = static_cast<uint32_t>(data.size());
        ar.length = LINK_ARCZ_MAX_CHUNK;
        std::vector<uint8_t> req(sizeof(ar));
        std::memcpy(req.data(), &ar, sizeof(ar));
        req.insert(req.end(), path.begin(), path.end());
        std::vector<uint8_t> part;
        if (!Request(LINK_CMD_ARCREADZ, req.data(), static_cast<uint32_t>(req.size()), status,
                     &part)) {
            return false;
        }
        if (status == LINK_ERR_BADCMD) {
            arc_compressed = false;
            data.clear();
            break;
        }
        if (status != LINK_OK) {
            NoteArcResult(status, part);
            return true;
        }
        LinkArcChunk c;
        if (part.size() < sizeof(c)) {
            status = LINK_ERR_IO;
            return true;
        }
        std::memcpy(&c, part.data(), sizeof(c));
        if (c.totalSize > 64 * 1024 * 1024 || c.rawLen > LINK_ARCZ_MAX_CHUNK ||
            data.size() + c.rawLen > c.totalSize) {
            status = LINK_ERR_IO;
            return true;
        }
        const size_t at = data.size();
        data.resize(at + c.rawLen);
        const char* src = reinterpret_cast<const char*>(part.data() + sizeof(c));
        const int src_len = static_cast<int>(part.size() - sizeof(c));
        if (c.mode == LINK_BLOCK_LZ4) {
            if (LZ4_decompress_safe(src, reinterpret_cast<char*>(data.data() + at), src_len,
                                    static_cast<int>(c.rawLen)) != static_cast<int>(c.rawLen)) {
                status = LINK_ERR_IO;
                return true;
            }
        } else if (c.mode == LINK_BLOCK_RAW && static_cast<uint32_t>(src_len) == c.rawLen) {
            if (c.rawLen) {
                std::memcpy(data.data() + at, src, c.rawLen);
            }
        } else {
            status = LINK_ERR_IO;
            return true;
        }
        if (c.rawLen == 0 || data.size() >= c.totalSize) {
            if (data.size() != c.totalSize) {
                status = LINK_ERR_IO;
            }
            return true;
        }
    }
    uint32_t total = 0;
    // in pieces: one answer holds at most LINK_MAX_PAYLOAD
    do {
        LinkArchiveReq ar = archive;
        ar.offset = static_cast<uint32_t>(data.size());
        ar.length = 128 * 1024;
        std::vector<uint8_t> req(sizeof(ar));
        std::memcpy(req.data(), &ar, sizeof(ar));
        req.insert(req.end(), path.begin(), path.end());
        std::vector<uint8_t> part;
        if (!Request(LINK_CMD_ARCREAD, req.data(), static_cast<uint32_t>(req.size()), status,
                     &part)) {
            return false;
        }
        if (status != LINK_OK) {
            NoteArcResult(status, part);
            return true;
        }
        if (part.size() < 4) {
            status = LINK_ERR_IO;
            return true;
        }
        std::memcpy(&total, part.data(), 4);
        if (total > 64 * 1024 * 1024) {
            status = LINK_ERR_IO;
            return true;
        }
        if (part.size() == 4) {
            break;
        }
        data.insert(data.end(), part.begin() + 4, part.end());
    } while (data.size() < total);
    if (data.size() != total) {
        status = LINK_ERR_IO;
    }
    return true;
}

bool Client::ArcInfo(const LinkArchiveReq& archive, LinkFormatInfo& info, uint16_t& status) {
    std::vector<uint8_t> out;
    if (!Request(LINK_CMD_ARCINFO, &archive, sizeof(archive), status, &out)) {
        return false;
    }
    if (status == LINK_OK) {
        if (out.size() < sizeof(info)) {
            status = LINK_ERR_IO;
        } else {
            std::memcpy(&info, out.data(), sizeof(info));
        }
    }
    return true;
}

void Client::SyncMiis(bool report_unchanged) {
    const LinkArchiveReq ar = {LINK_ARCHIVE_SHARED_EXTDATA, LINK_MEDIA_NAND, LINK_MII_EXTDATA_LOW,
                               LINK_MII_EXTDATA_HIGH, 0, 0};
    uint16_t status = 0;
    const std::string dir = FileUtil::GetUserPath(FileUtil::UserPath::NANDDir) +
                            "data/00000000000000000000000000000000/extdata/00048000/F000000B/user/";
    const std::string path = dir + "CFL_DB.dat";
    std::string current;
    if (FileUtil::Exists(path)) {
        FileUtil::ReadFileToString(false, path, current);
    }
    // unchanged on the 3DS (size and checksum, worked out there): nothing to fetch - the
    // whole database took ~11 s over the WiFi on every connect
    if (!current.empty()) {
        uint64_t size = 0, hash = 0;
        uint16_t hst = 0;
        if (!ArcHash(ar, "/CFL_DB.dat", size, hash, hst)) {
            return; // connection gone
        }
        uint64_t mine = LINK_FNV64_INIT;
        for (const char c : current) {
            mine = (mine ^ static_cast<uint8_t>(c)) * LINK_FNV64_PRIME;
        }
        if (hst == LINK_OK && size == current.size() && hash == mine) {
            Log("miis: unchanged on the 3DS");
            if (report_unchanged) {
                PushMessage(Text("mii_same"));
            }
            return;
        }
    }
    std::vector<uint8_t> data;
    if (!ArcRead(ar, "/CFL_DB.dat", data, status)) {
        return; // connection gone; the next connect tries again
    }
    Log("miis: status " + std::to_string(status) + ", " + std::to_string(data.size()) +
        " bytes");
    if (status == LINK_ERR_BADCMD) {
        PushMessage(Text("mii_old_app"));
        return;
    }
    if (status != LINK_OK) {
        PushMessage(Format(Text("mii_failed"), std::to_string(status)));
        return;
    }

    // the database starts with "CFOG"
    if (data.size() < 8 || std::memcmp(data.data(), "CFOG", 4) != 0) {
        PushMessage(Format(Text("mii_failed"), "format"));
        return;
    }

    if (current.size() == data.size() && std::memcmp(current.data(), data.data(), data.size()) == 0) {
        if (report_unchanged) {
            PushMessage(Text("mii_same"));
        }
        return;
    }
    FileUtil::CreateFullPath(dir);
    const std::string keep = path + ".before-3ds-link";
    if (!current.empty() && !FileUtil::Exists(keep)) {
        FileUtil::Copy(path, keep); // Azahar's own Miis, kept once
    }
    const std::string_view bytes(reinterpret_cast<const char*>(data.data()), data.size());
    if (FileUtil::WriteStringToFile(false, path, bytes) != data.size()) {
        PushMessage(Format(Text("mii_failed"), "PC"));
        return;
    }
    PushMessage(Text("mii_done"));
}

// the address this PC would send from to reach `to` (false: no way there at all)
static bool LocalAddressFor(const sockaddr_in& to, uint32_t& local) {
    const sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == static_cast<sock_t>(-1)) {
        return false;
    }
    sockaddr_in t = to;
    t.sin_port = htons(9);
    bool ok = connect(s, reinterpret_cast<sockaddr*>(&t), sizeof(t)) == 0;
    sockaddr_in me = {};
    socklen_t len = sizeof(me);
    ok = ok && getsockname(s, reinterpret_cast<sockaddr*>(&me), &len) == 0;
    closesock(s);
    local = ntohl(me.sin_addr.s_addr);
    return ok && local != 0;
}

namespace {
struct Found3DS {
    std::string ip;
    std::string name;
    std::string console;
};

// Asks the home network for 3DS Link apps: LINK_UDP_FIND as a broadcast to the input port
// (to 255.255.255.255 and to the /24 network this PC sends from); every 3DS app answers.
// only_ip: asks just that address (which console is the connected 3DS)
std::vector<Found3DS> Find3DS(int wait_ms, const std::string& only_ip = std::string()) {
    std::vector<Found3DS> found;
    const sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == static_cast<sock_t>(-1)) {
        return found;
    }
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof(yes));
    sockaddr_in any = {};
    any.sin_family = AF_INET;
    bind(s, reinterpret_cast<sockaddr*>(&any), sizeof(any));
    const uint32_t nonce = static_cast<uint32_t>(NowMs()) ^ 0x5A17C0DEu;
    const uint32_t msg[2] = {LINK_UDP_FIND, nonce};
    std::vector<uint32_t> targets;
    if (!only_ip.empty()) {
        sockaddr_in one = {};
        if (!Resolve(only_ip, LINK_UDP_PORT, one)) {
            closesock(s);
            return found;
        }
        targets.push_back(ntohl(one.sin_addr.s_addr));
    } else {
        targets.push_back(0xFFFFFFFFu);
        sockaddr_in probe = {};
        probe.sin_family = AF_INET;
        probe.sin_addr.s_addr = htonl(0x08080808u); // only to learn this PC's own address
        uint32_t local = 0;
        if (LocalAddressFor(probe, local)) {
            targets.push_back((local & 0xFFFFFF00u) | 0xFFu);
        }
    }
    for (int round = 0; round < 2; round++) {
        for (const uint32_t t : targets) {
            sockaddr_in to = {};
            to.sin_family = AF_INET;
            to.sin_port = htons(LINK_UDP_PORT);
            to.sin_addr.s_addr = htonl(t);
            sendto(s, reinterpret_cast<const char*>(msg), sizeof(msg), 0,
                   reinterpret_cast<sockaddr*>(&to), sizeof(to));
        }
        const int64_t until = NowMs() + wait_ms / 2;
        while (NowMs() < until) {
            fd_set rd;
            FD_ZERO(&rd);
            FD_SET(s, &rd);
            timeval tv = {0, 50000};
            if (select(static_cast<int>(s) + 1, &rd, nullptr, nullptr, &tv) <= 0) {
                continue;
            }
            LinkFindReply r = {};
            sockaddr_in from = {};
            socklen_t flen = sizeof(from);
            const int n = recvfrom(s, reinterpret_cast<char*>(&r), sizeof(r), 0,
                                   reinterpret_cast<sockaddr*>(&from), &flen);
            if (n < static_cast<int>(sizeof(r)) || r.magic != LINK_UDP_HERE || r.nonce != nonce) {
                continue;
            }
            const uint32_t a = ntohl(from.sin_addr.s_addr);
            Found3DS f;
            f.ip = fmt::format("{}.{}.{}.{}", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255);
            f.name.assign(r.name, strnlen(r.name, sizeof(r.name)));
            f.console.assign(r.console, strnlen(r.console, sizeof(r.console)));
            if (std::none_of(found.begin(), found.end(),
                             [&](const Found3DS& x) { return x.ip == f.ip; })) {
                found.push_back(std::move(f));
            }
        }
        if (!found.empty()) {
            break;
        }
    }
    closesock(s);
    return found;
}
} // namespace

void Client::Worker(std::string host) {
    sockaddr_in tcp_addr = {};
    if (!Resolve(host, LINK_TCP_PORT, tcp_addr)) {
        PushMessage(Format(Text("badaddr"), host));
        state = State::Disconnected;
        return;
    }

    {
        std::scoped_lock lock{msg_mutex};
        connect_hint.clear();
    }
    // two windows (or PCs) with Azahar would throw each other off the 3DS without end: one that
    // connects again by itself waits while another one is connected
    static const uint32_t window_id = std::random_device{}() | 1u;
    int quick_losses = 0; // connections in a row that ended at once (an older 3DS app)
    bool ever_connected = false;
    int port_index = 0;      // which of the LINK_TCP_PORTS
    int failed_tries = 0; // no answer in a row (after ~10 s: say why that may be, once)
    // after a connection ended because the 3DS was closed or lost: knock fast for a minute
    // (it is back within seconds of being opened, and its socket restarts come 4 s apart -
    // a knock every 2 s with 1.5 s waits, one port after the other, often missed them)
    constexpr int64_t kFastKnockMs = 600000;   // 10 min: the lid may stay closed a while (a knock every ~0.65 s is cheap on the LAN)
    int64_t fast_until = 0; // knock fast until then (NowMs)
    int64_t lost_at = 0;    // the connection ended (0: not reconnecting after a loss)
    bool console_learned = false; // the connected 3DS was asked which console it is
    int knock_tries = 0;    // tries since then
    int64_t first_answer_at = 0; // the 3DS first answered a knock after that (even "refused")
    unsigned fast_step = 0;
    bool fast = false;      // this try is a fast one
    // no connection or no greeting on this port: the next port, and after a few tries in a
    // row a hint why the 3DS may not answer
    const auto no_answer = [&] {
        port_index = (port_index + 1) % LINK_TCP_PORTS;
        if (failed_tries > 0 && failed_tries % 100 == 0) {
            Log(fmt::format("still no answer from {} after {} tries", host, failed_tries));
        }
        // the setting "look for the 3DS on the network": after a few tries, then about every
        // half minute - the 3DS may have got another address from the router
        // (not while knocking fast after a loss: the 3DS comes back at its address, and the
        // search would only hold the reconnect up)
        bool found_now = false;
        // (after a loss: only once the fast knocking is over - the 3DS may have come back with
        // another address)
        if (option_find && (lost_at == 0 || NowMs() >= fast_until) && !stop_requested &&
            (failed_tries == 3 || (failed_tries > 3 && failed_tries % 40 == 3))) {
            const auto found = Find3DS(1000);
            std::vector<std::string> known, consoles;
            {
                std::scoped_lock lock{host_mutex};
                known = known_hosts;
                consoles = known_consoles;
            }
            // which answer is taken: an address this PC knows, else a 3DS whose console this PC
            // was found with before; the very first time (none known yet) the only one answering.
            // Never a stranger's 3DS on a shared network once this PC knows its own.
            const Found3DS* pick = nullptr;
            for (const auto& f : found) {
                Log(fmt::format("find: {} ({}, {}) answered", f.ip, f.name,
                                f.console.empty() ? "-" : f.console));
            }
            for (const auto& f : found) {
                if (!pick && std::find(known.begin(), known.end(), f.ip) != known.end() &&
                    (consoles.empty() || f.console.empty() ||
                     std::find(consoles.begin(), consoles.end(), f.console) != consoles.end())) {
                    pick = &f;
                }
            }
            for (const auto& f : found) {
                if (!pick && !f.console.empty() &&
                    std::find(consoles.begin(), consoles.end(), f.console) != consoles.end()) {
                    pick = &f;
                }
            }
            if (!pick && consoles.empty() && found.size() == 1) {
                pick = &found[0]; // the first time: the only 3DS on the network
            }
            if (found.empty()) {
                Log("find: no 3DS answered");
            } else if (!pick) {
                Log("find: no 3DS this PC knows answered - none taken");
            } else if (pick->ip != host) {
                sockaddr_in addr = {};
                if (Resolve(pick->ip, LINK_TCP_PORT, addr)) {
                    Log(fmt::format("find: the 3DS is at {} now (was {})", pick->ip, host));
                    host = pick->ip;
                    tcp_addr = addr;
                    port_index = 0;
                    found_now = true;
                    {
                        std::scoped_lock lock{host_mutex};
                        current_host = host;
                        // (tried in turn with the saved ones from now on)
                        if (!rotate_hosts.empty() &&
                            std::find(rotate_hosts.begin(), rotate_hosts.end(), host) ==
                                rotate_hosts.end()) {
                            rotate_hosts.insert(rotate_hosts.begin(), host);
                        }
                    }
                    PushMessage(Format(Text("found_3ds"), host));
                    if (on_host_found) {
                        on_host_found(host, pick->console);
                    }
                }
            }
        }
        // the saved 3DS: while this one does not answer, the next of the list every 3 tries
        // (before the first connection only - once connected, it stays with that 3DS); entries
        // that are no address are passed over
        if (!found_now && !ever_connected && failed_tries > 0 && failed_tries % 3 == 0) {
            std::vector<std::string> list;
            {
                std::scoped_lock lock{host_mutex};
                list = rotate_hosts;
            }
            if (list.size() > 1) {
                auto it = std::find(list.begin(), list.end(), host);
                std::size_t idx = it == list.end() ? list.size() - 1
                                                   : static_cast<std::size_t>(it - list.begin());
                for (std::size_t step = 1; step < list.size(); step++) {
                    const std::string& next = list[(idx + step) % list.size()];
                    sockaddr_in addr = {};
                    if (next != host && Resolve(next, LINK_TCP_PORT, addr)) {
                        if (failed_tries < 30 || failed_tries % 300 < 3) { // (hours: not each)
                            Log(fmt::format("saved 3DS: {} does not answer - trying {}", host,
                                            next));
                        }
                        host = next;
                        tcp_addr = addr;
                        port_index = 0;
                        std::scoped_lock lock{host_mutex};
                        current_host = host;
                        break;
                    }
                }
            }
        }
        if (++failed_tries == 6 && !ever_connected) {
            // no answer: a VPN on the PC (the test: the 3DS was not found at all) or the
            // 3DS in another WiFi - then this PC would go another way than its own network
            uint32_t local = 0;
            const uint32_t target = ntohl(tcp_addr.sin_addr.s_addr);
            const bool same_net =
                LocalAddressFor(tcp_addr, local) && (local >> 8) == (target >> 8);
            const std::string mine = fmt::format("{}.{}.{}.{}", local >> 24,
                                                 (local >> 16) & 255, (local >> 8) & 255,
                                                 local & 255);
            Log(fmt::format("no answer from {} - this PC sends from {}", host,
                            local ? mine : std::string("nowhere (no way there)")));
            const std::string hint = same_net ? Format(Text("no_answer"), host)
                                              : Format(Text("no_answer_net"), host,
                                                       local ? mine : std::string("-"));
            PushMessage(hint);
            // (and next to "connecting..." until it answers: the note alone went by
            // unseen in the status bar)
            std::scoped_lock lock{msg_mutex};
            connect_hint = same_net ? Text("status_no_answer") : Text("status_no_answer_net");
        }
        // try again soon: after the 3DS woke up, every second counts (fast knocking: 200 ms)
        if (fast) {
            for (int i = 0; i < 4 && !stop_requested; i++) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        } else {
            for (int i = 0; i < 5 && !stop_requested; i++) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
    };
    while (!stop_requested) {
        state = State::Connecting;

        // --- TCP connect (non-blocking with a timeout) ---
        // the 3DS takes the first free of LINK_TCP_PORTS (one can stay taken ~60 s after the
        // app ended): the last one that worked first, then the others in turn
        // Fast knocking: the 3DS listens on the first free port, after a restart of its socket
        // service nearly always the first one - that one every other try (0 1 0 2 ...)
        fast = lost_at != 0 && NowMs() < fast_until;
        if (fast) {
            static constexpr int kFastPorts[4] = {0, 1, 0, 2};
            port_index = kFastPorts[fast_step++ % 4] % LINK_TCP_PORTS;
            // and a datagram to its input port: the 3DS counts anything that reaches it as a
            // sign that its socket service works again (it then does not restart it under a
            // connection being made); its check log shows which came first. Not a hello: that
            // would make the 3DS send its buttons to this throwaway socket
            const sock_t ks = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (ks != static_cast<sock_t>(-1)) {
                sockaddr_in ka = tcp_addr;
                ka.sin_port = htons(LINK_UDP_PORT);
                const uint32_t knock = 0;
                sendto(ks, reinterpret_cast<const char*>(&knock), sizeof(knock), 0,
                       reinterpret_cast<sockaddr*>(&ka), sizeof(ka));
                closesock(ks);
            }
        }
        if (lost_at) {
            knock_tries++;
        }
        tcp_addr.sin_port = htons(static_cast<uint16_t>(LINK_TCP_PORT + port_index));
        sock_t ts = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (ts == static_cast<sock_t>(-1)) {
            no_answer();
            continue;
        }
        SetNonBlocking(ts, true);
        connect(ts, reinterpret_cast<sockaddr*>(&tcp_addr), sizeof(tcp_addr));
        // a 3DS in the same WiFi answers far quicker (a few ms; a closed port: refused at once)
        // (fast knocking: 1.2 s on the first port, where the 3DS listens after its socket restart.
        // Right after waking its answer can take longer than 450 ms - a knock given up then
        // left a half-made connection in its queue, and the knocks after it were not answered
        // for 10-20 s; the other ports stay quick)
        bool ok = WaitSock(ts, 1, fast ? (port_index == 0 ? 1200 : 450) : 1500);
        if (ok) {
            int err = 0;
            socklen_t elen = sizeof(err);
            getsockopt(ts, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &elen);
            ok = err == 0;
#ifdef _WIN32
            const bool refused = err == WSAECONNREFUSED;
#else
            const bool refused = err == ECONNREFUSED;
#endif
            // (refused: the 3DS is awake and answers, only not on this port)
            if (lost_at && !first_answer_at && (ok || refused)) {
                first_answer_at = NowMs();
            }
        }
        if (!ok) {
            closesock(ts);
            no_answer();
            continue;
        }
        const int one = 1;
        setsockopt(ts, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
        {
            std::scoped_lock lock{req_mutex, sock_mutex};
            tcp_sock = static_cast<intptr_t>(ts);
            tcp_live = static_cast<intptr_t>(ts);
            tcp_dead = false;
            tcp_abort = false; // (a Disconnect meanwhile: stop_requested, just below)
        }
        if (stop_requested) {
            CloseSockets(); // (Disconnect came between connect and now)
            break;
        }

        // --- HELLO: our version and that we are Azahar ---
        const uint32_t hello_req[4] = {LINK_VERSION, LINK_CLIENT_AZAHAR, window_id,
                                       ever_connected ? LINK_HELLOREQ_POLITE : 0u};
        uint16_t status = 0;
        std::vector<uint8_t> resp;
        const bool hello_ok = Request(LINK_CMD_HELLO, hello_req, sizeof(hello_req), status, &resp);
        if (hello_ok && status == LINK_ERR_VERSION) {
            PushMessage(Text("version"));
            CloseSockets();
            state = State::Disconnected;
            return;
        }
        if (hello_ok && status == LINK_ERR_TIMEJUMP) {
            // a time jump is active on the 3DS: it has to be undone there first. Keep
            // knocking (it reboots after that), the message once
            if (!timejump_told) {
                timejump_told = true;
                Log("3DS: a time jump is active there - waiting until it is undone");
                PushMessage(Text("timejump_3ds"));
            }
            CloseSockets();
            for (int i = 0; i < 30 && !stop_requested; i++) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            continue;
        }
        timejump_told = false;
        if (hello_ok && status == LINK_ERR_BUSY) {
            if (!busy_told) {
                busy_told = true;
                Log("3DS: another Azahar is connected to it - waiting until it is free");
                PushMessage(Text("busy_3ds"));
            }
            CloseSockets();
            for (int i = 0; i < 30 && !stop_requested; i++) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            continue;
        }
        busy_told = false;
        if (!hello_ok || resp.size() < sizeof(LinkHelloResp)) {
            // the 3DS took the connection but gave no greeting (a port still held by the
            // app's last run, or no free slot there): noted, and the next port - waiting here
            // for this one cost ~30 s a try
            static int hello_fails = 0;
            if (++hello_fails % 20 == 1) {
                Log(fmt::format("3DS answered on port {} but no greeting ({}, {} times so far)",
                                LINK_TCP_PORT + port_index, hello_ok ? "too short" : "no reply",
                                hello_fails));
            }
            CloseSockets();
            no_answer();
            continue;
        }
        LinkHelloResp hello;
        std::memcpy(&hello, resp.data(), sizeof(hello));
        video_wanted = (hello.flags & LINK_HELLO_VIDEO_OFF) == 0;
        lid_closed = false;
        idle = false;
        {
            std::scoped_lock lock{console_mutex};
            console.lid_closed = false;
            have_packet = false;
        }

        {
            // the bottom screen: H.264 if the 3DS has the hardware decoder (New 3DS). What it
            // can do goes to the picture's thread before it sends anything to this connection
            uint16_t st = 0;
            std::vector<uint8_t> caps;
            // (we send lost H.264 packets again when the 3DS asks: older apps ignore this)
            const uint32_t pc_caps = LINK_VIDCAP_NACK;
            const bool have_caps = Request(LINK_CMD_VIDEOCAPS, &pc_caps, sizeof(pc_caps), st, &caps) &&
                                   st == LINK_OK && caps.size() >= 4;
            // (a u32: LINK_VIDCAP_TILE_TOP is beyond the first byte)
            uint32_t vc = 0;
            if (have_caps) {
                std::memcpy(&vc, caps.data(), 4);
            }
            VideoCaps c;
            c.h264_supported = H264Encoder::Available() && (vc & LINK_VIDCAP_H264);
            c.tile_rs = (vc & LINK_VIDCAP_TILE_RS) != 0;
            c.tile_ts = (vc & LINK_VIDCAP_TILE_TS) != 0;
            c.tile_lz4 = (vc & LINK_VIDCAP_TILE_LZ4) != 0;
            c.tile_lz4x = (vc & LINK_VIDCAP_TILE_LZ4X) != 0;
            c.top_ok = (vc & LINK_VIDCAP_TOP) != 0;
            c.tile_top = (vc & LINK_VIDCAP_TILE_TOP) != 0;
            c.tile_bc1 = (vc & LINK_VIDCAP_TILE_BC1) != 0;
            c.h264_rs = c.h264_supported && (vc & LINK_VIDCAP_H264_RS) != 0;
            echo_ok = (vc & LINK_VIDCAP_ECHO) != 0;
            nack_3ds = c.h264_supported && (vc & LINK_VIDCAP_NACK) != 0;
            top_wanted = false;
            bottom_off = false;
            menu_pause = false;
            state_known = false;
            slider = 0;
            if (have_caps && caps.size() >= 8) {
                uint32_t tos;
                std::memcpy(&tos, caps.data() + 4, 4);
                Log(tos == 0 ? std::string("WiFi priority: 3DS buttons as voice ok")
                             : fmt::format("WiFi priority: 3DS buttons as voice failed ({})",
                                           static_cast<int32_t>(tos)));
            }
            {
                std::scoped_lock lock{video_mutex};
                caps_pending = c;
                caps_new = true;
            }
            video_resync = true;
            const bool can = c.h264_supported && option_h264;
            Log(std::string("video: ") + (can ? "H.264 (New 3DS hardware decoder)"
                                              : H264Encoder::Available()
                                                    ? "tiles (the 3DS has no H.264 decoder, or "
                                                      "it is switched off)"
                                                    : "tiles (this build has no H.264)"));
        }

        // --- UDP input stream ---
        sockaddr_in udp_addr = tcp_addr;
        udp_addr.sin_port = htons(hello.udpPort);
        const sock_t us = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (us == static_cast<sock_t>(-1)) {
            Log("UDP socket failed - trying again");
            CloseSockets();
            no_answer();
            continue;
        }
        {
            sockaddr_in local = {};
            local.sin_family = AF_INET;
            local.sin_addr.s_addr = htonl(INADDR_ANY);
            local.sin_port = 0;
            bind(us, reinterpret_cast<sockaddr*>(&local), sizeof(local));
            SetNonBlocking(us, true);
        }
        {
            std::scoped_lock lock{req_mutex, udp_mutex};
            udp_sock = static_cast<intptr_t>(us);
        }
        {
            sockaddr_in va = tcp_addr;
            va.sin_port = htons(LINK_VIDEO_PORT);
            static_assert(sizeof(va) == sizeof(video_addr), "sockaddr_in size");
            std::memcpy(video_addr, &va, sizeof(va));
            video_resync = true;
            // WiFi priorities: the picture as "video" (above other devices' normal traffic),
            // the 3DS's buttons as "voice" above it; the echo for measuring as "voice" too
            const int prio = wifi_prio;
            const std::string pic = prio == 2 ? std::string()
                                              : MarkQos(static_cast<intptr_t>(us), &va, false,
                                                        prio == 1);
            const sock_t es = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            std::string echo = "no socket";
            if (es != static_cast<sock_t>(-1)) {
                echo = MarkQos(static_cast<intptr_t>(es), &va, true, false);
                std::scoped_lock lock{udp_mutex};
                echo_sock = static_cast<intptr_t>(es);
            }
            Log(fmt::format("WiFi priority: picture as {} {}, echo as voice {}",
                            prio == 1 ? "background" : prio == 2 ? "normal" : "video",
                            pic.empty() ? "ok" : "failed (" + pic + ")",
                            echo.empty() ? "ok" : "failed (" + echo + ")"));
            // last: the picture's thread starts sending once it sees this (with the
            // capabilities above already handed over)
            have_video_addr = true;
        }

        state = State::Connected;
        {
            std::scoped_lock lock{msg_mutex};
            connect_hint.clear();
        }
        ActivitySync::Reset();
        UpdateCapture();
        Log("connected to " + host +
            (port_index ? fmt::format(" on port {}", LINK_TCP_PORT + port_index) : std::string()) +
            " (" + SinceStart() + ")");
        const std::string name(hello.name, strnlen(hello.name, sizeof(hello.name)));
        PushMessage(Format(Text("connected"), name, host), Note::Connection);
        ever_connected = true;
        failed_tries = 0;
        connection_count++;
        if (option_find && !console_learned) {
            // which console this is (so the search later takes this 3DS again, also at another
            // address - and never a stranger's): asked once per run, after the first connection
            console_learned = true;
            const auto me = Find3DS(600, host);
            if (!me.empty() && !me[0].console.empty()) {
                bool known_console = false;
                {
                    std::scoped_lock lock{host_mutex};
                    known_console = std::find(known_consoles.begin(), known_consoles.end(),
                                              me[0].console) != known_consoles.end();
                }
                if (!known_console && on_host_found) {
                    Log(fmt::format("find: the connected 3DS is {}", me[0].console));
                    on_host_found(host, me[0].console);
                }
            }
        }
        if (lost_at) {
            const int64_t now = NowMs();
            Log(fmt::format("connected again after {:.1f} s, {} tries (the 3DS first answered {:.1f} s "
                            "before; {} knocking)",
                            (now - lost_at) / 1000.0, knock_tries,
                            first_answer_at ? (now - first_answer_at) / 1000.0 : 0.0,
                            now < fast_until ? "fast" : "slow"));
            lost_at = 0;
            first_answer_at = 0;
            knock_tries = 0;
        }
        {
            // the settings the 3DS needs (closing it: sleep, or keep the game running; the
            // time jump it shows; the PC's time for "clock from the PC")
            options_dirty = false; // (a change from now on goes again)
            const std::vector<uint8_t> p = OptionsPayload();
            uint16_t st = 0;
            Request(LINK_CMD_OPTIONS, p.data(), static_cast<uint32_t>(p.size()), st);
        }
        {
            const std::string text = Text("status_3ds");
            uint16_t st = 0;
            Request(LINK_CMD_STATUSTEXT, text.data(), static_cast<uint32_t>(text.size()), st);
        }
        session_dirty = true;
        library_dirty = true;
        library_unsupported = false;
        mii_sync_wanted = false;
        ReadConsoleClock();
        // Miis and system data only once the 3DS has the game list: reading them took up to
        // 12 s while the 3DS still saved its activity files, and the 3DS showed nothing
        // meanwhile (the test: "connected" and the list came very late)
        bool connect_extras = true;
        const int64_t connected_ms = NowMs();
        int64_t last_ping = connected_ms;
        last_input_at = connected_ms;
        // the game running here, told to the 3DS: it notes it itself (then this PC does not)
        uint64_t playing_sent = ~0ull;
        int64_t playing_ms = 0;
        bool playing_unsupported = false;
        Activity::Set3dsLogs(0, -1);
        bool lost_by_lid = false;
        bool lost_silent = false;
        // The buttons get their own thread at the highest priority: nothing else (requests
        // to the 3DS that wait for its answer, saves going over) may hold them up even a
        // moment - a packet goes to the emulated 3DS the instant it arrives.
        std::atomic<bool> input_run{true};
        std::thread input_thread([this, us, udp_addr, &input_run] {
            Common::SetCurrentThreadName("3DS Link input");
            Common::SetCurrentThreadPriority(Common::ThreadPriority::Critical);
            int64_t last_hello = 0;
            while (input_run && !stop_requested) {
                {
                    // the UDP keep-alive (+ who we are: with melonDS connected too, the 3DS
                    // tells the two apart). Here and not in the connection thread: that one
                    // can be busy for seconds (Miis, system data), and after 5 s without it
                    // the 3DS stops sending the buttons
                    const int64_t t = NowMs();
                    if (t - last_hello >= 1000) {
                        const uint32_t helo[2] = {LINK_UDP_HELLO, LINK_CLIENT_AZAHAR};
                        sendto(us, reinterpret_cast<const char*>(helo), sizeof(helo), 0,
                               reinterpret_cast<const sockaddr*>(&udp_addr), sizeof(udp_addr));
                        last_hello = t;
                    }
                }
                if (!WaitSock(us, 0, 20)) {
                    continue;
                }

                // what came: the 3DS's input packets, and (LINK_VIDCAP_NACK) its requests for
                // lost picture packets. The requests are looked at first (only noted: the
                // receipts in the input packets beside them must not count those packets lost
                // in the meantime), the buttons go to Azahar next, the packets go again last
                constexpr int kBatch = 32;
                std::array<std::array<uint8_t, 64>, kBatch> dgrams;
                std::array<int, kBatch> dlen{};
                int nd = 0;
                sockaddr_in from = {};
                socklen_t flen = sizeof(from);
                for (; nd < kBatch; nd++) {
                    flen = sizeof(from);
                    const int got = static_cast<int>(
                        recvfrom(us, reinterpret_cast<char*>(dgrams[nd].data()),
                                 static_cast<int>(dgrams[nd].size()), 0,
                                 reinterpret_cast<sockaddr*>(&from), &flen));
                    if (got <= 0) {
                        break;
                    }
                    dlen[nd] = got;
                }
                std::vector<std::vector<uint8_t>> resends;
                for (int i = 0; i < nd; i++) {
                    if (dlen[i] == static_cast<int>(sizeof(LinkVideoNack))) {
                        LinkVideoNack nk;
                        std::memcpy(&nk, dgrams[i].data(), sizeof(nk));
                        if (nk.magic == LINK_NACK_MAGIC) {
                            PickResends(nk, resends);
                        }
                    }
                }
                LinkInputPacket pkt;
                for (int i = 0; i < nd; i++) {
                    if (dlen[i] != static_cast<int>(sizeof(pkt))) {
                        continue;
                    }
                    std::memcpy(&pkt, dgrams[i].data(), sizeof(pkt));
                    if (pkt.magic != LINK_MAGIC) {
                        continue;
                    }
                    bool closed_now = false;
                    {
                        std::scoped_lock lock{console_mutex};
                        // drop reordered packets (with wrap-around) - before anything of them
                        // is used: an old packet must not switch the flags back for a moment
                        // (the active and the waiting emulators get packets with numbers of their
                        // own: never compared with each other)
                        const bool pkt_idle = (pkt.flags & LINK_INPUT_IDLE) != 0;
                        if (have_packet && last_packet_idle == pkt_idle &&
                            static_cast<uint32_t>(pkt.id - last_packet_id) > 0x7FFFFFFFu) {
                            continue;
                        }
                        have_packet = true;
                        last_packet_idle = pkt_idle;
                        last_packet_id = pkt.id;
                        console.known = true;
                        const uint32_t bat = pkt.status & 0xFF;
                        const uint32_t wifi = (pkt.status >> 8) & 0xFF;
                        console.battery = bat <= 100 ? static_cast<int>(bat) : -1;
                        console.wifi = wifi <= 3 ? static_cast<int>(wifi) : -1;
                        console.charging = (pkt.status & LINK_STATUS_CHARGING) != 0;
                        console.lid_closed = (pkt.status & LINK_STATUS_LIDCLOSED) != 0;
                        closed_now = console.lid_closed;
                    }
                    last_input_at = NowMs();
                    // melonDS is the active emulator on the 3DS: no buttons, no picture, no
                    // echo - only the state of the console
                    top_wanted = (pkt.flags & LINK_INPUT_TOP) != 0;
                    bottom_off = (pkt.flags & LINK_INPUT_NOBOTTOM) != 0;
                    // (another emulator took over: a game paused by the menu stays paused)
                    if ((pkt.flags & LINK_INPUT_IDLE) == 0) {
                        menu_pause = (pkt.flags & LINK_INPUT_MENU) != 0;
                    }
                    WantLinkTurbo((pkt.flags & LINK_INPUT_FASTFWD) != 0 &&
                                      (pkt.flags & LINK_INPUT_IDLE) == 0,
                                  (pkt.flags & LINK_INPUT_FFMUTE) != 0);
                    slider = (pkt.status & LINK_STATUS_SLIDER) ? static_cast<int>(pkt.status >> 24)
                                                               : 0;
                    const bool now_idle = (pkt.flags & LINK_INPUT_IDLE) != 0;
                    if (now_idle != idle.load()) {
                        idle = now_idle;
                        capture_dirty = true; // the connection thread updates the capture
                        if (!now_idle) {
                            video_resync = true; // the 3DS shows our picture again: all of it
                            h264_force_key = true;
                        }
                        Log(now_idle ? "3DS: melonDS is the active emulator - Azahar waits"
                                     : "3DS: Azahar is the active emulator again");
                    }
                    if (closed_now != lid_closed.load()) {
                        lid_closed = closed_now;
                        capture_dirty = true; // the connection thread updates the capture
                    }
                    state_known = true;

                    {
                        // the 3DS sends at least every 50 ms: longer gaps mean its packets get
                        // stuck on the WiFi - the picture then has to make room (see VideoWorker)
                        const int64_t in_ms = NowMs();
                        const int64_t gap = last_input_ms ? in_ms - last_input_ms : 0;
                        last_input_ms = in_ms;
                        if (gap > input_gap_max) {
                            input_gap_max = gap;
                        }
                        if (gap > 100) {
                            input_gaps++;
                        }
                        input_count++;
                    }
                    if (now_idle) {
                        Service::HID::LinkController::Clear(); // the PC's own controls still work
                        continue;
                    }
                    Service::HID::ArticBaseController::ControllerData data{};
                    data.index = pkt.id;
                    data.pad = pkt.keys;
                    data.c_pad_x = pkt.cpadX;
                    data.c_pad_y = pkt.cpadY;
                    data.touch_x = pkt.touchX;
                    data.touch_y = pkt.touchY;
                    data.c_stick_x = pkt.cstickX;
                    data.c_stick_y = pkt.cstickY;
                    Service::HID::LinkController::Set(data);
                    // every 8th packet straight back: the 3DS measures the round trip
                    if (echo_ok && have_video_addr && (pkt.id & 7) == 0) {
                        // + our clock and how far it is ahead of the pictures' time stamps:
                        // the 3DS works out how long after us it shows each picture
                        const uint32_t echo[4] = {LINK_ECHO_MAGIC, pkt.id,
                                                  static_cast<uint32_t>(NowMs()),
                                                  emu_clock_off.load()};
                        sockaddr_in to;
                        std::memcpy(&to, video_addr, sizeof(to));
                        std::scoped_lock lock{udp_mutex};
                        const intptr_t es = echo_sock != -1 ? echo_sock : udp_sock;
                        if (es != -1) {
                            sendto(static_cast<sock_t>(es),
                                   reinterpret_cast<const char*>(echo), sizeof(echo), 0,
                                   reinterpret_cast<sockaddr*>(&to), sizeof(to));
                        }
                    }

                    if (pkt.flags & LINK_INPUT_VIDEOACK) {
                        std::scoped_lock vlock{video_mutex};
                        ack_seq = pkt.videoAckSeq;
                        ack_mask = pkt.videoAckMask;
                        ack_new = true;
                        // every confirmed seq is kept: the picture's thread may look only
                        // every 100 ms (a big frame going out), and a receipt covers just the
                        // last 64 packets - without this, confirmed packets counted as lost
                        for (uint32_t d = 0; d < 64; d++) {
                            if ((pkt.videoAckMask >> d) & 1) {
                                const uint32_t sq = pkt.videoAckSeq - d;
                                acked_ring[sq & (kAckRing - 1)] = sq;
                            }
                        }
                    }
                    if (pkt.flags & LINK_INPUT_NEEDKEY) {
                        // the picture's thread reacts at once (else only with the next
                        // picture of Azahar, or after up to 30 ms while nothing comes)
                        if (!h264_key_wanted.exchange(true)) {
                            VideoCore::GetLinkCapture().Wake();
                        }
                    }
                }
                if (!resends.empty()) {
                    SendResends(resends);
                }
            }
        });
        // the play time exchange: its own thread, so a transfer never holds up the events
        // (a game picked on the 3DS) - and nothing goes while a game runs here
        std::thread activity_thread([this, &input_run] {
            Common::SetCurrentThreadName("3DS Link play time");
            while (input_run && !stop_requested) {
                if (Activity::Enabled() && Activity::PlayingTid() == 0) {
                    const Activity::SyncInfo info = Activity::SyncConfig();
                    ActivitySync::Config cfg;
                    cfg.root = info.root;
                    cfg.pc_id = info.pc_id;
                    cfg.pc_name = info.pc_name;
                    cfg.send_to_3ds = info.send;
                    cfg.tag = "azahar";
                    cfg.state_file = LinkDir("Sync") + "activity-uploads.txt";
                    cfg.busy = [] { return Activity::PlayingTid() != 0; };
                    // the game list and the session go first: the exchange makes many
                    // requests in a row, and the main loop only tries for the connection
                    // (the list came ~20 s late on the 3DS)
                    const auto give_way = [this, &input_run] {
                        for (int i = 0; i < 100 && input_run && !stop_requested &&
                                        (library_dirty || session_dirty || poll_waiting);
                             i++) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(50));
                        }
                    };
                    give_way();
                    for (const std::string& line : ActivitySync::Step(
                             [this, &give_way, &input_run](uint16_t cmd,
                                                           const std::vector<uint8_t>& in,
                                                           uint16_t& st, std::vector<uint8_t>& out) {
                                 give_way();
                                 // the connection ends: no more requests (the exchange stops)
                                 if (!input_run || stop_requested) {
                                     return false;
                                 }
                                 // 20 s: a 3DS that stopped answering is let go of (the
                                 // main loop cannot ask for events meanwhile)
                                 return Raw(cmd, in, st, out, 20000);
                             },
                             cfg)) {
                        Log(line);
                    }
                }
                for (int i = 0; i < 10 && input_run && !stop_requested; i++) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
            }
        });
        while (!stop_requested) {
            const int64_t t = NowMs();
            // asking for events is the keep-alive at the same time
            if (t - last_ping >= 250) {
                if (PollEvents() == 0) {
                    break;
                }
                last_ping = t;
                if (session_dirty) {
                    SendSession();
                }
                if (library_dirty) {
                    SendLibrary();
                }
                if (options_dirty.exchange(false)) {
                    // changed while connected (never waits for a busy connection: again soon)
                    const std::vector<uint8_t> p = OptionsPayload();
                    uint16_t st = 0;
                    if (TryRequest(LINK_CMD_OPTIONS, p.data(), static_cast<uint32_t>(p.size()),
                                   st) != 1) {
                        options_dirty = true;
                    }
                }
                // (never while a save is written: its archive would be closed under it - then with
                // one of the next rounds)
                std::unique_lock<std::mutex> arc_lock(arc_session, std::defer_lock);
                if ((connect_extras || mii_sync_wanted) && !library_dirty) {
                    (void)arc_lock.try_lock();
                }
                if (connect_extras && arc_lock.owns_lock()) {
                    connect_extras = false;
                    if (option_miis) {
                        SyncMiis(false);
                    }
                    // (a save that waits goes first; the system data then with the next connect)
                    arc_lock.unlock();
                    std::this_thread::yield();
                    if (option_system_data && arc_lock.try_lock()) {
                        // system data Azahar lacks (Mii graphics, fonts...): once, quietly
                        // if all is there
                        std::string sys_message;
                        CopySystemDataFrom3DS(sys_message);
                        if (!sys_message.empty()) {
                            PushMessage(sys_message);
                        }
                    }
                }
                if (arc_lock.owns_lock() && mii_sync_wanted.exchange(false)) {
                    SyncMiis(true);
                }
                if (arc_lock.owns_lock()) {
                    arc_lock.unlock();
                }
                if (!playing_unsupported) {
                    const uint64_t tid = Activity::PlayingTid();
                    if (tid != playing_sent || t - playing_ms >= 5000) {
                        // never waits for a busy connection: tried again with the next round
                        uint16_t st = 0;
                        std::vector<uint8_t> ans;
                        if (TryRequest(LINK_CMD_PLAYING, &tid, 8, st, &ans) == 1) {
                            if (st == LINK_OK && ans.size() >= 4) {
                                if (tid != 0) {
                                    Activity::Set3dsLogs(tid, ans[0] ? 1 : 0);
                                }
                            } else {
                                playing_unsupported = true; // an older 3DS app: this PC counts
                                Activity::Set3dsLogs(Activity::kEveryGame, 0);
                            }
                            if (tid != playing_sent && tid != 0) {
                                Log(fmt::format("play time: {:016X} - {}", tid,
                                                st == LINK_OK && ans.size() >= 4 && ans[0]
                                                    ? "the 3DS notes it in its Activity Log"
                                                    : "counted on this PC (with the 3DS)"));
                            }
                            playing_sent = tid;
                            playing_ms = t;
                        }
                    }
                }
            }
            // closed: it goes to sleep. Drop the connection now and keep knocking,
            // so it is back as soon as the 3DS is opened again. (Not if it stays awake:
            // "pause when closed" off, the game runs on)
            if (lid_closed && !(options.load() & LINK_OPT_KEEP_AWAKE)) {
                lost_by_lid = true;
                break;
            }
            if (tcp_dead) {
                break;
            }
            {
                // no sign of life for 3 s: no input packet (the 3DS sends one at least every
                // 50 ms) and no answer to any request - gone (closed, asleep, out of reach),
                // even while a long request holds the connection and events cannot be asked for
                const int64_t now = NowMs();
                // (20 s while a request waits that may take long: the 3DS copies a game to another
                // emulator then)
                const int64_t silent = slow_request ? 20000 : 3000;
                if (now - connected_ms > silent && now - last_input_at.load() > silent &&
                    now - last_reply_ms.load() > silent) {
                    lost_silent = true;
                    break;
                }
            }

            if (capture_dirty.exchange(false)) {
                UpdateCapture();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        input_run = false;
        // the connection is over in any case: a request still waiting for the 3DS (the play
        // time exchange) returns at once instead of after its timeout
        ShutdownTcp();
        const auto join_start = std::chrono::steady_clock::now();
        activity_thread.join();
        input_thread.join();
        const double join_s =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - join_start).count();
        Log(fmt::format("connection over ({}{}), knocking again",
                        lost_by_lid      ? "the 3DS was closed"
                        : stop_requested ? "disconnected here"
                        : lost_silent    ? "no sign of life from the 3DS"
                                         : "lost",
                        join_s > 1.0 ? fmt::format(", its threads took {:.1f} s to end", join_s)
                                     : ""));
        failed_tries = 0;
        if (!stop_requested) {
            // closed or lost: fast knocking for a while, timed from here
            lost_at = NowMs();
            fast_until = lost_at + kFastKnockMs;
            knock_tries = 0;
            first_answer_at = 0;
            fast_step = 0;
        }

        have_video_addr = false;
        CloseSockets();
        Service::HID::LinkController::Clear();
        Service::HID::LinkController::SetSlider(-1);
        state = State::Connecting;
        UpdateCapture();
        if (!stop_requested && ever_connected && !lost_by_lid) {
            PushMessage(Text("lost"), Note::Connection);
        }
        // (an older 3DS app does not say that another one is connected)
        quick_losses = !lost_by_lid && NowMs() - connected_ms < 3000 ? quick_losses + 1 : 0;
        for (int i = 0; quick_losses >= 4 && i < 30 && !stop_requested; i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (lost_by_lid) {
            // it is falling asleep right now: knocking in the next moment would
            // only get a connection that dies with the sleep
            for (int i = 0; i < 15 && !stop_requested; i++) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
    }

    state = State::Disconnected;
}

// The number a picture carries is what the 3DS spaces the pictures by (1 = a 60th of a second).
// With the turbo the game's frames go by faster than that: numbers by the game's frames said
// "33 ms apart" for pictures that came every 17 ms, and the 3DS started its timing over with
// every second one (log 23.12.: 1700 times a minute, melonDS and mGBA 60). So the numbers go by
// the real time: divided by the speed.
u64 Client::PacedFrame(u64 raw) {
    const int64_t now = NowMs();
    const int64_t d = static_cast<int64_t>(raw - paced_raw);
    if (paced_raw == 0 || d < 0 || d > 600) {
        paced = static_cast<double>(raw); // (the first one, or another game: it counts anew)
    } else {
        const double limit = Settings::GetFrameLimit(); // percent, 0: as fast as it can
        paced += limit > 0 ? static_cast<double>(d) * 100.0 / limit
                           : static_cast<double>(std::clamp<int64_t>(now - paced_ms, 0, 1000)) *
                                 (268111856.0 / 4481136.0) / 1000.0;
    }
    paced_raw = raw;
    paced_ms = now;
    return static_cast<u64>(paced + 0.001);
}

void Client::VideoWorker() {
    std::vector<uint16_t> frame;
    u64 frame_seq = 0;
    u32 frame_mode = 0, last_frame_mode = 0;
    while (!stop_requested) {
        u64 emu_frame = 0;
        const u64 prev_seq = frame_seq;
        bool got_frame = VideoCore::GetLinkCapture().Take(
            frame, frame_seq, std::chrono::milliseconds(30), &emu_frame, &frame_mode);
        if (got_frame && prev_seq != 0 && frame_seq > prev_seq + 1 && frame_seq - prev_seq < 100) {
            stats_skipped += frame_seq - prev_seq - 1; // came while the last one went out
        }
        if (got_frame) {
            emu_frame = PacedFrame(emu_frame);
            h264_emu_frame = emu_frame;
            // our clock - the picture's time stamp (see LINK_ECHO_MAGIC)
            const uint32_t made = static_cast<uint32_t>(static_cast<double>(emu_frame) *
                                                        (4481136.0 / 268111856.0) * 1000.0) &
                                  0x7FFFFFFFu;
            emu_clock_off = static_cast<uint32_t>(NowMs()) - made;
        }
        if (video_game_ended.exchange(false)) {
            // the game ended: its last picture is never sent again (a picture taken just now
            // may still be its last one - it is dropped too; the next game's come anew)
            last_frame.clear();
            got_frame = false;
            h264_dirty = false;
            tile_held = false;
        }
        // (the address first: once it is set, the capabilities of its connection are there)
        const bool addr = have_video_addr;
        TakeCaps();
        if (!addr || !video_wanted || lid_closed || idle) {
            continue;
        }
        // one comparison per picture (each is up to 750 KB)
        const bool changed =
            got_frame && (frame_mode != last_frame_mode || frame != last_frame);
        // statistics: how many frames apart the picture changes
        if (changed) {
            const uint64_t gap = emu_frame - h264_prev_emu_frame;
            if (h264_prev_emu_frame != 0 && gap >= 1 && gap <= 6) {
                stats_src_gaps[std::min<uint64_t>(gap, 4) - 1]++;
                h264_content_gap = 0.9 * h264_content_gap + 0.1 * static_cast<double>(gap);
            }
            h264_prev_emu_frame = emu_frame;
        }

        ProcessAcks();

        // the buttons: a gap of more than 100 ms since the last check makes the picture
        // smaller at once (tiles: less data per second; H.264: lower bit rate)
        if (input_gaps != input_gaps_seen) {
            input_gaps_seen = input_gaps;
            input_squeeze = true;
            if (h264_capable && h264.IsOpen()) {
                h264_bitrate = std::max(kH264MinRate, static_cast<int>(h264_bitrate * 0.8));
                h264.SetBitrate(h264_bitrate);
                rate_cut_ms = NowMs();
                stats_rate_cuts++;
            }
        }
        // the top screen while the 3DS shows it (H.264, or tiles on an old 3DS / with the
        // H.264 option off). With the 3D slider up both eyes; with the bottom screen off on
        // the 3DS only the top one
        {
            using VideoCore::LinkCapture;
            const bool top = top_wanted && (h264_capable ? top_ok : tile_top);
            // 3D once the slider is clearly up, off once it is clearly down, each only after
            // 0.3 s (the test: a slider near the bottom switched 3D on and off every second -
            // and each time the right eye went anew)
            const int sl = slider;
            {
                const bool want = stereo_on ? sl > 4 : sl >= 16;
                const int64_t now = NowMs();
                if (want == stereo_on) {
                    stereo_since_ms = 0;
                } else if (stereo_since_ms == 0) {
                    stereo_since_ms = now;
                } else if (now - stereo_since_ms >= 300) {
                    stereo_on = want;
                    stereo_since_ms = 0;
                }
            }
            const uint32_t mode = !top ? 0
                                       : LinkCapture::ModeTop |
                                             (stereo_on ? LinkCapture::ModeStereo : 0) |
                                             (bottom_off ? LinkCapture::ModeNoBottom : 0);
            // the game draws 3D as the slider of the real 3DS says (else as set in Azahar) -
            // but only while the 3D picture really goes to the 3DS (the same 0.3 s decision as
            // above): the raw slider made the game draw both eyes whenever it was above 0 -
            // also low on the slider, where the 3DS shows the picture flat, and for every
            // flicker of the slider's reading around its bottom, each time switching the game
            // between drawing in 2D and in 3D. With the top screen in 2D the game draws 2D
            const int game_slider =
                !top ? -1 : stereo_on ? std::max(1, (sl * 100 + 127) / 255) : 0;
            Service::HID::LinkController::SetSlider(game_slider);
            {
                const bool game_3d = game_slider > 0;
                if (game_3d != game_3d_told) {
                    game_3d_told = game_3d;
                    VideoCore::GetLinkPacing().Event(VideoCore::LinkPacing::EvGame3D,
                                                     game_3d ? "up: the game draws 3D"
                                                             : "down: the game draws 2D");
                }
            }
            if (VideoCore::GetLinkCapture().Mode() != mode) {
                VideoCore::GetLinkCapture().SetMode(mode);
                Log(!top ? "video: only the bottom screen goes to the 3DS"
                         : fmt::format("video: the top screen goes to the 3DS{}{}",
                                       (mode & LinkCapture::ModeStereo) ? " in 3D" : "",
                                       (mode & LinkCapture::ModeNoBottom)
                                           ? ", without the bottom screen"
                                           : " too"));
            }
            // the bottom screen is off on the 3DS and the top one not shown (a menu covers
            // it): nothing to send
            if (bottom_off && !top) {
                continue;
            }
        }
        // the option switched while connected: from the next picture on
        const bool want_h264 = h264_supported && option_h264 && !h264_failed;
        if (want_h264 != h264_capable) {
            h264_capable = want_h264;
            video_resync = true;
            // send the picture on the screen at once, even if nothing moves
            if (want_h264) {
                h264_force_key = true;
            } else {
                video_resync = true; // (all tiles again)
            }
            Log(want_h264 ? "video: switched to H.264" : "video: switched to tiles");
        }
        VideoStats(NowMs());
        if (h264_capable) {
            // the 3DS lost a frame it could not rebuild: a key frame at once. It keeps asking
            // until one arrived, so not again before the last one could have arrived (it goes out
            // in ~25 ms, the answer comes back in ~15-30 ms)
            // (none of it confirmed yet: it is on its way still, or waits in a gap of the WiFi)
            const bool key_on_way =
                ack_progress_ms != 0 && static_cast<int32_t>(h264_key_seq - ack_progress_seq) > 0;
            if (h264_key_wanted.exchange(false) &&
                NowMs() - h264_key_ms >= (key_on_way ? 200 : 70) &&
                !h264_force_key) {
                h264_force_key = true;
                h264_key_why |= kKeyAsked;
                stats_key_asks++;
                half_key_asks++;
            }
            // the receipts showed a data packet the 3DS could not rebuild, but it did not ask
            // (its request got lost, or an older 3DS app): a key frame after all
            if (h264_unrepaired_ms != 0 && NowMs() - h264_unrepaired_ms >= 150 &&
                !h264_force_key) {
                h264_force_key = true;
                h264_key_why |= kKeyReceipts;
            }
            // the colours: once the picture stood still a while, compare what the 3DS shows
            // (only with the bottom screen alone: another picture size cannot be compared)
            if (last_frame_mode == 0 && calib_state < 2 && calib_tries < 6 && !got_frame &&
                !h264_force_key && !h264_dirty && !h264_loss_since_key && !last_frame.empty() &&
                NowMs() - h264_changed_ms > 1500 && NowMs() - h264_key_ms > 500 &&
                NowMs() - calib_last_ms > 3000) {
                CalibrateColors();
            }
            if (got_frame) {
                if (changed) {
                    // (swapped, not copied: `frame` gets the next picture anyway)
                    std::swap(last_frame, frame);
                    last_frame_mode = frame_mode;
                    h264_dirty = true;
                }
                SendH264(last_frame, last_frame_mode);
            } else if (!last_frame.empty() && (h264_force_key || h264_dirty)) {
                // a key frame is due while nothing moves (asked for, or a packet got lost),
                // or the newest picture did not go yet (held back while the receipts stood
                // still, or skipped by the encoder)
                SendH264(last_frame, last_frame_mode);
            }
            continue;
        }
        // Azahar hands over every frame (60 a second) even if the game drew nothing new: an
        // unchanged one only gets the repairs (and every 8th the slow refresh) - the time
        // goes to the next real picture instead (the log showed pictures skipped otherwise)
        // Steady frame rate: a new picture goes out only if it was made at least tile_div
        // frames of Azahar after the last one sent (60/tile_div pictures a second at most,
        // chosen to fit the WiFi, see TilePace). Measured by when the pictures were made, so
        // a 30 fps game at "20" gets an even 15, not 2-4-2-4. A picture that comes too soon
        // waits: the next one replaces it, or it goes out when no new one comes.
        const bool same = got_frame && !changed;
        bool send_now = false;
        if (changed) {
            tile_same_count = 0;
            std::swap(last_frame, frame); // (`frame` is only used again when it is the same)
            last_frame_mode = frame_mode;
            {
                // how many frames apart the game draws (2 = a 30 fps game)
                const int64_t g = static_cast<int64_t>(h264_emu_frame - tile_last_emu);
                if (g >= 1 && g <= 6) {
                    tile_content_gap = 0.9 * tile_content_gap + 0.1 * static_cast<double>(g);
                }
            }
            tile_last_emu = h264_emu_frame;
            tile_held = true;
            const int64_t since = static_cast<int64_t>(tile_last_emu - tile_sent_emu);
            send_now = since >= tile_div || since < 0; // (< 0: Azahar started over)
        } else if (tile_held) {
            // (no frames any more: Azahar is paused - the newest picture goes nevertheless)
            send_now = got_frame
                           ? static_cast<int64_t>(h264_emu_frame - tile_sent_emu) >= 2 * tile_div
                           : NowMs() - tiles_sent_ms >= 110;
        }
        if (send_now) {
            tile_held = false;
            tile_sent_emu = tile_last_emu;
            tile_send_emu = tile_last_emu;
            SendTiles(last_frame, last_frame_mode);
            TilePace();
        } else if (same && !tile_held && TilesPending() && NowMs() - tiles_sent_ms >= 30) {
            // still previews (or lost tiles) on the 3DS: sharpen them at once, not only with
            // every 8th unchanged frame (the test: coarse tiles stayed on still pictures)
            SendTiles(frame, frame_mode);
        } else if (same && !tile_held && ++tile_same_count % 12 == 0) {
            // the slow refresh: 5 a second (lost packets are repaired through the receipts
            // anyway; 15 a second cost WiFi for a picture that stands still)
            SendTiles(frame, frame_mode);
        } else if (!last_frame.empty() && !tile_held) {
            // nothing new (e.g. emulation paused): still repair lost tiles and
            // replace previews with the exact picture - but once all is exact, stop
            // at most ~30 a second: the data rate per frame assumes a 30 fps picture (60 of
            // these went out once everything counted as lost, at 3 times the rate)
            if (TilesPending() && NowMs() - tiles_sent_ms >= 30) {
                SendTiles(last_frame, last_frame_mode);
            }
        }
    }
    StopH264Sender();
}

// the capabilities of a new connection (see VideoCaps), taken over by the picture's thread
void Client::TakeCaps() {
    VideoCaps c;
    {
        std::scoped_lock lock{video_mutex};
        if (!caps_new) {
            return;
        }
        caps_new = false;
        c = caps_pending;
    }
    tile_rs = c.tile_rs;
    tile_ts = c.tile_ts;
    tile_lz4 = c.tile_lz4;
    tile_lz4x = c.tile_lz4x;
    top_ok = c.top_ok;
    tile_top = c.tile_top;
    tile_bc1 = c.tile_bc1;
    h264_supported = c.h264_supported;
    h264_failed = false;
    h264_capable = c.h264_supported && option_h264;
    h264_rs = c.h264_rs;
    h264_silent = 0;
    h264_half = false;
    half_hold_ms = 10'000;
    h264_dirty = true;
    h264_bitrate = kH264StartRate / 30 * std::max(30, static_cast<int>(h264_fps)); // (a new connection: the WiFi may be another one)
    rate_delay_base = 0;
    video_resync = true;
}

void Client::StopH264Sender() {
    if (!h264_send_thread.joinable()) {
        return;
    }
    {
        std::scoped_lock lock{h264_send_mutex};
        h264_send_quit = true;
        h264_send_abort = true;
    }
    h264_send_cv.notify_all();
    h264_send_thread.join();
    h264_send_quit = false;
    h264_send_abort = false;
    h264_send_has_job = false;
    h264_send_job.clear();
}

// Sends the packets of each frame handed over, spread out at the pace given with it (the
// 3DS WiFi does not like bursts). Meanwhile the video thread makes the next frame.
void Client::H264SendLoop() {
#ifdef _WIN32
    // The pacing sleeps below need fine steps (Windows sleeps in 15.6 ms steps otherwise).
    // A high resolution timer of this thread's own - not timeBeginPeriod(1), which changes the
    // timer of the whole Azahar process: since it came (10.12.) the game in Azahar's window
    // went black or showed garbage for a frame now and then, its presenting timed differently.
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    HANDLE pace_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                               TIMER_ALL_ACCESS);
    struct CloseTimer {
        HANDLE h;
        ~CloseTimer() {
            if (h) {
                CloseHandle(h);
            }
        }
    } close_timer{pace_timer};
#endif
    for (;;) {
        std::vector<std::vector<uint8_t>> job;
        sockaddr_in to;
        double pace;
        {
            std::unique_lock lock{h264_send_mutex};
            h264_send_cv.wait(lock, [this] { return h264_send_has_job || h264_send_quit; });
            if (h264_send_quit) {
                return;
            }
            job = std::move(h264_send_job);
            h264_send_job.clear();
            std::memcpy(&to, h264_send_to, sizeof(to));
            pace = h264_send_pace;
            h264_send_has_job = false;
        }
        h264_send_cv.notify_all(); // the slot is free for the next frame
        const auto t0 = std::chrono::steady_clock::now();
        size_t sent_bytes = 0;
        for (const auto& pk : job) {
            if (h264_send_abort) {
                break;
            }
            {
                std::scoped_lock lock{udp_mutex};
                if (udp_sock == -1) {
                    break;
                }
                sendto(static_cast<sock_t>(udp_sock), reinterpret_cast<const char*>(pk.data()),
                       static_cast<int>(pk.size()), 0, reinterpret_cast<sockaddr*>(&to),
                       sizeof(to));
            }
            KeepForResend(pk);
            sent_bytes += pk.size();
            const auto due = t0 + std::chrono::microseconds(
                                      static_cast<long long>(sent_bytes * 1e6 / pace));
            // sleep most of the gap (spinning all of it took a whole CPU core while a frame
            // went out), the last ~0.3 ms waiting closely
            const auto wake = due - std::chrono::microseconds(300);
            const auto now_t = std::chrono::steady_clock::now();
            if (now_t < wake) {
#ifdef _WIN32
                if (pace_timer) {
                    LARGE_INTEGER rel; // negative: relative, in 100 ns
                    rel.QuadPart = -static_cast<LONGLONG>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(wake - now_t).count() / 100);
                    if (SetWaitableTimer(pace_timer, &rel, 0, nullptr, nullptr, FALSE)) {
                        WaitForSingleObject(pace_timer, INFINITE);
                    }
                } else {
                    // (older Windows without such timers: only waited closely below)
                }
#else
                std::this_thread::sleep_until(wake);
#endif
            }
            while (std::chrono::steady_clock::now() < due && !h264_send_abort) {
                std::this_thread::yield();
            }
        }
    }
}

// Every H.264 packet that went out is kept a while (the last kResendRing), so the 3DS can ask
// for it again (LINK_VIDCAP_NACK) - kept as it went, the 3DS takes it like the first time.
// Kept once it went out (not when handed to this thread): a packet still waiting here cannot
// be asked for (the 3DS asks for the rest of a frame it has not seen the end of).
void Client::KeepForResend(const std::vector<uint8_t>& pk) {
    if (pk.size() < sizeof(LinkFramePacket) || pk.size() > LINK_FRAME_MAX_BYTES) {
        return;
    }
    LinkFramePacket hdr;
    std::memcpy(&hdr, pk.data(), sizeof(hdr));
    std::scoped_lock lock{resend_mutex};
    if (resend_ring.empty()) {
        resend_ring.resize(kResendRing);
    }
    ResendSlot& sl = resend_ring[hdr.seq % kResendRing];
    sl.valid = true;
    sl.seq = hdr.seq;
    sl.frame = hdr.frameId;
    sl.sent_ms = NowMs();
    sl.resent_ms = 0;
    sl.resends = 0;
    sl.len = static_cast<uint16_t>(pk.size());
    std::memcpy(sl.bytes.data(), pk.data(), pk.size());
}

// The 3DS asks for packets again (input thread). Each goes at most twice, and not again
// within 10 ms (the same request may come twice); only packets sent in the last 500 ms (the
// 3DS waits ~30 ms for them, but a gap of the WiFi may lie in between, see ProbeStall); at most 48 every 100 ms (~0.7 MB/s on top of the picture at
// worst - a WiFi that loses that much needs less data, not more). The ones picked are noted
// for ProcessAcks: it waits for their receipt instead of counting them lost.
void Client::PickResends(const LinkVideoNack& nk, std::vector<std::vector<uint8_t>>& out) {
    stats_nacks++;
    if (!h264_capable || !have_video_addr) {
        return;
    }
    const int64_t now = NowMs();
    std::array<uint32_t, 64> seqs;
    size_t n = 0;
    for (uint32_t b = 0; b < 32; b++) {
        if ((nk.mask >> b) & 1) {
            seqs[n++] = nk.seq + b;
        }
    }
    std::vector<uint32_t> picked;
    {
        std::scoped_lock lock{resend_mutex};
        if (resend_ring.empty()) {
            stats_nack_seqs += static_cast<uint32_t>(n);
            return;
        }
        if (nk.flags & LINK_NACK_TAIL) {
            // the rest of a frame: the packets of it from seq on that went out already - but
            // only those the 3DS could have had when it asked. It asks after some ms without a
            // packet of the frame; one that went out later than that (the sender was held up
            // a few ms, then caught up) is on its way, not lost - sending it again only doubled
            // it (the log: ~50 packets a second sent again, all of them there already). Could
            // have been there: sent a round trip (+2 ms) before the request came, or at most
            // 2 ms after the packet before it, which the 3DS has.
            const ResendSlot& prev = resend_ring[(nk.seq - 1) % kResendRing];
            const int64_t close_ms = prev.valid && prev.seq == nk.seq - 1 && prev.frame == nk.frameId
                                         ? prev.sent_ms + 2
                                         : INT64_MIN;
            const int64_t old_ms = now - resend_rtt_ms.load() - 2;
            uint32_t later = 0;
            for (uint32_t sq = nk.seq, i = 0; n < seqs.size() && i < kResendRing; sq++, i++) {
                const ResendSlot& sl = resend_ring[sq % kResendRing];
                if (!sl.valid || sl.seq != sq || sl.frame != nk.frameId) {
                    break;
                }
                if (sl.sent_ms > old_ms && sl.sent_ms > close_ms) {
                    later++;
                    continue;
                }
                seqs[n++] = sq;
            }
            stats_nack_seqs += later;
            stats_resent_unneeded += later;
        }
        stats_nack_seqs += static_cast<uint32_t>(n);
        for (size_t i = 0; i < n; i++) {
            ResendSlot& sl = resend_ring[seqs[i] % kResendRing];
            if (!sl.valid || sl.seq != seqs[i] || now - sl.sent_ms > 500) {
                stats_resent_old++;
                continue;
            }
            if (sl.resends >= 2 || (sl.resent_ms != 0 && now - sl.resent_ms < 10)) {
                continue;
            }
            if (now - resend_window_ms >= 100) {
                resend_window_ms = now;
                resend_window_n = 0;
            }
            if (resend_window_n >= 48) {
                stats_resent_limited++;
                continue;
            }
            resend_window_n++;
            sl.resends++;
            sl.resent_ms = now;
            out.emplace_back(sl.bytes.begin(), sl.bytes.begin() + sl.len);
            picked.push_back(seqs[i]);
        }
    }
    if (!picked.empty()) {
        std::scoped_lock nlock{nack_mutex};
        for (const uint32_t sq : picked) {
            nacked_seq[sq & (kNackRing - 1)] = sq;
            nacked_ms[sq & (kNackRing - 1)] = now;
        }
    }
}

// sends the packets picked above at once, past the pacing of the frames (they are few, and
// the 3DS waits for them), from the picture's socket: the 3DS takes them like the first time
// (input thread, after the receipts that came with the request were noted: a packet they
// confirm is not sent - acked_ring is written by this thread only, so no lock to read it)
void Client::SendResends(const std::vector<std::vector<uint8_t>>& out) {
    sockaddr_in to;
    std::memcpy(&to, video_addr, sizeof(to));
    std::scoped_lock lock{udp_mutex};
    if (udp_sock == -1) {
        return;
    }
    uint32_t sent = 0;
    for (const auto& pk : out) {
        LinkFramePacket hdr;
        std::memcpy(&hdr, pk.data(), sizeof(hdr));
        if (acked_ring[hdr.seq & (kAckRing - 1)] == hdr.seq) {
            stats_resent_unneeded++;
            std::scoped_lock nlock{nack_mutex}; // (not sent: nothing to wait for)
            if (nacked_seq[hdr.seq & (kNackRing - 1)] == hdr.seq) {
                nacked_ms[hdr.seq & (kNackRing - 1)] = 0;
            }
            continue;
        }
        sendto(static_cast<sock_t>(udp_sock), reinterpret_cast<const char*>(pk.data()),
               static_cast<int>(pk.size()), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
        sent++;
    }
    stats_resent += sent;
}

// During a dropout nothing new goes out, and if the packets on their way are really lost, the
// 3DS never learns of it: it sees a gap only by a packet behind it, and with nothing new to
// confirm its receipts stand still - until the packets counted as lost after 400 ms, although
// the WiFi was back long before. So every 40 ms one packet that went out already goes again:
// the newest the 3DS can still ask the ones before it for (32 at once). When the WiFi is back,
// the 3DS asks at once and its receipt ends the dropout. One it has already does no harm.
void Client::ProbeStall(int64_t now) {
    if (!nack_3ds || now - h264_probe_ms < 40) {
        return;
    }
    h264_probe_ms = now;
    uint32_t seq = 0;
    bool have = false;
    for (const SentPacket& p : in_flight) {
        if (p.sent_ms > now - 80) {
            break;
        }
        const int32_t d = static_cast<int32_t>(p.seq - ack_progress_seq);
        if (p.h264 && d > 0 && d <= 33) {
            seq = p.seq;
            have = true;
        }
    }
    if (!have) {
        return;
    }
    std::vector<std::vector<uint8_t>> out;
    {
        std::scoped_lock lock{resend_mutex};
        if (resend_ring.empty()) {
            return;
        }
        const ResendSlot& sl = resend_ring[seq % kResendRing];
        if (!sl.valid || sl.seq != seq) {
            return;
        }
        out.emplace_back(sl.bytes.begin(), sl.bytes.begin() + sl.len);
    }
    SendResends(out);
    stats_probes++;
}

// How long the 3DS takes to confirm a packet. The shortest of the last seconds is the
// WiFi's own delay; how far the recent ones lie above it is the queue in front of the 3DS.
void Client::NoteAckDelay(int64_t delay, int64_t now) {
    if (delay < 0 || delay > 5000) {
        return;
    }
    if (now - ack_min_since > 5000) {
        ack_min_prev = ack_min_cur;
        ack_min_cur = delay;
        ack_min_since = now;
    } else {
        ack_min_cur = std::min(ack_min_cur, delay);
    }
    resend_rtt_ms = std::min<int64_t>(100, std::min(ack_min_prev, ack_min_cur));
    ack_delay_recent = 0.7 * ack_delay_recent + 0.3 * static_cast<double>(delay);
    stats_ack_delay_sum += delay;
    stats_ack_delay_n++;
    rate_delay_sum += delay;
    rate_delay_n++;
    stats_ack_delay_max = std::max(stats_ack_delay_max, delay);
}

// ms the packets lately wait in a queue on the way to the 3DS (0: none)
int64_t Client::QueueDelay() const {
    const int64_t base = std::min(ack_min_prev, ack_min_cur);
    if (stats_ack_delay_n == 0 && ack_delay_recent == 0) {
        return 0;
    }
    return std::max<int64_t>(0, static_cast<int64_t>(ack_delay_recent) - base);
}

// The steady picture rate for tiles: 60, 30, 20, 15 or 10 a second (every tile_div-th
// frame of Azahar). Like a console holding a frame rate: rather a steady 20 than 30 that
// keeps dropping. Down at once when the WiFi does not keep up; up only after some seconds
// with room to spare.
namespace {
constexpr int kTileDivs[] = {1, 2, 3, 4, 6};
}
// a rate that fits how the game draws: a 30 fps game gets 30, 15 or 10 (20 is uneven there -
// every 3rd picture left out - and only with its option)
bool Client::TileDivFits(int d) const {
    const int cg = std::clamp(static_cast<int>(tile_content_gap + 0.5), 1, 6);
    return d % cg == 0 || d == 6 || (d == 3 && option_tile20);
}

void Client::TileSlower() {
    for (const int d : kTileDivs) {
        if (d > tile_div && TileDivFits(d)) {
            tile_div = d;
            break;
        }
    }
    tile_room_since = NowMs();
}

// tiles the 3DS does not have exactly yet (previews, lost ones)
bool Client::TilesPending() const {
    return TilesNotExact() > 0;
}

// how many tiles of the picture the 3DS does not have exactly yet
size_t Client::TilesNotExact() const {
    size_t n = 0;
    for (size_t t = 0; t < tile_level.size(); t++) {
        if (tile_level[t] != 0 && (t >= tile_active.size() || tile_active[t])) {
            n++;
        }
    }
    return n;
}

// counts pictures in a row with many packets unconfirmed; true from the second
bool Client::NoteQueueSuspect(bool behind) {
    queue_suspect = behind ? queue_suspect + 1 : 0;
    return queue_suspect >= 2;
}

void Client::TilePace() {
    const int64_t now = NowMs();
    if (!TileDivFits(tile_div)) { // (the 20 fps option was switched off)
        TileSlower();
        return;
    }
    // what the pictures need at this rate vs what the WiFi currently allows
    const double need = tile_frame_bytes * (60.0 / tile_div);
    if (need > 0.9 * budget_bytes) {
        TileSlower();
        return;
    }
    int faster = 0;
    for (const int d : kTileDivs) {
        if (d < tile_div && TileDivFits(d)) {
            faster = d;
        }
    }
    if (faster == 0) {
        tile_room_since = now;
        return;
    }
    // (with the top screen a picture is sized for 30 a second at ~70 % of the rate: going
    // faster may then use more of it)
    const double room_share = (tiles_mode & CaptureMode::ModeTop) ? 0.8 : 0.6;
    const bool room = tile_frame_bytes * (60.0 / faster) < room_share * budget_bytes &&
                      now - queue_cut_ms > 3000;
    if (!room) {
        tile_room_since = now;
    } else if (now - tile_room_since > 3000) {
        tile_div = faster;
        tile_room_since = now;
    }
}

// Decide for packets in flight whether the 3DS got them; lost packets get
// their tiles queued for resending right away.
void Client::ProcessAcks() {
    bool valid;
    uint32_t a_seq;
    uint64_t a_mask;
    std::scoped_lock ring_lock{video_mutex}; // (acked_ring is filled by the input thread)
    {
        valid = ack_valid || ack_new;
        ack_valid = valid;
        ack_new = false;
        a_seq = ack_seq;
        a_mask = ack_mask;
    }

    const int64_t now = NowMs();
    // how many packets went out that the 3DS has not confirmed yet: a real queue in the WiFi
    if (valid) {
        acks_behind = static_cast<int32_t>((video_seq - 1) - a_seq);
        // (the receipts go further: the WiFi carries our packets)
        if (a_seq != ack_progress_seq || ack_progress_ms == 0) {
            ack_progress_seq = a_seq;
            ack_progress_ms = now;
        }
    }
    // a packet counted lost: what it means for the picture (see below)
    // (after_resend: it went again and no receipt came - the 3DS, which asked for it, also
    // asks for the key frame itself if it really lacks it; its receipt may only have been
    // left out, as one far behind the newest seq is not in the receipts' 64)
    const auto count_lost = [&](const SentPacket& p, bool after_resend) {
        for (const uint16_t t : p.tiles) {
            tile_level[t] = 255;
        }
        // a data packet not confirmed: the 3DS could not rebuild it from the parity (it
        // confirms a rebuilt one as if it had arrived) and waits for a key frame - unless
        // one went out after it already (the test: switching 3D on, the 3DS missed
        // packets while its decoder started anew, and every one of them asked for a key
        // frame again: 119 in 10 s, 36 % lost). The 3DS asks for the key frame itself;
        // the receipts only stand in if it does not (see VideoWorker). And for a while
        // more repair packets go with every frame. A lost parity packet breaks nothing.
        if (p.h264 && !p.parity) {
            stats_lost_data++;
            if (p.parts != 0) {
                stats_lost_pos[std::min(2, p.index * 3 / p.parts)]++;
            }
            if (static_cast<int32_t>(p.seq - h264_key_seq) >= 0) {
                if (h264_unrepaired_ms == 0 && !after_resend) {
                    h264_unrepaired_ms = NowMs();
                }
                h264_boost_until = NowMs() + 20'000;
                h264_loss_since_key = true;
            }
        } else if (p.h264) {
            stats_lost_parity++;
        }
        if (p.h264) {
            half_lost++;
        }
        stat_lost++;
        last_loss_ms = NowMs();
        stats_lost++;
        watch_lost++;
    };
    // the 3DS asked for it again and it went again (LINK_VIDCAP_NACK) not long ago
    const auto resent_recently = [&](uint32_t sq) {
        const uint32_t slot = sq & (kNackRing - 1);
        std::scoped_lock nlock{nack_mutex};
        return nacked_seq[slot] == sq && nacked_ms[slot] != 0 && now - nacked_ms[slot] < 250;
    };
    while (!in_flight.empty()) {
        SentPacket& p = in_flight.front();
        bool received = false, lost = false;
        if (valid) {
            const int32_t d = static_cast<int32_t>(a_seq - p.seq);
            if (d >= 0) {
                received = (d < 64 && ((a_mask >> d) & 1)) ||
                           acked_ring[p.seq & (kAckRing - 1)] == p.seq;
                if (p.h264 || p.fec) {
                    // the 3DS may still rebuild it from the parity at the end of its frame:
                    // only lost once packets after the whole frame were confirmed
                    lost = !received && static_cast<int32_t>(a_seq - p.frame_end) >= 2;
                } else {
                    lost = !received && d >= 3; // newer packets arrived, this one did not
                }
            }
        }
        // no receipt in time (e.g. it was the last packet before a pause). The 3DS WiFi
        // sometimes holds its packets back a while: H.264 waits longer, since a wrong
        // "lost" costs a key frame there
        // (with parity: 600 ms - a queue in the WiFi is no loss, and counting it as one sent
        // everything again and made the queue longer still, see QueueDelay)
        if (!received && now - p.sent_ms > (p.h264 ? 400 : p.fec ? 600 : 150)) {
            lost = true;
        }
        if (!received && !lost) {
            break;
        }
        if (lost && p.h264 && resent_recently(p.seq)) {
            // it went again: its receipt comes a round trip later (waited for aside, so the
            // packets behind it are judged as usual meanwhile)
            nack_wait.push_back(std::move(p));
            in_flight.pop_front();
            continue;
        }
        if (lost) {
            count_lost(p, false);
        } else {
            // a packet that went again, confirmed before it counted as lost (its first one may
            // have come late, or the one sent again came quickly): for the log only
            if (p.h264 && resent_recently(p.seq)) {
                stats_resent_ok++;
            }
            stat_received++;
            stats_received++;
            watch_received++;
            if (p.h264) {
                half_received++;
            }
            NoteAckDelay(now - p.sent_ms, now);
        }
        in_flight.pop_front();
    }

    // Packets that went again: confirmed - the frame was saved (no key frame); for the data
    // rate they still count as lost (the WiFi lost them once). No receipt 250 ms after
    // going again: lost after all, as above
    for (auto it = nack_wait.begin(); it != nack_wait.end();) {
        const int32_t d = static_cast<int32_t>(a_seq - it->seq);
        const bool got = (valid && d >= 0 && d < 64 && ((a_mask >> d) & 1)) ||
                         acked_ring[it->seq & (kAckRing - 1)] == it->seq;
        if (got) {
            stats_resent_ok++;
            stat_lost++;
            half_lost++;
            stats_received++;
            watch_received++;
            it = nack_wait.erase(it);
        } else if (!resent_recently(it->seq) || nack_wait.size() > 512) {
            stats_resent_lost++;
            count_lost(*it, true);
            it = nack_wait.erase(it);
        } else {
            ++it;
        }
    }

    // Nearly everything "lost": receipts far behind (the WiFi queues our packets - the tests
    // showed 200-900 packets, up to a second) or, should that ever happen, ahead of what we
    // sent (receipts stuck). Behind: much less data at once so the queue drains; ahead:
    // start over with a full picture.
    if (watch_received + watch_lost >= 200) {
        if (watch_lost * 10 >= (watch_received + watch_lost) * 9) {
            const int32_t behind = static_cast<int32_t>((video_seq - 1) - a_seq);
            if (valid && behind < 0) {
                Log(fmt::format("video: receipts ahead of what was sent ({} vs {}) - starting over",
                                a_seq, video_seq - 1));
                video_resync = true;
                h264_force_key = true;
            } else {
                Log(fmt::format("video: the WiFi holds back {} packets - much less data for now",
                                behind));
                queue_squeeze = true;
            }
        }
        watch_received = watch_lost = 0;
    }

    // never let the list grow without bound
    while (in_flight.size() > 2048) {
        for (const uint16_t t : in_flight.front().tiles) {
            tile_level[t] = 255;
        }
        in_flight.pop_front();
    }
}

namespace {

// Encodes one 8x8 tile (rows `stride` apart - the picture's width) as compactly as
// possible. Returns the tile type and writes the payload (at most 128 bytes) into `out`.
unsigned EncodeTile(const uint16_t* src, int stride, uint8_t* out, size_t& size) {
    uint16_t pal[16];
    int n = 0;
    for (int y = 0; y < 8 && n <= 16; y++) {
        for (int x = 0; x < 8; x++) {
            const uint16_t c = src[y * stride + x];
            int i = 0;
            while (i < n && pal[i] != c) {
                i++;
            }
            if (i == n) {
                if (n == 16) {
                    n = 17;
                    break;
                }
                pal[n++] = c;
            }
        }
    }

    auto index_of = [&](uint16_t c) {
        int i = 0;
        while (pal[i] != c) {
            i++;
        }
        return i;
    };

    if (n == 1) {
        std::memcpy(out, &pal[0], 2);
        size = 2;
        return LINK_TILE_SOLID_T;
    }
    if (n == 2) {
        std::memcpy(out, pal, 4);
        for (int y = 0; y < 8; y++) {
            uint8_t row = 0;
            for (int x = 0; x < 8; x++) {
                if (index_of(src[y * stride + x])) {
                    row |= static_cast<uint8_t>(1 << x);
                }
            }
            out[4 + y] = row;
        }
        size = 12;
        return LINK_TILE_PAL2;
    }
    if (n <= 4) {
        std::memset(out, 0, 8);
        std::memcpy(out, pal, static_cast<size_t>(n) * 2);
        for (int y = 0; y < 8; y++) {
            uint16_t row = 0;
            for (int x = 0; x < 8; x++) {
                row |= static_cast<uint16_t>(index_of(src[y * stride + x]) << (x * 2));
            }
            std::memcpy(out + 8 + y * 2, &row, 2);
        }
        size = 24;
        return LINK_TILE_PAL4;
    }
    if (n <= 16) {
        std::memset(out, 0, 32);
        std::memcpy(out, pal, static_cast<size_t>(n) * 2);
        for (int y = 0; y < 8; y++) {
            uint32_t row = 0;
            for (int x = 0; x < 8; x++) {
                row |= static_cast<uint32_t>(index_of(src[y * stride + x])) << (x * 4);
            }
            std::memcpy(out + 32 + y * 4, &row, 4);
        }
        size = 64;
        return LINK_TILE_PAL16;
    }
    for (int y = 0; y < 8; y++) {
        std::memcpy(out + y * 16, &src[y * stride], 16);
    }
    size = 128;
    return LINK_TILE_RAW;
}

// lossy previews: average 2x2 (HALF, 4x4 result) or 4x4 (QUARTER, 2x2 result) blocks
void EncodeReduced(const uint16_t* src, int stride, int block, uint16_t* out) {
    const int n = 8 / block;
    for (int by = 0; by < n; by++) {
        for (int bx = 0; bx < n; bx++) {
            unsigned r = 0, g = 0, b = 0;
            for (int dy = 0; dy < block; dy++) {
                for (int dx = 0; dx < block; dx++) {
                    const uint16_t c = src[(by * block + dy) * stride + bx * block + dx];
                    r += c >> 11;
                    g += (c >> 5) & 0x3F;
                    b += c & 0x1F;
                }
            }
            const unsigned cnt = static_cast<unsigned>(block * block);
            out[by * n + bx] =
                static_cast<uint16_t>(((r / cnt) << 11) | ((g / cnt) << 5) | (b / cnt));
        }
    }
}

// BC1 (see LINK_VIDCAP_TILE_BC1): (2a + b) / 3 per channel, exactly as the 3DS does it
uint16_t Bc1Mix(uint16_t a, uint16_t b) {
    const unsigned r = (2 * (a >> 11) + (b >> 11)) / 3;
    const unsigned g = (2 * ((a >> 5) & 63) + ((b >> 5) & 63)) / 3;
    const unsigned bl = (2 * (a & 31) + (b & 31)) / 3;
    return static_cast<uint16_t>((r << 11) | (g << 5) | bl);
}

// the indices for a block with these two colours; returns the error (red and blue count
// twice: 5 bits against green's 6)
unsigned Bc1Indices(const int (&px)[16][3], uint16_t c0, uint16_t c1, uint32_t& idx) {
    const uint16_t pal[4] = {c0, c1, Bc1Mix(c0, c1), Bc1Mix(c1, c0)};
    int pc[4][3];
    for (int k = 0; k < 4; k++) {
        pc[k][0] = pal[k] >> 11;
        pc[k][1] = (pal[k] >> 5) & 63;
        pc[k][2] = pal[k] & 31;
    }
    unsigned err = 0;
    idx = 0;
    for (int i = 0; i < 16; i++) {
        unsigned best = ~0u;
        uint32_t bk = 0;
        for (uint32_t k = 0; k < 4; k++) {
            const int dr = (px[i][0] - pc[k][0]) * 2, dg = px[i][1] - pc[k][1],
                      db = (px[i][2] - pc[k][2]) * 2;
            const unsigned d = static_cast<unsigned>(dr * dr + dg * dg + db * db);
            if (d < best) {
                best = d;
                bk = k;
            }
        }
        err += best;
        idx |= bk << (2 * i);
    }
    return err;
}

// one 4x4 block (rows `stride` apart) as BC1: 8 bytes
void EncodeBc1Block(const uint16_t* src, int stride, uint8_t* out) {
    int px[16][3];
    for (int i = 0; i < 16; i++) {
        const uint16_t c = src[(i / 4) * stride + (i % 4)];
        px[i][0] = c >> 11;
        px[i][1] = (c >> 5) & 63;
        px[i][2] = c & 31;
    }
    // the two pixels furthest apart as the ends
    int ia = 0, ib = 0, widest = -1;
    for (int a = 0; a < 16; a++) {
        for (int b = a + 1; b < 16; b++) {
            const int dr = (px[a][0] - px[b][0]) * 2, dg = px[a][1] - px[b][1],
                      db = (px[a][2] - px[b][2]) * 2;
            const int d = dr * dr + dg * dg + db * db;
            if (d > widest) {
                widest = d;
                ia = a;
                ib = b;
            }
        }
    }
    const auto pack = [](double r, double g, double b) {
        const int ri = std::clamp(static_cast<int>(r + 0.5), 0, 31);
        const int gi = std::clamp(static_cast<int>(g + 0.5), 0, 63);
        const int bi = std::clamp(static_cast<int>(b + 0.5), 0, 31);
        return static_cast<uint16_t>((ri << 11) | (gi << 5) | bi);
    };
    uint16_t c0 = pack(px[ia][0], px[ia][1], px[ia][2]);
    uint16_t c1 = pack(px[ib][0], px[ib][1], px[ib][2]);
    uint32_t idx;
    unsigned err = Bc1Indices(px, c0, c1, idx);
    // then the ends that fit these indices best (least squares), twice, if that is closer
    for (int pass = 0; pass < 2 && err > 0; pass++) {
        static constexpr double kW[4] = {1.0, 0.0, 2.0 / 3.0, 1.0 / 3.0};
        double aa = 0, ab = 0, bb = 0, x[3] = {}, y[3] = {};
        for (int i = 0; i < 16; i++) {
            const double w = kW[(idx >> (2 * i)) & 3];
            aa += w * w;
            ab += w * (1 - w);
            bb += (1 - w) * (1 - w);
            for (int ch = 0; ch < 3; ch++) {
                x[ch] += w * px[i][ch];
                y[ch] += (1 - w) * px[i][ch];
            }
        }
        const double det = aa * bb - ab * ab;
        if (det < 1e-6) {
            break;
        }
        double e0[3], e1[3];
        for (int ch = 0; ch < 3; ch++) {
            e0[ch] = (x[ch] * bb - y[ch] * ab) / det;
            e1[ch] = (y[ch] * aa - x[ch] * ab) / det;
        }
        const uint16_t n0 = pack(e0[0], e0[1], e0[2]), n1 = pack(e1[0], e1[1], e1[2]);
        uint32_t nidx;
        const unsigned nerr = Bc1Indices(px, n0, n1, nidx);
        if (nerr >= err) {
            break;
        }
        c0 = n0;
        c1 = n1;
        idx = nidx;
        err = nerr;
    }
    std::memcpy(out, &c0, 2);
    std::memcpy(out + 2, &c1, 2);
    std::memcpy(out + 4, &idx, 4);
}

// an 8x8 tile as BC1: four blocks (top left, top right, bottom left, bottom right), 32 bytes
void EncodeBc1(const uint16_t* src, int stride, uint8_t* out) {
    for (int blk = 0; blk < 4; blk++) {
        EncodeBc1Block(src + (blk >> 1) * 4 * stride + (blk & 1) * 4, stride, out + blk * 8);
    }
}

struct EncTile {
    int t;
    unsigned type;
    size_t size;
    uint8_t level; // 0 exact, 1 half (or BC1), 2 quarter
    uint8_t data[128];
};

// bc1: level 1 as BC1 instead of half the resolution (LINK_VIDCAP_TILE_BC1)
void MakeLevel(EncTile& e, const uint16_t* src, int stride, uint8_t level, bool bc1) {
    e.level = level;
    if (level == 0) {
        e.type = EncodeTile(src, stride, e.data, e.size);
    } else {
        if (level == 1 && bc1) {
            EncodeBc1(src, stride, e.data);
        } else {
            uint16_t px[16];
            EncodeReduced(src, stride, level == 1 ? 2 : 4, px);
            std::memcpy(e.data, px, level == 1 ? 32 : 8);
        }
        e.type = level == 1 ? LINK_TILE_HALF : LINK_TILE_QUARTER;
        e.size = level == 1 ? 32 : 8;
        // exact encodings that are already tiny are never worth reducing
        uint8_t tmp[128];
        size_t exact_size;
        const unsigned exact_type = EncodeTile(src, stride, tmp, exact_size);
        if (exact_size <= e.size) {
            e.type = exact_type;
            e.size = exact_size;
            std::memcpy(e.data, tmp, exact_size);
            e.level = 0;
        }
    }
}

// runs fn(i) for i = 0 .. n-1 on several threads (tiles of a picture: the top screen as BC1
// took ~14 ms on one)
template <typename Fn>
void ParallelFor(size_t n, Fn fn) {
    const size_t threads =
        std::min<size_t>(std::max(1u, std::thread::hardware_concurrency()), 8);
    if (n < 256 || threads < 2) {
        for (size_t i = 0; i < n; i++) {
            fn(i);
        }
        return;
    }
    std::vector<std::thread> pool;
    const size_t chunk = (n + threads - 1) / threads;
    for (size_t k = 1; k < threads; k++) {
        const size_t a = k * chunk, b = std::min(n, a + chunk);
        if (a >= b) {
            break;
        }
        pool.emplace_back([a, b, &fn] {
            for (size_t i = a; i < b; i++) {
                fn(i);
            }
        });
    }
    for (size_t i = 0; i < std::min(n, chunk); i++) {
        fn(i);
    }
    for (auto& th : pool) {
        th.join();
    }
}

// the screen of tile t (LINK_TILE_SCREEN_*) and its number there
unsigned TileScreen(int t) {
    return t < kTiles               ? LINK_TILE_SCREEN_BOTTOM
           : t < kTiles + kTopTiles ? LINK_TILE_SCREEN_TOP
                                    : LINK_TILE_SCREEN_RIGHT;
}
int TileLocal(int t) {
    return t < kTiles ? t : (t - kTiles) % kTopTiles;
}
// whether a picture of this capture mode holds tile t
bool TileInMode(int t, uint32_t mode) {
    const bool top = (mode & CaptureMode::ModeTop) != 0;
    switch (TileScreen(t)) {
    case LINK_TILE_SCREEN_BOTTOM:
        return !top || !(mode & CaptureMode::ModeNoBottom);
    case LINK_TILE_SCREEN_TOP:
        return top;
    default:
        return top && (mode & CaptureMode::ModeStereo);
    }
}
// where tile t starts in a picture of this mode (see LinkCapture: the top screen at the
// top left, its right eye 400 pixels further, the bottom screen below it 40 pixels in)
int TileBase(int t, uint32_t mode) {
    const int sw = static_cast<int>(CaptureMode::WidthOf(mode));
    if (t < kTiles) {
        const bool top = (mode & CaptureMode::ModeTop) != 0;
        return ((t / kTilesX) * 8 + (top ? 240 : 0)) * sw + (t % kTilesX) * 8 + (top ? 40 : 0);
    }
    const int l = TileLocal(t);
    return (l / kTopTilesX) * 8 * sw + (l % kTopTilesX) * 8 +
           (TileScreen(t) == LINK_TILE_SCREEN_RIGHT ? 400 : 0);
}

} // namespace

namespace {
int TilePayload(unsigned type) {
    switch (type) {
    case LINK_TILE_RAW: return 128;
    case LINK_TILE_SOLID_T: return 2;
    case LINK_TILE_PAL2: return 12;
    case LINK_TILE_PAL4: return 24;
    case LINK_TILE_PAL16: return 64;
    case LINK_TILE_HALF: return 32;
    case LINK_TILE_QUARTER: return 8;
    case LINK_TILE_META: return 4;
    default: return -1;
    }
}
} // namespace

// Tiles packed with LZ4 (see LinkProto.h): each raw packet (up to about twice the size of a
// packet) is packed; a packed packet that is still too big, or one that packing does not make
// smaller, is split at its middle entry until every piece fits - packed or as it is.
void Client::PackTilePackets(std::vector<std::vector<uint8_t>>& packets,
                             std::vector<std::vector<uint16_t>>& packet_tiles) {
    constexpr size_t H = sizeof(LinkFramePacket);
    std::vector<std::vector<uint8_t>> out;
    std::vector<std::vector<uint16_t>> out_tiles;
    std::vector<char> lz(LZ4_compressBound(4096));
    for (size_t p = 0; p < packets.size(); p++) {
        const std::vector<uint8_t>& raw = packets[p];
        // the entries: where each starts, and whether it is a tile (META is not)
        struct Ent {
            size_t off, len;
            bool tile;
        };
        std::vector<Ent> ents;
        for (size_t off = H; off + 2 <= raw.size();) {
            uint16_t head;
            std::memcpy(&head, &raw[off], 2);
            const unsigned type = head >> LINK_TILE_TYPE_SHIFT;
            const int sz = TilePayload(type);
            if (sz < 0 || off + 2 + sz > raw.size()) {
                break;
            }
            ents.push_back({off, static_cast<size_t>(2 + sz), type != LINK_TILE_META});
            off += 2 + sz;
        }
        // tiles of this packet, in entry order
        const std::vector<uint16_t>& tiles = packet_tiles[p];
        std::vector<size_t> tile_index(ents.size());
        for (size_t i = 0, t = 0; i < ents.size(); i++) {
            tile_index[i] = t;
            if (ents[i].tile) {
                t++;
            }
        }
        // entries [a, b) as one packet, split if needed
        auto pack_range = [&](auto&& self, size_t a, size_t b) -> void {
            if (a >= b) {
                return;
            }
            const size_t from = ents[a].off, to = ents[b - 1].off + ents[b - 1].len;
            const size_t rawlen = to - from;
            const int c = LZ4_compress_default(reinterpret_cast<const char*>(&raw[from]), lz.data(),
                                               static_cast<int>(rawlen), static_cast<int>(lz.size()));
            std::vector<uint8_t> pk;
            LinkFramePacket hdr = {};
            hdr.entryCount = static_cast<uint16_t>(b - a);
            // MDFX: with the packed size (a packet rebuilt on the 3DS is zero-padded, and LZ4
            // needs the exact size - with MDFZ every rebuilt packed packet was lost there)
            const size_t zh = tile_lz4x ? 4 : 2;
            if (c > 0 && static_cast<size_t>(c) + zh < rawlen &&
                H + zh + static_cast<size_t>(c) <= LINK_FRAME_MAX_BYTES) {
                hdr.magic = tile_lz4x ? LINK_FRAMEZX_MAGIC : LINK_FRAMEZ_MAGIC;
                pk.resize(H + zh + c);
                const uint16_t rl = static_cast<uint16_t>(rawlen);
                const uint16_t pl = static_cast<uint16_t>(c);
                std::memcpy(&pk[H], &rl, 2);
                if (tile_lz4x) {
                    std::memcpy(&pk[H + 2], &pl, 2);
                }
                std::memcpy(&pk[H + zh], lz.data(), c);
            } else if (H + rawlen <= LINK_FRAME_MAX_BYTES) {
                hdr.magic = LINK_FRAME_MAGIC;
                pk.resize(H + rawlen);
                std::memcpy(&pk[H], &raw[from], rawlen);
            } else {
                const size_t mid = a + (b - a) / 2;
                self(self, a, mid);
                self(self, mid, b);
                return;
            }
            std::memcpy(pk.data(), &hdr, H);
            stats_cmp_raw += rawlen;
            stats_cmp_lz4 += pk.size() - H;
            const size_t t0 = tile_index[a];
            const size_t t1 = b < ents.size() ? tile_index[b] : tiles.size();
            out.push_back(std::move(pk));
            out_tiles.emplace_back(tiles.begin() + t0, tiles.begin() + t1);
        };
        pack_range(pack_range, 0, ents.size());
    }
    // how well it packs: the next frames may then take that much more (see SendTiles)
    size_t raw_sum = 0, packed_sum = 0;
    for (const auto& pk : out) {
        packed_sum += pk.size();
    }
    for (const auto& pk : packets) {
        raw_sum += pk.size();
    }
    if (raw_sum > 4096) {
        lz4_ratio = 0.8 * lz4_ratio + 0.2 * (static_cast<double>(packed_sum) / raw_sum);
    }
    packets = std::move(out);
    packet_tiles = std::move(out_tiles);
}

void Client::SendTiles(const std::vector<uint16_t>& frame, uint32_t mode) {
    // Rule: every tile whose content changed is sent in the same update, so the
    // 3DS never shows a mix of old and new. The data rate follows the WiFi (less when
    // packets get lost); a frame may take up to kMaxFrameSeconds of it. Big changes
    // (fast scrolling) therefore come sharp, at a lower frame rate - frames that
    // arrive meanwhile are skipped, their changes go with the next one. Only if a
    // frame would take longer are tiles sent coarser (half, then quarter
    // resolution). Spare budget sharpens previews and refreshes a few tiles.
    // The top screen (and its right eye) are tiles of the same picture (see TileBase).
    constexpr double kMinRate = 0.5e6, kMaxRate = 4.0e6; // bytes per second
    constexpr double kMaxFrameSeconds = 0.09;

    const int stride = static_cast<int>(CaptureMode::WidthOf(mode));
    if (frame.size() != static_cast<size_t>(stride) * CaptureMode::HeightOf(mode)) {
        return;
    }
    const auto encode_t0 = std::chrono::steady_clock::now();
    if (video_resync.exchange(false) || shown_tiles.size() != static_cast<size_t>(kAllTiles) * 64) {
        shown_tiles.assign(static_cast<size_t>(kAllTiles) * 64, 0);
        tile_level.assign(kAllTiles, 255); // send everything
        tile_active.assign(kAllTiles, 0);
        tiles_mode_valid = false;
        in_flight.clear();
        nack_wait.clear();
        {
            std::scoped_lock lock{video_mutex};
            ack_valid = ack_new = false;
        }
        if (video_seq == 0) { // start where a previous session cannot be ahead
            video_seq = static_cast<uint32_t>(NowMs() * 4);
        }
        budget_bytes = 1.5e6; // the data rate, bytes per second
        stat_received = stat_lost = 0;
    }
    // the screens in the picture: one that comes newly into it is sent whole (the 3DS has
    // nothing or an old picture there); the 3DS learns the layout from a META entry
    if (!tiles_mode_valid || mode != tiles_mode) {
        active_tiles.clear();
        for (int t = 0; t < kAllTiles; t++) {
            const bool on = TileInMode(t, mode);
            if (on && !tile_active[t]) {
                tile_level[t] = 255;
            } else if (!on) {
                tile_level[t] = 0; // (nothing pending for it)
            }
            tile_active[t] = on;
            if (on) {
                active_tiles.push_back(static_cast<uint16_t>(t));
            }
        }
        tiles_mode = mode;
        tiles_mode_valid = true;
        tiles_layout_due = true;
        refresh_cursor = scan_start = 0;
    }
    const bool with_top = (mode & CaptureMode::ModeTop) != 0;
    // moving tiles that do not fit go as BC1 (close to the picture) instead of half size
    const bool bc1 = tile_bc1 && tile_top;
    const int n_active = static_cast<int>(active_tiles.size());
    // every tile again now and then, in case one went wrong unnoticed: all in ~75 frames
    const int refresh_per_frame = std::max(16, n_active / 75);

    // adapt the data rate: more while the WiFi keeps up, less when packets get lost
    if (stat_received + stat_lost >= 30) {
        const double loss = static_cast<double>(stat_lost) / (stat_received + stat_lost);
        // the WiFi is full (the 3DS's own packets - the buttons! - get stuck too): less
        if (loss > 0.05) {
            budget_bytes *= 0.8;
        } else if (loss < 0.02 && NowMs() - queue_cut_ms > 1000) {
            budget_bytes += 50e3; // (not right after a queue: let it drain first)
        }
        budget_bytes = std::min(kMaxRate, std::max(kMinRate, budget_bytes));
        stat_received = stat_lost = 0;
    }
    // the buttons come first: if their packets got stuck, make room at once
    if (input_squeeze.exchange(false)) {
        budget_bytes = std::max(kMinRate, budget_bytes * 0.7);
    }
    // a queue builds up in the WiFi (receipts come later and later, no loss yet): less,
    // before the picture lags behind by hundreds of ms
    // Cut from what actually goes out, not from the allowance: the picture uses ~1.1 MB/s of
    // an allowance of up to 3.9, so cutting the allowance did nothing (the test: queues of
    // 500 packets while it was cut 10 times)
    const double actual = std::max(kMinRate, tiles_rate_actual);
    if (queue_squeeze.exchange(false)) {
        budget_bytes = std::max(kMinRate, std::min(budget_bytes, actual) * 0.5);
        queue_cut_ms = NowMs();
        TileSlower();
    } else if (NoteQueueSuspect(acks_behind > std::max(150.0, 2.5 * tile_frame_packets)) &&
               NowMs() - queue_cut_ms > 200) {
        // (two pictures in a row: one alone was a WiFi pause of 100-250 ms - every 5-10 s in
        // the test, without any loss, and each cut took the rate down to 15-20 a second)
        queue_suspect = 0;
        // More than ~150 packets out but not confirmed (~150 ms of picture at 30 fps): a real
        // queue. (Receipt times were too noisy - the PC looks at them only once a frame - and
        // their spikes alone kept halving the frame rate without any queue.)
        // With the top screen a picture alone has ~100 packets (with the parity): then only
        // beyond two and a half pictures (the test: a cut every 10 s without any loss, each
        // time down to 10-15 a second)
        queue_cut_ms = NowMs();
        stats_queue_cuts++;
        if (NowMs() - last_loss_ms > 2000) {
            // nothing lost for 2 s: the WiFi only paused (all arrives, just late) - a little
            // less, but the frame rate stays (the test: still a dip to 20 a second every
            // ~10 s with only the top screen, all without loss)
            budget_bytes = std::max(kMinRate, budget_bytes * 0.9);
        } else {
            budget_bytes = std::max(kMinRate, std::min(budget_bytes, actual) * 0.75);
            TileSlower();
        }
    }
    const double bytes_per_sec = budget_bytes;
    // sending is paced at the data rate (no bursts for the 3DS WiFi; faster pacing went
    // with the picture stopping in a test)
    const double pace_bytes_per_sec = bytes_per_sec;
    // with the 3DS pacing by time stamps a frame must be out within one picture of a 30 fps
    // game (else it is late and the next one waits): bigger changes come as previews first
    // (packed with LZ4, the same bytes on the air hold that much more)
    // (at most a 30 fps period's worth even at a lower rate: a bigger picture takes the
    // WiFi longer than a frame, and then everything waits - the time left over sharpens)
    double window = tile_ts ? std::min(tile_div / 60.0, 1.0 / 30.0) : kMaxFrameSeconds;
    if (!with_top && top_quality.load() == 2) {
        // only the bottom screen, "Smoother": what moves comes as BC1 for ~30 a second (else
        // exact, ~15 a second in a race - the best picture, as wanted)
        window = std::min(window, 0.45 / 30.0);
    } else if (with_top) {
        // with the top screen far more changes (3D games move everywhere). A picture gets what
        // the WiFi carries at the rate aimed for ("With the top picture": sharper 15 a second,
        // balanced and smoother 30), with room to spare - else the steady rate (TilePace)
        // halves: the test with a whole 1/30 s each gave ~90 KB pictures at only 15 a second.
        // What moves comes as BC1 then (smoother: more of it, less data) and gets exact once
        // it stands still.
        constexpr double kTopFps[3] = {15.0, 30.0, 30.0};
        // (the test with 70 %: pictures of ~80 KB, 20 a second - 30 needed more than the
        // 3DS WiFi keeps up steadily; now ~55 KB, the top screen alone fits as BC1)
        // (0.75/0.55/0.45 before: at 1.5-2 MB/s the 3DS's WiFi built up queues -
        // receipts after 30-60 ms instead of ~6, pauses of 0.3-0.6 s, then everything
        // coarse at once; a bit less data per picture keeps it out of that)
        constexpr double kTopShare[3] = {0.60, 0.45, 0.35};
        const int q = std::clamp(top_quality.load(), 0, 2);
        window = kTopShare[q] / kTopFps[q];
    }
    const double packed = tile_lz4 ? std::clamp(lz4_ratio, 0.35, 1.0) : 1.0;
    size_t budget = static_cast<size_t>(bytes_per_sec * window / packed /
                                        (tile_rs ? 4.0 / 3.0 : 1.0)); // the parity goes out too
    // no more packets than the 3DS can repair (it keeps a frame's packets for that)
    const size_t max_packets = tile_top ? LINK_TILE_MAX_PACKETS_TOP : LINK_TILE_MAX_PACKETS;
    budget = std::min(budget, static_cast<size_t>((max_packets - 16) *
                                                  (LINK_FRAME_MAX_BYTES - sizeof(LinkFramePacket)) /
                                                  packed));

    auto content_changed = [&](int t) {
        const uint16_t* src = &frame[TileBase(t, mode)];
        const uint16_t* had = &shown_tiles[static_cast<size_t>(t) * 64];
        for (int y = 0; y < 8; y++) {
            if (std::memcmp(src + y * stride, had + y * 8, 16) != 0) {
                return true;
            }
        }
        return false;
    };

    // 1) mandatory: changed content or unknown state (lost packets)
    std::vector<EncTile> must;
    std::vector<uint8_t> is_must(kAllTiles, 0);
    size_t total = 0;
    for (const uint16_t t : active_tiles) {
        if (tile_level[t] != 255 && !content_changed(t)) {
            continue;
        }
        is_must[t] = 1;
        EncTile e;
        e.t = t;
        must.push_back(e);
    }
    ParallelFor(must.size(), [&](size_t i) {
        MakeLevel(must[i], &frame[TileBase(must[i].t, mode)], stride, 0, bc1);
    });
    for (const EncTile& e : must) {
        total += 2 + e.size;
    }
    // too much: the coarser form of every tile it would make smaller, made at once (BC1 is
    // the slow part)
    std::vector<EncTile> coarse;
    if (total > budget) {
        coarse.resize(must.size());
        ParallelFor(must.size(), [&](size_t i) {
            EncTile& c = coarse[i];
            c.t = must[i].t;
            c.level = 0;
            if (must[i].size <= 32) {
                return; // (exact is no bigger)
            }
            const uint16_t* src = &frame[TileBase(c.t, mode)];
            c.level = 1;
            c.type = LINK_TILE_HALF;
            c.size = 32;
            if (bc1) {
                EncodeBc1(src, stride, c.data);
            } else {
                uint16_t px[16];
                EncodeReduced(src, stride, 2, px);
                std::memcpy(c.data, px, 32);
            }
        });
    }

    // degrade the biggest tiles step by step until everything fits
    for (uint8_t level = 1; level <= 2 && total > budget; level++) {
        std::vector<size_t> idx(must.size());
        for (size_t i = 0; i < idx.size(); i++) {
            idx[i] = i;
        }
        // with the top screen the bottom one gets coarser first (the eyes are on the top)
        std::sort(idx.begin(), idx.end(), [&](size_t a, size_t b) {
            if (with_top) {
                const bool ba = must[a].t < kTiles, bb = must[b].t < kTiles;
                if (ba != bb) {
                    return ba;
                }
            }
            return must[a].size > must[b].size;
        });
        for (const size_t i : idx) {
            if (total <= budget) {
                break;
            }
            EncTile& e = must[i];
            if (e.level >= level) {
                continue;
            }
            const size_t before = e.size;
            if (level == 1) {
                if (coarse[i].level != 1) {
                    continue; // (exact is as small)
                }
                e = coarse[i];
            } else {
                MakeLevel(e, &frame[TileBase(e.t, mode)], stride, level, bc1);
            }
            total = total - before + e.size;
        }
    }

    // 2) optional, with what is left: sharpen previews, refresh a few tiles
    std::vector<EncTile> extra;
    size_t room = total < budget ? budget - total : 0;
    std::vector<uint8_t> is_refresh(kAllTiles, 0);
    const uint32_t n_list = static_cast<uint32_t>(n_active);
    if (n_list > 0) {
        for (int i = 0; i < refresh_per_frame; i++) {
            is_refresh[active_tiles[(refresh_cursor + static_cast<uint32_t>(i)) % n_list]] = 1;
        }
        refresh_cursor = (refresh_cursor + static_cast<uint32_t>(refresh_per_frame)) % n_list;
    }
    int last_extra = -1;
    for (int i = 0; i < n_active && room > 12; i++) {
        const int pos = static_cast<int>((scan_start + static_cast<uint32_t>(i)) % n_list);
        const int t = active_tiles[pos];
        if (is_must[t]) {
            continue;
        }
        if (tile_level[t] == 0 && !is_refresh[t]) {
            continue;
        }
        EncTile e;
        e.t = t;
        MakeLevel(e, &frame[TileBase(t, mode)], stride, 0, bc1);
        if (2 + e.size > room && tile_level[t] == 2) {
            MakeLevel(e, &frame[TileBase(t, mode)], stride, 1, bc1); // at least one step sharper
        }
        if (2 + e.size > room || (e.level >= tile_level[t] && !is_refresh[t])) {
            continue;
        }
        room -= 2 + e.size;
        extra.push_back(e);
        last_extra = pos;
    }
    if (last_extra >= 0) {
        scan_start = static_cast<uint32_t>(last_extra + 1) % n_list;
    }

    // (a new layout goes out even without tiles: e.g. 3D switched off, the right eye goes)
    if (must.empty() && extra.empty() && !(tile_top && tiles_layout_due)) {
        return;
    }
    const auto send_t0 = std::chrono::steady_clock::now();
    tiles_sent_ms = NowMs();
    stats_encode_ms +=
        std::chrono::duration<double, std::milli>(send_t0 - encode_t0).count();

    // 3) pack: mandatory tiles first, then the extras
    std::vector<std::vector<uint8_t>> packets;
    std::vector<std::vector<uint16_t>> packet_tiles;
    std::vector<uint8_t> cur;
    std::vector<uint16_t> cur_tiles;
    uint16_t cur_entries = 0;
    auto finish = [&]() {
        if (!cur_entries) {
            return;
        }
        LinkFramePacket hdr = {};
        hdr.magic = LINK_FRAME_MAGIC;
        hdr.entryCount = cur_entries;
        std::memcpy(cur.data(), &hdr, sizeof(hdr));
        packets.push_back(std::move(cur));
        packet_tiles.push_back(std::move(cur_tiles));
        cur.clear();
        cur_tiles.clear();
        cur_entries = 0;
    };
    // with LZ4 the raw packets may be up to twice as big: each gets packed, and one that
    // does not fit then is split in two halves that fit even unpacked
    const size_t raw_limit = tile_lz4 ? 2 * (LINK_FRAME_MAX_BYTES - sizeof(LinkFramePacket)) - 2 +
                                            sizeof(LinkFramePacket)
                                      : LINK_FRAME_MAX_BYTES;
    auto add = [&](const EncTile& e) {
        const size_t need = 2 + e.size;
        if (cur.empty()) {
            cur.resize(sizeof(LinkFramePacket));
        }
        if (cur.size() + need > raw_limit) {
            finish();
            cur.resize(sizeof(LinkFramePacket));
        }
        const uint16_t head = static_cast<uint16_t>(TileLocal(e.t) |
                                                    (TileScreen(e.t) << LINK_TILE_SCREEN_SHIFT) |
                                                    (e.type << LINK_TILE_TYPE_SHIFT));
        const size_t off = cur.size();
        cur.resize(off + need);
        std::memcpy(&cur[off], &head, 2);
        std::memcpy(&cur[off + 2], e.data, e.size);
        cur_entries++;
        cur_tiles.push_back(static_cast<uint16_t>(e.t));

        const uint16_t* src = &frame[TileBase(e.t, mode)];
        uint16_t* had = &shown_tiles[static_cast<size_t>(e.t) * 64];
        for (int y = 0; y < 8; y++) {
            std::memcpy(had + y * 8, src + y * stride, 16);
        }
        tile_level[e.t] = e.level;
    };
    if (tile_ts) {
        // when the picture was made: the 3DS shows them as evenly paced as they were made
        uint32_t made_ms = static_cast<uint32_t>(static_cast<double>(tile_send_emu) *
                                                 (4481136.0 / 268111856.0) * 1000.0) &
                           0x7FFFFFFFu;
        if (made_ms == 0) {
            made_ms = 1;
        }
        // nothing changed (only sharper previews, refreshes): the time of the picture it
        // belongs to - the 3DS then does not count it as a new picture in its pacing
        if (must.empty() && tile_last_made != 0) {
            made_ms = tile_last_made;
        }
        tile_last_made = made_ms;
        cur.resize(sizeof(LinkFramePacket) + 6);
        const uint16_t head = static_cast<uint16_t>((LINK_TILE_META << LINK_TILE_TYPE_SHIFT) |
                                                    LINK_TILE_META_TIME);
        std::memcpy(&cur[sizeof(LinkFramePacket)], &head, 2);
        std::memcpy(&cur[sizeof(LinkFramePacket) + 2], &made_ms, 4);
        cur_entries = 1;
    }
    if (tile_top) {
        // what the picture holds (every frame: one that gets lost costs nothing then)
        const uint32_t layout =
            (with_top ? LINK_FRAME_TOP : 0u) |
            (with_top && (mode & CaptureMode::ModeStereo) ? LINK_FRAME_STEREO : 0u) |
            (with_top && (mode & CaptureMode::ModeNoBottom) ? LINK_FRAME_NOBOTTOM : 0u) |
            (bc1 ? LINK_FRAME_BC1 : 0u);
        if (cur.empty()) {
            cur.resize(sizeof(LinkFramePacket));
        }
        const size_t off = cur.size();
        cur.resize(off + 6);
        const uint16_t head = static_cast<uint16_t>((LINK_TILE_META << LINK_TILE_TYPE_SHIFT) |
                                                    LINK_TILE_META_LAYOUT);
        std::memcpy(&cur[off], &head, 2);
        std::memcpy(&cur[off + 2], &layout, 4);
        cur_entries++;
        tiles_layout_due = false;
    }
    for (const EncTile& e : must) {
        add(e);
    }
    for (const EncTile& e : extra) {
        add(e);
    }
    finish();
    if (packets.empty()) {
        return;
    }
    if (tile_lz4) {
        PackTilePackets(packets, packet_tiles);
    }

    // how much a lossless compression of each packet would save (only measured, for the log)
    if (!must.empty() && !tile_lz4) {
        std::vector<char> lz(LZ4_compressBound(LINK_FRAME_MAX_BYTES));
        for (const std::vector<uint8_t>& pk : packets) {
            const size_t n = pk.size() - sizeof(LinkFramePacket);
            const uint8_t* d = pk.data() + sizeof(LinkFramePacket);
            stats_cmp_raw += n;
            const int l = LZ4_compress_default(reinterpret_cast<const char*>(d), lz.data(),
                                               static_cast<int>(n), static_cast<int>(lz.size()));
            stats_cmp_lz4 += l > 0 && static_cast<size_t>(l) < n ? static_cast<size_t>(l) : n;
            const std::span<const u8> src(d, n);
            stats_cmp_zstd1 += std::min(n, Common::Compression::CompressDataZSTD(src, 1).size());
            stats_cmp_zstd9 += std::min(n, Common::Compression::CompressDataZSTD(src, 9).size());
        }
    }

    // everything before base_seq is confirmed, or lost and repaired by this frame
    const uint32_t base_seq = in_flight.empty() ? video_seq : in_flight.front().seq;

    sockaddr_in to;
    std::memcpy(&to, video_addr, sizeof(to));
    const uint32_t frame_id = ++video_frame_id;
    const size_t k = packets.size();
    // Reed-Solomon parity (see LinkProto.h): about half extra, at least 2, at most 15
    // about a third extra (at least 2): each byte more takes WiFi time from the buttons
    const size_t groups = !tile_rs || k > max_packets
                              ? 0
                              : std::min<size_t>(LINK_TILE_MAX_PARITY,
                                                 std::max<size_t>(2, (k + 2) / 3));
    const uint32_t first_seq = video_seq;
    for (size_t i = 0; i < k; i++) {
        std::vector<uint8_t>& pk = packets[i];
        LinkFramePacket hdr;
        std::memcpy(&hdr, pk.data(), sizeof(hdr));
        hdr.frameId = frame_id;
        hdr.seq = video_seq++;
        hdr.baseSeq = base_seq;
        hdr.flags = static_cast<uint16_t>((i << LINK_FRAME_INDEX_SHIFT) |
                                          (i + 1 == k ? LINK_FRAME_LAST : 0));
        std::memcpy(pk.data(), &hdr, sizeof(hdr));
    }
    std::vector<uint8_t> parity(groups * LINK_FRAME_MAX_BYTES, 0);
    for (size_t j = 0; j < groups; j++) {
        uint8_t* par = &parity[j * LINK_FRAME_MAX_BYTES];
        for (size_t i = 0; i < k; i++) {
            const uint8_t c = linkCauchy(static_cast<int>(j), static_cast<int>(i),
                                         static_cast<int>(groups));
            uint8_t tab[256];
            for (int x = 0; x < 256; x++) {
                tab[x] = linkGfMul(c, static_cast<uint8_t>(x));
            }
            const std::vector<uint8_t>& pk = packets[i];
            for (size_t b = 0; b < pk.size(); b++) {
                par[b] ^= tab[pk[b]];
            }
        }
    }
    const auto t0 = std::chrono::steady_clock::now();
    size_t sent_bytes = 0;
    std::vector<uint8_t> ppk;
    for (size_t i = 0; i < k + groups; i++) {
        const bool is_parity = i >= k;
        const std::vector<uint8_t>* out = &packets[std::min(i, k - 1)];
        if (is_parity) {
            LinkFramePacket hdr = {};
            hdr.magic = LINK_TILEPAR_MAGIC;
            hdr.frameId = frame_id;
            hdr.seq = first_seq;
            hdr.baseSeq = static_cast<uint32_t>((k << 8) | (groups << 4) | (i - k));
            ppk.resize(sizeof(hdr) + LINK_FRAME_MAX_BYTES);
            std::memcpy(ppk.data(), &hdr, sizeof(hdr));
            std::memcpy(ppk.data() + sizeof(hdr), &parity[(i - k) * LINK_FRAME_MAX_BYTES],
                        LINK_FRAME_MAX_BYTES);
            out = &ppk;
        }
        {
            // own lock: requests must not hold up the picture
            std::scoped_lock lock{udp_mutex};
            if (udp_sock == -1) {
                return;
            }
            sendto(static_cast<sock_t>(udp_sock), reinterpret_cast<const char*>(out->data()),
                   static_cast<int>(out->size()), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
        }
        if (!is_parity) {
            SentPacket sp;
            sp.seq = first_seq + static_cast<uint32_t>(i);
            sp.sent_ms = NowMs();
            sp.tiles = std::move(packet_tiles[i]);
            sp.fec = groups > 0;
            sp.frame_end = first_seq + static_cast<uint32_t>(k - 1);
            in_flight.push_back(std::move(sp));
        }
        sent_bytes += out->size();

        // pacing, so the 3DS WiFi does not get the whole frame as one burst
        const auto due = t0 + std::chrono::microseconds(
                                  static_cast<long long>(sent_bytes * 1e6 / pace_bytes_per_sec));
        while (std::chrono::steady_clock::now() < due && !stop_requested) {
            std::this_thread::yield();
        }
    }
    const double took_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - send_t0)
            .count();
    stats_send_ms += took_ms;
    if (!must.empty()) {
        tile_frame_bytes = 0.8 * tile_frame_bytes + 0.2 * static_cast<double>(sent_bytes);
        tile_frame_packets = 0.8 * tile_frame_packets + 0.2 * static_cast<double>(k + groups);
    }
    // what really goes out per second (for cutting when a queue builds up)
    const int64_t tnow = NowMs();
    if (tiles_rate_last_ms != 0 && tnow > tiles_rate_last_ms) {
        const double inst = sent_bytes * 1000.0 / static_cast<double>(tnow - tiles_rate_last_ms);
        tiles_rate_actual = 0.8 * tiles_rate_actual + 0.2 * std::min(inst, 8e6);
    }
    tiles_rate_last_ms = tnow;
    stats_send_max_ms = std::max(stats_send_max_ms, took_ms);
    stats_frames++;
    stats_bytes += sent_bytes;
}

// The 3DS's statistics (LINK_CMD_VIDEOSTATS) without waiting: the request goes out in the
// background, and its answer is used the next time (10 s later). Waiting here held up the
// picture's thread for a round trip every 10 s.
bool Client::StatsReply(std::vector<uint8_t>& out) {
    bool have = false;
    if (stats_future.valid()) {
        if (stats_future.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            return false; // the last one is still on its way
        }
        out = stats_future.get();
        have = !out.empty();
    }
    stats_future = std::async(std::launch::async, [this] {
        uint16_t st = 0;
        std::vector<uint8_t> o;
        if (TryRequest(LINK_CMD_VIDEOSTATS, nullptr, 0, st, &o) == 1 && st == LINK_OK) {
            return o;
        }
        return std::vector<uint8_t>{};
    });
    return have;
}

// the input round trip the 3DS measured (LINK_VIDCAP_ECHO), from a VIDEOSTATS answer
void Client::LogRoundTrip(const std::vector<uint8_t>& out) {
    if (out.size() < 96) {
        return;
    }
    uint32_t r[3];
    std::memcpy(r, out.data() + 84, sizeof(r));
    if (r[0] == 0) {
        return;
    }
    Log(fmt::format("input: round trip 3DS -> PC -> 3DS {:.1f} ms on average, {:.1f} ms at most "
                    "({} measured) - one way about {:.1f} ms",
                    r[1] / 1000.0, r[2] / 1000.0, r[0], r[1] / 2000.0));
    if (out.size() >= 108) {
        uint32_t l[3];
        std::memcpy(l, out.data() + 96, sizeof(l));
        if (l[0] > 0) {
            Log(fmt::format("video: bottom picture on the 3DS {} ms on average ({} at most) after "
                            "Azahar had it ({} pictures)",
                            l[1], l[2], l[0]));
        }
    }
}

// Azahar's video settings for the log - again whenever they change (a game's own settings
// apply only once it runs)
void Client::LogAzaharSettings() {
    const auto& v = Settings::values;
    const auto api = Settings::GetWorkingGraphicsAPI();
    const std::string line = fmt::format(
        "azahar: settings - renderer {}, resolution {}x, skip presenting duplicate frames {}, "
        "VSync {}, async presentation {}, async shader compilation {}, disk shader cache {}, "
        "limit frames ahead of GPU {}, display refresh rate detection {}, speed limit {:.0f} %, "
        "CPU clock {} %, New 3DS {}",
        static_cast<int>(api) == static_cast<int>(Settings::GraphicsAPI::Vulkan)   ? "Vulkan"
        : static_cast<int>(api) == static_cast<int>(Settings::GraphicsAPI::OpenGL) ? "OpenGL"
                                                                                    : "other",
        v.resolution_factor.GetValue(), v.use_skip_duplicate_frames.GetValue(),
        v.use_vsync.GetValue(), v.async_presentation.GetValue(),
        v.async_shader_compilation.GetValue(), v.use_disk_shader_cache.GetValue(),
        v.use_limit_frames_ahead_of_gpu.GetValue(), v.use_display_refresh_rate_detection.GetValue(),
        v.frame_limit.GetValue(), v.cpu_clock_percentage.GetValue(), v.is_new_3ds.GetValue());
    if (line != last_settings_line) {
        last_settings_line = line;
        Log(line);
    }
}

// every 10 s a line in the log: how the bottom screen goes
void Client::VideoStats(int64_t now) {
    if (stats_since == 0) {
        stats_since = now;
        return;
    }
    const int64_t span = now - stats_since;
    if (span < 10000) {
        return;
    }
    LogAzaharSettings();
    {
        // how evenly Azahar itself runs (refreshes, the renderer, pictures to the window)
        const VideoCore::LinkPacing::Stats p = VideoCore::GetLinkPacing().Take();
        if (p.vblanks > 0) {
            Log(fmt::format(
                "azahar: {} refreshes in {:.1f} s (speed per second {:.1f}-{:.1f} %), game "
                "pictures top {} bottom {}; time between refreshes over 20/25/34 ms {}/{}/{} "
                "(longest {:.1f} ms), under 12 ms {}; a refresh on average: emulation {:.1f} ms "
                "({:.1f} at most), drawing {:.1f} ms ({:.1f} at most, over 8 ms {}), frame "
                "limiter waits {:.1f} ms; new shaders {} ({:.0f} ms), new pipelines {} ({:.0f} "
                "ms); service calls over 1 ms {} ({:.0f} ms{}), disk accesses over 0.5 ms {} "
                "({:.0f} ms); waiting for the GPU {:.0f} ms ({}), textures loaded {:.0f} ms ({}), "
                "read back from the GPU {:.0f} ms ({}), new surfaces {:.0f} ms ({})",
                p.vblanks, p.seconds, p.speed_min, p.speed_max, p.top_swaps, p.bottom_swaps,
                p.gaps_over_20, p.gaps_over_25, p.gaps_over_34, p.gap_max_ms, p.gaps_under_12,
                p.emu_avg_ms, p.emu_max_ms, p.swap_avg_ms, p.swap_max_ms, p.swaps_over_8,
                p.limiter_avg_ms, p.shaders, p.shader_ms, p.pipelines, p.pipeline_ms, p.slow_calls,
                p.slow_call_ms,
                p.slow_calls ? fmt::format(", longest {} {:.0f} ms", p.slowest_call,
                                           p.slowest_call_ms)
                             : std::string(),
                p.slow_files, p.slow_file_ms, p.work_ms[0], p.work_n[0], p.work_ms[1],
                p.work_n[1], p.work_ms[2], p.work_n[2], p.work_ms[3], p.work_n[3]));
            Log(fmt::format(
                "azahar: to the window {} pictures, copies left out {}; 1/2/3/4+ refreshes "
                "apart {}/{}/{}/{}, rhythm changes {}, off the refresh grid (over 4 ms) {}, "
                "longest gap {:.1f} ms",
                p.presents, p.copies_left_out, p.present_apart[0], p.present_apart[1],
                p.present_apart[2], p.present_apart[3], p.present_rhythm_changes,
                p.present_off_grid, p.present_gap_max_ms));
            if (p.shown > 0) {
                Log(fmt::format(
                    "azahar: really to the screen ({}) {} pictures; 1/2/3/4+ refreshes apart "
                    "{}/{}/{}/{}, rhythm changes {}, off the refresh grid (over 4 ms) {}, longest "
                    "gap {:.1f} ms",
                    p.present_mode, p.shown, p.shown_apart[0], p.shown_apart[1], p.shown_apart[2],
                    p.shown_apart[3], p.shown_rhythm_changes, p.shown_off_grid,
                    p.shown_gap_max_ms));
            }
        }
        for (const std::string& h : VideoCore::GetLinkPacing().TakeHitches()) {
            Log("azahar: long refresh " + h);
        }
        {
            // rare things that can make a single frame wrong (see LinkPacing::Event), with
            // their clock time - to match a flash seen in Azahar's window
            using P = VideoCore::LinkPacing;
            const auto n = VideoCore::GetLinkPacing().TakeEventCounts();
            const std::vector<std::string> ev = VideoCore::GetLinkPacing().TakeEvents();
            if (!ev.empty()) {
                Log(fmt::format(
                    "azahar: single frames - drawings left out (pipeline still compiling) {}, "
                    "screen filled with one colour by the game top {} bottom {}, no picture "
                    "for a screen {}, window swapchain made anew {}, black for 1-4 frames drawn "
                    "top {} bottom {}, game's 3D switched {}",
                    n[P::EvDrawSkipped], n[P::EvFillTop], n[P::EvFillBottom], n[P::EvNoDisplay],
                    n[P::EvSwapchain], n[P::EvDarkTop], n[P::EvDarkBottom], n[P::EvGame3D]));
                for (const std::string& e : ev) {
                    Log("azahar: at " + e);
                }
            }
        }
        {
            // a screen black for 1-4 frames in what Azahar drew (the picture for the 3DS is
            // drawn the same way as the window's): from the game/emulation, not the window
            auto& cap = VideoCore::GetLinkCapture();
            const u32 top = cap.dark_flashes[0].exchange(0);
            const u32 bottom = cap.dark_flashes[1].exchange(0);
            if (top || bottom) {
                Log(fmt::format("azahar: short black pictures (1-4 frames) drawn: top {}, "
                                "bottom {}",
                                top, bottom));
            }
        }
    }
    if (stats_frames > 0) {
        const double secs = span / 1000.0;
        const double loss = stats_received + stats_lost
                                ? 100.0 * stats_lost / (stats_received + stats_lost)
                                : 0.0;
        if (stats_ack_delay_n > 0) {
            Log(fmt::format("video: receipts after {:.0f} ms on average ({} at most, the WiFi's "
                            "own {} ms), data cut {} times for a queue",
                            static_cast<double>(stats_ack_delay_sum) / stats_ack_delay_n,
                            stats_ack_delay_max, std::min(ack_min_prev, ack_min_cur),
                            stats_queue_cuts));
        }
        stats_ack_delay_sum = stats_ack_delay_n = stats_ack_delay_max = 0;
        stats_queue_cuts = 0;
        Log(fmt::format("input: {} packets from the 3DS, longest gap {} ms, gaps over 100 ms {}",
                        input_count.exchange(0), input_gap_max.exchange(0),
                        input_gaps - input_gaps_logged));
        input_gaps_logged = input_gaps;
        Log(fmt::format("video: {} {:.1f} frames/s, {:.1f} KB per frame, {:.0f} KB/s, {:.1f} % lost{}",
                        h264_capable ? "H.264" : "tiles", stats_frames / secs,
                        stats_bytes / 1024.0 / stats_frames, stats_bytes / 1024.0 / secs, loss,
                        h264_capable ? fmt::format(", {} key frames (asked for by the 3DS {}, after receipts {}, still picture {}, new encoder {}, other {}), "
                                                   "lost data packets {} (in the first/middle/last third of their frame {}/{}/{}), lost parity packets {}, "
                                                   "target {} kbit/s for {} frames/s (lowered {} times, raised {} times), sent at {:.2f} MB/s; "
                                                   "receipts stood still {} times ({} ms together, {} pictures held back); "
                                                   "a frame: picture {:.1f} ms, encoding {:.1f} ms ({:.1f} at most), waiting for the sender {:.1f} ms; "
                                                   "Azahar pictures skipped {}{}; {}",
                                                   stats_keys, stats_keys_by[0], stats_keys_by[1], stats_keys_by[2], stats_keys_by[3], stats_keys_by[4],
                                                   stats_lost_data, stats_lost_pos[0], stats_lost_pos[1], stats_lost_pos[2], stats_lost_parity,
                                                   h264_bitrate / 1000, h264_fps, stats_rate_cuts, stats_rate_ups, h264_pace / 1e6,
                                                   stats_stalls, stats_stall_ms, stats_stall_held,
                                                   stats_frames ? stats_conv_ms / stats_frames : 0.0,
                                                   stats_frames ? stats_enc_ms / stats_frames : 0.0, stats_enc_max_ms,
                                                   stats_frames ? stats_wait_ms / stats_frames : 0.0, stats_skipped,
                                                   h264_half ? ", top screen at 30 a second" : "",
                                                   !nack_3ds ? std::string("lost packets not asked for again (older 3DS app)")
                                                             : fmt::format("lost packets asked for again {} times ({} packets), sent again {} "
                                                                           "(no longer kept {}, held back by the limit {}, not needed {}), confirmed after that {}, "
                                                                           "lost after all {}",
                                                                           stats_nacks.exchange(0), stats_nack_seqs.exchange(0),
                                                                           stats_resent.exchange(0), stats_resent_old.exchange(0),
                                                                           stats_resent_limited.exchange(0), stats_resent_unneeded.exchange(0), stats_resent_ok,
                                                                           stats_resent_lost))
                                     : fmt::format(", rate {:.0f} KB/s", budget_bytes / 1024)));
        if (!h264_capable) {
            std::vector<uint8_t> out;
            if (StatsReply(out) &&
                out.size() >= 80) {
                uint32_t v[21] = {};
                std::memcpy(v, out.data(), std::min(out.size(), sizeof(v)));
                LogRoundTrip(out);
                if (out.size() >= 116) {
                    uint32_t w[2];
                    std::memcpy(w, out.data() + 108, sizeof(w));
                    if (w[0] || w[1]) {
                        Log(fmt::format("video: 3DS dropped {} outdated tile packets, {} because "
                                        "it was behind",
                                        w[0], w[1]));
                    }
                }
                Log(fmt::format("video: 3DS shown {} (by the safety net {}), rebuilt packets {}, "
                                "shown late {}, uneven {}, waited {} ms on average, stood 1/2/3/4+ "
                                "refreshes {}/{}/{}/{}, 3DS loop too slow {}, made 1/2/3/4-6 "
                                "frames apart in Azahar {}/{}/{}/{}, Azahar pictures skipped {}, "
                                "sending took {:.1f} ms on average ({:.1f} at most, of it {:.1f} "
                                "making the tiles), steady rate {} pictures/s, tiles not yet exact "
                                "{}, frames Azahar could not read back {}",
                                v[18], v[19], v[20], v[10], v[11], v[12], v[14], v[15], v[16],
                                v[17], v[13], stats_src_gaps[0], stats_src_gaps[1],
                                stats_src_gaps[2], stats_src_gaps[3], stats_skipped,
                                stats_frames ? stats_send_ms / stats_frames : 0.0,
                                stats_send_max_ms,
                                stats_frames ? stats_encode_ms / stats_frames : 0.0,
                                60 / tile_div,
                                TilesNotExact(),
                                VideoCore::GetLinkCapture().skipped.exchange(0)));
            }
            if (stats_cmp_raw > 0 && tile_lz4) {
                Log(fmt::format("video: tiles packed with LZ4 to {:.0f} % of their size ({} KB "
                                "instead of {} KB)",
                                100.0 * stats_cmp_lz4 / stats_cmp_raw, stats_cmp_lz4 / 1024,
                                stats_cmp_raw / 1024));
            } else if (stats_cmp_raw > 0) {
                Log(fmt::format("video: tiles could be packed to LZ4 {:.0f} %, zstd-1 {:.0f} %, "
                                "zstd-9 {:.0f} % of their size (each packet on its own, {} KB)",
                                100.0 * stats_cmp_lz4 / stats_cmp_raw,
                                100.0 * stats_cmp_zstd1 / stats_cmp_raw,
                                100.0 * stats_cmp_zstd9 / stats_cmp_raw, stats_cmp_raw / 1024));
            }
        }
        if (h264_capable) {
            // what the 3DS saw (never waits for a busy connection)
            std::vector<uint8_t> out;
            if (StatsReply(out) &&
                out.size() >= 16) {
                uint32_t v[4];
                std::memcpy(v, out.data(), sizeof(v));
                std::string extra;
                if (out.size() >= 24) {
                    uint32_t w[2];
                    std::memcpy(w, out.data() + 16, sizeof(w));
                    extra = fmt::format(", decoder behind {}, socket buffer {} KB", w[0],
                                        w[1] / 1024);
                }
                if (out.size() >= 36) {
                    uint32_t f[3];
                    std::memcpy(f, out.data() + 24, sizeof(f));
                    extra += f[0] ? fmt::format(", freezes {} (together {} ms, longest {} ms)",
                                                f[0], f[1], f[2])
                                  : std::string(", no freezes");
                }
                if (out.size() >= 52) {
                    uint32_t g[4];
                    std::memcpy(g, out.data() + 36, sizeof(g));
                    extra += fmt::format(", shown despite a loss {}, shown late {}, uneven {}, "
                                         "waited {} ms on average",
                                         g[0], g[1], g[2], g[3]);
                }
                if (out.size() >= 56) {
                    uint32_t slow;
                    std::memcpy(&slow, out.data() + 52, sizeof(slow));
                    extra += fmt::format(", 3DS loop too slow {}", slow);
                }
                if (out.size() >= 72) {
                    uint32_t q[4];
                    std::memcpy(q, out.data() + 56, sizeof(q));
                    extra += fmt::format(", stood 1/2/3/4+ refreshes on the 3DS {}/{}/{}/{}", q[0],
                                         q[1], q[2], q[3]);
                }
                extra += fmt::format(", frames Azahar could not read back {}",
                                     VideoCore::GetLinkCapture().skipped.exchange(0));
                extra += fmt::format(", made 1/2/3/4-6 frames apart in Azahar {}/{}/{}/{}",
                                     stats_src_gaps[0], stats_src_gaps[1], stats_src_gaps[2],
                                     stats_src_gaps[3]);
                Log(fmt::format("video: 3DS shown {}, dropped (waiting for a key frame) {}, "
                                "rebuilt packets {}, decoder errors {}{}",
                                v[0], v[1], v[2], v[3], extra));
                LogRoundTrip(out);
                // pictures went out, but the 3DS showed none (e.g. an app that does not
                // fit): twice in a row, and the picture comes as tiles again
                if (v[0] == 0 && stats_frames >= 5) {
                    if (++h264_silent >= 2) {
                        Log("video: the 3DS shows no H.264 picture - tiles instead");
                        h264_failed = true;
                        h264_capable = false;
                        video_resync = true;
                    }
                } else {
                    h264_silent = 0;
                }
            }
        }
    }
    stats_since = now;
    std::fill(std::begin(stats_src_gaps), std::end(stats_src_gaps), 0u);
    stats_send_ms = stats_send_max_ms = stats_encode_ms = 0;
    stats_conv_ms = stats_enc_ms = stats_wait_ms = stats_enc_max_ms = 0;
    stats_cmp_raw = stats_cmp_lz4 = stats_cmp_zstd1 = stats_cmp_zstd9 = 0;
    stats_skipped = 0;
    stats_frames = stats_bytes = stats_keys = stats_key_asks = stats_received = stats_lost = 0;
    std::fill(std::begin(stats_keys_by), std::end(stats_keys_by), 0);
    std::fill(std::begin(stats_lost_pos), std::end(stats_lost_pos), 0);
    stats_lost_data = stats_lost_parity = 0;
    stats_resent_ok = stats_resent_lost = 0;
    stats_rate_cuts = stats_rate_ups = 0;
    if (stats_probes) {
        Log(fmt::format("video: {} packets sent again to look whether the WiFi is back",
                        stats_probes));
    }
    stats_probes = 0;
    stats_stalls = stats_stall_ms = stats_stall_held = 0;
}

namespace {
// the picture turned for the 3DS framebuffer (coded column c, row r = screen x r,
// y 239 - c) as I420. `m` turns R, G, B (0..255) into Y, U, V: row i = coefficients for
// R, G, B and the constant (BT.601 TV range, see color_matrix)
// With the top screen (`src` 400 x 480: top above, bottom below 40 pixels in; stereo 800
// wide with the right eye in the right half; without the bottom screen 240 high) the coded
// picture is 240 wide: the top framebuffer (400 rows; the right eye's 400 after it), then
// the bottom one (320 rows) - see CodedHeight.
struct YuvLut {
    const uint8_t* y;  // Y per RGB565 value
    const int32_t* u;  // the U and V sums before the constant (fixed point, 16 bits)
    const int32_t* v;
    int32_t k13, k23;  // the constants of U and V (+0.5 for rounding)
};

// the tables for ToRotatedI420: `m` as there (BT.601 TV range, see color_matrix)
void BuildYuvLut(const float (&m)[3][4], std::vector<uint8_t>& ly, std::vector<int32_t>& lu,
                 std::vector<int32_t>& lv, int32_t& k13, int32_t& k23) {
    // fixed point (16 bits after the point), +0.5 for rounding
    int k[3][4];
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
            k[i][j] = static_cast<int>(m[i][j] * 65536.0f + (m[i][j] < 0 ? -0.5f : 0.5f));
        }
        k[i][3] = static_cast<int>(m[i][3] * 65536.0f) + 32768;
    }
    ly.resize(65536);
    lu.resize(65536);
    lv.resize(65536);
    for (int p = 0; p < 65536; p++) {
        const int R = ((p >> 11) & 31) * 255 / 31;
        const int G = ((p >> 5) & 63) * 255 / 63;
        const int B = (p & 31) * 255 / 31;
        const int y = (k[0][0] * R + k[0][1] * G + k[0][2] * B + k[0][3]) >> 16;
        ly[p] = static_cast<uint8_t>(y < 0 ? 0 : y > 255 ? 255 : y);
        lu[p] = k[1][0] * R + k[1][1] * G + k[1][2] * B;
        lv[p] = k[2][0] * R + k[2][1] * G + k[2][2] * B;
    }
    k13 = k[1][3];
    k23 = k[2][3];
}

// With the top screen (`src` 400 x 480: top above, bottom below 40 pixels in; stereo 800
// wide with the right eye in the right half; without the bottom screen 240 high) the coded
// picture is 240 wide: the top framebuffer (400 rows; the right eye's 400 after it), then
// the bottom one (320 rows) - see CodedHeight. U and V: the average of each 2x2 block.
void ToRotatedI420(const std::vector<uint16_t>& src, uint32_t mode, std::vector<uint8_t>& yuv,
                   const YuvLut& t) {
    const bool tall = (mode & CaptureMode::ModeTop) != 0;
    const int sw = tall ? static_cast<int>(CaptureMode::WidthOf(mode)) : kWidth;
    const int top_rows = !tall ? 0 : (mode & CaptureMode::ModeStereo) ? 800 : 400;
    const int W = LINK_H264_WIDTH, H = CodedHeight(mode);
    yuv.resize(W * H * 3 / 2);
    uint8_t* Y = yuv.data();
    uint8_t* U = Y + W * H;
    uint8_t* V = U + (W / 2) * (H / 2);
    const auto clamp8 = [](int v) {
        return static_cast<uint8_t>(v < 0 ? 0 : v > 255 ? 255 : v);
    };
    // coded row r, column c = screen x r, y 239 - c: a column of the source, upwards. The
    // right eye's rows (400-799) come from the right half (x = r there too)
    const auto column = [&](int r) {
        return !tall || r < top_rows ? src.data() + 239 * sw + r
                                     : src.data() + (240 + 239) * sw + 40 + (r - top_rows);
    };
    for (int r = 0; r < H; r += 2) {
        const uint16_t* a = column(r);
        const uint16_t* b = column(r + 1);
        uint8_t* y0 = Y + r * W;
        uint8_t* y1 = y0 + W;
        uint8_t* u = U + (r / 2) * (W / 2);
        uint8_t* v = V + (r / 2) * (W / 2);
        for (int c = 0; c < W; c += 2) {
            const uint16_t p00 = *a, p10 = *b;
            a -= sw;
            b -= sw;
            const uint16_t p01 = *a, p11 = *b;
            a -= sw;
            b -= sw;
            y0[c] = t.y[p00];
            y0[c + 1] = t.y[p01];
            y1[c] = t.y[p10];
            y1[c + 1] = t.y[p11];
            // the sum of the four (/4 before the constant, as before)
            u[c / 2] = clamp8(((t.u[p00] + t.u[p01] + t.u[p10] + t.u[p11]) / 4 + t.k13) >> 16);
            v[c / 2] = clamp8(((t.v[p00] + t.v[p01] + t.v[p10] + t.v[p11]) / 4 + t.k23) >> 16);
        }
    }
}

// solves a 4x4 system (Gauss-Jordan); false if (nearly) singular
bool Solve4(double a[4][5]) {
    for (int c = 0; c < 4; c++) {
        int piv = c;
        for (int r = c + 1; r < 4; r++) {
            if (std::abs(a[r][c]) > std::abs(a[piv][c])) {
                piv = r;
            }
        }
        if (std::abs(a[piv][c]) < 1e-9) {
            return false;
        }
        for (int j = 0; j < 5; j++) {
            std::swap(a[c][j], a[piv][j]);
        }
        for (int r = 0; r < 4; r++) {
            if (r == c) {
                continue;
            }
            const double f = a[r][c] / a[c][c];
            for (int j = c; j < 5; j++) {
                a[r][j] -= f * a[c][j];
            }
        }
    }
    for (int r = 0; r < 4; r++) {
        a[r][4] /= a[r][r];
    }
    return true;
}
} // namespace

// New 3DS: the bottom screen as H.264. Unchanged pictures are not sent; a lost
// packet makes the next frame a key frame (the 3DS shows nothing broken meanwhile).
void Client::SendH264(const std::vector<uint16_t>& frame, uint32_t mode) {
    // spread out a bit (the 3DS WiFi does not like bursts), but quick enough that a frame
    // with its parity is there soon: 3 MB/s (a 25 KB frame of Mario Kart 7 with its parity
    // took ~19 ms at 2 MB/s); back to 2 MB/s while many packets get lost (h264_pace)
    const double kPaceBytesPerSec = h264_pace;
    const bool tall = (mode & CaptureMode::ModeTop) != 0;
    if (frame.size() != static_cast<size_t>(CaptureMode::WidthOf(mode) * CaptureMode::HeightOf(mode))) {
        return;
    }
    // At most 60 pictures a second: the 3DS shows no more. Fast forward of a 60 fps game would
    // make up to 120 a second (in melonDS-Link 90 a second choked the WiFi, 12.12.: 16 % lost,
    // key frames, the picture 0.5 s behind). The newest picture goes later instead (dirty).
    {
        // By a schedule, and only counting pictures that really went out: "14 ms since the last
        // one" threw away every picture that came a little early.
        const int64_t t = NowMs();
        if (!h264_force_key && t + 10 < h264_free_at && h264_free_at - t < 100) {
            return; // (stays dirty)
        }
    }
    // with the top screen: sharper / balanced / smoother (how coarse, effort; the rate: see
    // H264RateMax)
    static constexpr int kTopQp[3] = {30, 34, 40};
    // (only the bottom screen: as ever, unless "Smoother": coarser, less data)
    const int quality = std::clamp(top_quality.load(), 0, 2);
    const int profile = tall ? quality : quality == 2 ? 2 : -1;
    if (h264.IsOpen() && (mode != h264_mode || profile != h264_profile)) {
        // the top screen came or went (3D, the bottom screen), or its setting changed: a new
        // encoder (key frame)
        h264.Close();
        video_resync = true;
    }
    if (video_resync.exchange(false) || !h264.IsOpen()) {
        h264_mode = mode;
        h264_profile = profile;
        h264_bitrate = std::clamp(h264_bitrate, kH264MinRate, H264RateMax(mode, profile, h264_fps));
        // (opened for 60 a second as ever - the SPS stays the same -, then set to the frames
        // a second it really gets, see below)
        const bool was_open = h264.IsOpen();
        if (!h264.IsOpen() &&
            !(tall ? h264.Open(LINK_H264_WIDTH, CodedHeight(mode), 60, h264_bitrate, kTopQp[profile],
                               profile == 0)
                   : h264.Open(LINK_H264_WIDTH, LINK_H264_HEIGHT, 60, h264_bitrate,
                               profile == 2 ? 32 : 26))) {
            Log("video: the H.264 encoder did not start - tiles instead");
            h264_failed = true;
            h264_capable = false;
            video_resync = true;
            return;
        }
        if (!was_open) {
            // the new encoder counts 60 a second: set below at once to h264_fps, which stays -
            // h264_bitrate is meant for it (back to 60 here, the fps change below would halve
            // the rate of a 30 fps game with every new encoder: 3D, top screen, its setting)
            h264_fps_ms = 0;
        } else {
            // the encoder stays (a new connection, H.264 switched on again ...): it gets the
            // rate as set above (the start rate, or the clamp)
            h264.SetBitrate(h264_bitrate);
        }
        in_flight.clear();
        nack_wait.clear();
        h264_unrepaired_ms = 0; // (the new encoder starts with a key frame anyway)
        ack_progress_ms = 0;
        h264_stalled = false;
        rate_window_ms = 0;
        {
            std::scoped_lock lock{video_mutex};
            ack_valid = ack_new = false;
        }
        if (video_seq == 0) {
            video_seq = static_cast<uint32_t>(NowMs() * 4);
        }
        h264_dirty = true; // the picture goes anew with the new encoder
        h264_force_key = true;
        h264_key_why |= kKeyEncoder;
        h264_second_key = true; // the 3DS decoder needs two (see below)
        stat_received = stat_lost = 0;
    }

    const int64_t rate_now = NowMs();
    // a queue in the WiFi: lower at once
    if (queue_squeeze.exchange(false)) {
        h264_bitrate = std::max(kH264MinRate, static_cast<int>(h264_bitrate * 0.7));
        h264.SetBitrate(h264_bitrate);
        h264_pace = 2.0e6;
        rate_cut_ms = rate_now;
        stats_rate_cuts++;
    }
    // The data rate follows the WiFi, judged about once a second: down by 15 % (25 % when it
    // is bad) only when more than 3 % of the packets got lost (packets the 3DS asked for again
    // count as lost here), or when the receipts came more than 40 ms later than usual in two
    // judgements in a row (a queue that stays in front of the 3DS); a dropout (the receipts
    // stand still, below) lowers it at once. Up by 5 % only after 4 s without that, with few
    // losses, and only while the pictures use the rate (a still picture proves nothing).
    // Calm on purpose: a lost packet now costs a round trip (asked for again), not a key
    // frame, and the log showed it lowered 1-3 times every 10 s for receipts 20 ms late
    // with nothing lost - each time a blurrier picture for nothing.
    if (rate_window_ms == 0) {
        rate_window_ms = rate_now;
        rate_rise_n = 0;
        rate_delay_sum = rate_delay_n = 0;
        rate_data_bytes = 0;
        stat_received = stat_lost = 0;
    }
    const uint32_t judged = stat_received + stat_lost;
    if ((rate_now - rate_window_ms >= 1000 && judged >= 30) || rate_now - rate_window_ms >= 3000) {
        const double loss = judged ? static_cast<double>(stat_lost) / judged : 0.0;
        const bool have_delay = rate_delay_n >= 10;
        const double delay = have_delay ? static_cast<double>(rate_delay_sum) / rate_delay_n : 0.0;
        const double rise = have_delay && rate_delay_base > 0 ? delay - rate_delay_base : 0.0;
        const double used = static_cast<double>(rate_data_bytes) * 8.0 * 1000.0 /
                            static_cast<double>(rate_now - rate_window_ms);
        int rate = h264_bitrate;
        rate_rise_n = rise > 40.0 ? rate_rise_n + 1 : 0;
        const bool lossy = judged >= 30 && loss > 0.03;
        const bool queued = rate_rise_n >= 2;
        if (lossy || queued) {
            if (rate_now - rate_cut_ms >= 900) {
                rate = static_cast<int>(rate * (loss > 0.08 || (queued && rise > 80.0) ? 0.75 : 0.85));
                rate_cut_ms = rate_now;
                rate_rise_n = 0; // (lowered: the queue gets two judgements again to drain)
                stats_rate_cuts++;
            }
        } else if (judged >= 30 && loss < 0.015 && rise < 8.0 && rate_now - rate_cut_ms >= 4000 &&
                   used >= 0.6 * h264_bitrate) {
            rate += std::max(50'000, rate / 20);
            stats_rate_ups++;
        }
        rate = std::clamp(rate, kH264MinRate, H264RateMax(h264_mode, h264_profile, h264_fps));
        if (rate != h264_bitrate) {
            h264_bitrate = rate;
            h264.SetBitrate(rate);
        }
        // sending speed: slower while many get lost, back up slowly
        if (loss > 0.08) {
            h264_pace = 2.0e6;
        } else if (loss < 0.03) {
            h264_pace = std::min(3.0e6, h264_pace + 0.25e6);
        }
        // the receipts' usual delay (the 3DS confirms with its input packets): a shorter one
        // is taken at once, a longer one only slowly (a queue must not become the usual)
        if (have_delay) {
            rate_delay_base = rate_delay_base == 0 || delay < rate_delay_base
                                  ? delay
                                  : 0.95 * rate_delay_base + 0.05 * delay;
        }
        rate_window_ms = rate_now;
        rate_delay_sum = rate_delay_n = 0;
        rate_data_bytes = 0;
        stat_received = stat_lost = 0;
    }

    // the top screen at 60 or 30 pictures a second: every 2 s by what got lost. Too much -
    // 30 (a 30 fps game loses nothing by it); after a while without losses 60 again. Falling
    // back soon after that makes it wait longer the next time.
    if (tall) {
        const int64_t now = NowMs();
        if (half_window_ms == 0) {
            half_window_ms = now;
        }
        if (now - half_window_ms >= 2000) {
            const uint32_t n = half_received + half_lost;
            const double loss = n ? static_cast<double>(half_lost) / n : 0.0;
            const bool bad = n >= 100 && (loss > 0.06 || half_key_asks >= 3);
            const bool good = n < 100 || (loss < 0.02 && half_key_asks == 0);
            if (!h264_half && bad) {
                h264_half = true;
                half_since_ms = now;
                half_good_windows = 0;
                if (full_since_ms != 0 && now - full_since_ms < 20'000) {
                    half_hold_ms = std::min<int64_t>(half_hold_ms * 2, 120'000);
                }
                Log(fmt::format("video: top screen at 30 pictures a second ({:.1f} % lost, "
                                "{} key frames asked for)",
                                loss * 100.0, half_key_asks));
            } else if (h264_half) {
                half_good_windows = good ? half_good_windows + 1 : 0;
                if (half_good_windows >= 3 && now - half_since_ms >= half_hold_ms) {
                    h264_half = false;
                    full_since_ms = now;
                    Log("video: top screen at 60 pictures a second again");
                }
            } else if (full_since_ms != 0 && now - full_since_ms > 60'000) {
                half_hold_ms = 10'000; // 60 held a minute: quick again
            }
            half_received = half_lost = 0;
            half_key_asks = 0;
            half_window_ms = now;
        }
    } else if (h264_half) {
        h264_half = false;
        Log("video: top screen at 60 pictures a second again");
    }

    // The frames a second the encoder gets: its rate control gives each frame bitrate / fps,
    // so a 30 fps game with the encoder at 60 got only half the rate (and a change of fps
    // without it would double or halve the bytes per frame). By how far apart the pictures
    // change in Azahar, at most 30 while the top screen goes at 30; changed at most once a
    // second
    {
        // (between the bands it stays as it is)
        const double g = h264_content_gap;
        int want = h264_fps;
        if (g < 1.4) {
            want = 60;
        } else if (g > 1.6 && g < 2.4) {
            want = 30;
        } else if (g > 2.6) {
            want = 20;
        }
        if (h264_half) {
            want = std::min(want, 30);
        }
        if (want != h264_fps && (h264_fps_ms == 0 || rate_now - h264_fps_ms >= 1000)) {
            // the data rate goes along: the same bits per frame as before the change
            const int rate = std::clamp(static_cast<int>(static_cast<int64_t>(h264_bitrate) * want / h264_fps),
                                        kH264MinRate, H264RateMax(h264_mode, h264_profile, want));
            h264_fps = want;
            h264.SetFrameRate(want);
            if (rate != h264_bitrate) {
                h264_bitrate = rate;
                h264.SetBitrate(rate);
            }
            h264_fps_ms = rate_now;
        } else if (h264_fps_ms == 0) {
            h264.SetFrameRate(h264_fps);
            h264_fps_ms = rate_now;
        }
    }

    // A dropout: for 50 ms the receipts went no further, and at least 3 packets sent 80 ms
    // ago or earlier lie beyond the newest one confirmed (the 3DS confirms within ~30 ms as a
    // rule; one or two lost at the end of the last frame are no dropout). Meanwhile no new
    // frame - it would only queue up in front of the 3DS behind the ones that wait, and
    // arrive late. Skipped before the encoder, so its frames still follow one another; once
    // the receipts go on, the newest picture goes (it stays h264_dirty). Packets with no
    // receipt for 400 ms count as lost (ProcessAcks), so a frame goes at least that often.
    // Only once receipts came for this encoder at all.
    size_t waiting = 0;
    if (ack_progress_ms != 0 && rate_now - ack_progress_ms >= 50) {
        for (const SentPacket& p : in_flight) {
            if (p.sent_ms > rate_now - 80) {
                break;
            }
            if (static_cast<int32_t>(p.seq - ack_progress_seq) > 0) {
                waiting++;
            }
        }
    }
    if (waiting >= 3) {
        if (!h264_stalled) {
            h264_stalled = true;
            h264_stall_since = rate_now;
            stats_stalls++;
            // less data from now on (at most once in 0.9 s, as above)
            if (rate_now - rate_cut_ms >= 900) {
                h264_bitrate = std::max(kH264MinRate, static_cast<int>(h264_bitrate * 0.8));
                h264.SetBitrate(h264_bitrate);
                rate_cut_ms = rate_now;
                stats_rate_cuts++;
            }
        }
        if (h264_dirty || h264_force_key) {
            stats_stall_held++;
        }
        ProbeStall(rate_now);
        return; // (a key frame asked for stays due: h264_force_key is left as it is)
    }
    if (h264_stalled) {
        h264_stalled = false;
        stats_stall_ms += static_cast<uint64_t>(rate_now - h264_stall_since);
    }

    bool force = h264_force_key.exchange(false);
    const int64_t now_ms = NowMs();
    // the emulated time of the picture (the 3DS refreshes 59.83 times a second): even
    // when Azahar finishes or reads back a frame a bit earlier or later
    const int64_t frame_ms = static_cast<int64_t>(static_cast<double>(h264_emu_frame) *
                                                  (4481136.0 / 268111856.0) * 1000.0);
    if (!force && !h264_dirty) {
        // nothing new on the screen. Once it stood still for a quarter second, one key frame:
        // whatever got lost on the way, the 3DS then shows exactly this picture
        // (only if something got lost since the last key frame - else the 3DS has it)
        if (h264_settled || !h264_loss_since_key || now_ms - h264_changed_ms < 250) {
            return;
        }
        force = true;
        h264_key_why |= kKeyStill;
    }
    // 30 a second: a new picture only every second frame of Azahar (the one in between
    // is skipped; if nothing follows it, it goes out with the next frame)
    // (nothing follows for long when Azahar is paused: then it goes now)
    if (!force && h264_half && h264_emu_frame >= h264_sent_emu &&
        h264_emu_frame < h264_sent_emu + 2 && NowMs() - h264_changed_ms < 100) {
        return;
    }
    h264_sent_emu = h264_emu_frame;
    h264_free_at = std::max<int64_t>(h264_free_at, NowMs()) + 16;
    if (h264_dirty) {
        h264_changed_ms = now_ms;
        h264_settled = false;
    }
    if (force) {
        h264_settled = true;
    }
    if (yuv_lut_y.empty() || std::memcmp(yuv_lut_matrix, color_matrix, sizeof(yuv_lut_matrix)) != 0) {
        std::memcpy(yuv_lut_matrix, color_matrix, sizeof(yuv_lut_matrix));
        BuildYuvLut(color_matrix, yuv_lut_y, yuv_lut_u, yuv_lut_v, yuv_lut_k13, yuv_lut_k23);
    }
    const auto c0 = std::chrono::steady_clock::now();
    ToRotatedI420(frame, mode, h264_yuv,
                  YuvLut{yuv_lut_y.data(), yuv_lut_u.data(), yuv_lut_v.data(), yuv_lut_k13,
                         yuv_lut_k23});
    const auto c1 = std::chrono::steady_clock::now();
    bool key = false;
    const bool encoded = h264.Encode(h264_yuv.data(), force, NowMs(), h264_out, key);
    const auto c2 = std::chrono::steady_clock::now();
    stats_conv_ms += std::chrono::duration<double, std::milli>(c1 - c0).count();
    const double enc_ms = std::chrono::duration<double, std::milli>(c2 - c1).count();
    stats_enc_ms += enc_ms;
    stats_enc_max_ms = std::max(stats_enc_max_ms, enc_ms);
    if (!encoded || h264_out.empty()) {
        // not sent (the rate control skipped it, or an error): h264_dirty stays, so the
        // picture goes again with the next frame of Azahar even if nothing moves then - else
        // the 3DS kept showing the older picture until the next change
        if (force) {
            h264_force_key = true; // try again with the next picture
        }
        return;
    }
    h264_dirty = false;
    rate_data_bytes += h264_out.size();

    sockaddr_in to;
    std::memcpy(&to, video_addr, sizeof(to));
    const uint32_t frame_id = ++video_frame_id;
    const size_t parts = (h264_out.size() + LINK_H264_PART - 1) / LINK_H264_PART;
    if (parts > 160) {
        h264_force_key = true; // too big for the 3DS buffer: should never happen
        return;
    }
    size_t sent_bytes = 0;
    std::vector<std::vector<uint8_t>> job;
    job.reserve(parts + 16);
    // repair packets: the XOR of every 1st/2nd data packet (see LinkProto.h)
    // Reed-Solomon parity: any `groups` lost packets of the frame can be rebuilt on the
    // 3DS. About half extra (small frames: as many as data packets): the losses come in
    // bursts, and the WiFi has room (the log showed ~1 % lost at 440 KB/s)
    // Key frames (big, and the 3DS stands still until one arrives whole) get up to 15
    // While a save goes over the WiFi as well (the log showed most losses then), as many
    // as there are data packets (up to 15)
    // (and for 20 s after a frame the 3DS could not repair: as many as data packets too)
    const bool busy = NowMs() - busy_ms < 1000 || NowMs() < h264_boost_until;
    const size_t max_groups = key || busy ? LINK_H264_MAX_PARITY : 12;
    const size_t groups = !h264_rs ? 0
                          : parts <= 2 || busy
                              ? std::min<size_t>(max_groups, std::max<size_t>(2, parts))
                              : std::min<size_t>(max_groups, std::max<size_t>(2, (parts + 1) / 2));
    // when the picture was made: the 3DS shows them as evenly paced as they were made
    uint32_t made_ms = static_cast<uint32_t>(frame_ms) & 0x7FFFFFFFu;
    if (made_ms == 0) {
        made_ms = 1;
    }
    h264_last_made = made_ms;
    const size_t last_len = h264_out.size() - (parts - 1) * LINK_H264_PART;
    std::vector<uint8_t> parity(groups * LINK_H264_PART, 0);
    for (size_t j = 0; j < groups; j++) {
        uint8_t* par = &parity[j * LINK_H264_PART];
        for (size_t i = 0; i < parts; i++) {
            const uint8_t c = linkCauchy(static_cast<int>(j), static_cast<int>(i),
                                         static_cast<int>(groups));
            uint8_t tab[256];
            for (int x = 0; x < 256; x++) {
                tab[x] = linkGfMul(c, static_cast<uint8_t>(x));
            }
            const size_t off = i * LINK_H264_PART;
            const size_t len = std::min<size_t>(LINK_H264_PART, h264_out.size() - off);
            for (size_t k = 0; k < len; k++) {
                par[k] ^= tab[h264_out[off + k]];
            }
        }
    }
    for (size_t i = 0; i < parts + groups; i++) {
        const bool is_parity = i >= parts;
        const size_t off = i * LINK_H264_PART;
        const size_t len =
            is_parity ? LINK_H264_PART : std::min<size_t>(LINK_H264_PART, h264_out.size() - off);
        LinkFramePacket hdr = {};
        hdr.magic = LINK_H264_MAGIC;
        hdr.frameId = frame_id;
        hdr.seq = video_seq++;
        hdr.baseSeq = is_parity ? static_cast<uint32_t>(LINK_H264_PARITY | (parts << 8) |
                                                         (groups << 4) | (i - parts))
                                : made_ms;
        hdr.entryCount = static_cast<uint16_t>(is_parity ? last_len : len);
        hdr.flags = static_cast<uint16_t>((i << LINK_FRAME_INDEX_SHIFT) |
                                          (i + 1 == parts ? LINK_FRAME_LAST : 0) |
                                          (key ? LINK_FRAME_KEY : 0) | (tall ? LINK_FRAME_TOP : 0) |
                                          ((mode & CaptureMode::ModeStereo) ? LINK_FRAME_STEREO : 0) |
                                          ((mode & CaptureMode::ModeNoBottom) ? LINK_FRAME_NOBOTTOM : 0));
        std::vector<uint8_t>& pk = job.emplace_back(sizeof(hdr) + len);
        std::memcpy(pk.data(), &hdr, sizeof(hdr));
        std::memcpy(pk.data() + sizeof(hdr),
                    is_parity ? &parity[(i - parts) * LINK_H264_PART] : &h264_out[off], len);
    }
    // hand the frame to the sender thread (waits only while another frame still waits there)
    if (!h264_send_thread.joinable()) {
        h264_send_thread = std::thread([this] { H264SendLoop(); });
    }
    const auto w0 = std::chrono::steady_clock::now();
    int64_t start_us;
    {
        std::unique_lock lock{h264_send_mutex};
        h264_send_cv.wait(lock, [this] { return !h264_send_has_job || stop_requested; });
        if (stop_requested) {
            return;
        }
        const int64_t now_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count();
        // when it will go out: after the frame being sent now
        start_us = std::max(now_us, h264_send_end_us);
        size_t total = 0;
        for (const auto& pk : job) {
            total += pk.size();
        }
        h264_send_end_us = start_us + static_cast<int64_t>(total * 1e6 / kPaceBytesPerSec);
        std::memcpy(h264_send_to, &to, sizeof(to));
        h264_send_pace = kPaceBytesPerSec;
        for (size_t i = 0; i < job.size(); i++) {
            sent_bytes += job[i].size();
            // its receipt is judged from when it actually goes out
            SentPacket sp;
            sp.seq = video_seq - static_cast<uint32_t>(job.size() - i);
            sp.sent_ms = (start_us + static_cast<int64_t>(sent_bytes * 1e6 / kPaceBytesPerSec)) /
                         1000;
            sp.h264 = true;
            sp.parity = i >= parts;
            sp.frame_end = video_seq - 1;
            if (!sp.parity) {
                sp.index = static_cast<uint16_t>(i);
                sp.parts = static_cast<uint16_t>(parts);
            }
            in_flight.push_back(std::move(sp));
        }
        if (key) {
            h264_key_seq = video_seq - static_cast<uint32_t>(job.size()); // its first packet
        }
        h264_send_job = std::move(job);
        h264_send_has_job = true;
    }
    h264_send_cv.notify_all();
    stats_wait_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - w0).count();
    stats_frames++;
    stats_bytes += sent_bytes;
    if (key) {
        stats_keys++;
        const uint32_t why = h264_key_why.exchange(0);
        stats_keys_by[(why & kKeyAsked)      ? 0
                      : (why & kKeyReceipts) ? 1
                      : (why & kKeyStill)    ? 2
                      : (why & kKeyEncoder)  ? 3
                                             : 4]++;
        h264_key_ms = NowMs();
        h264_loss_since_key = false;
        h264_unrepaired_ms = 0; // (losses before this key frame no longer count)
        // the hardware decoder of the 3DS shows everything grey (and later frames broken)
        // if its first key frame is all it got: right after the first one, a second
        // (Moonlight-N3DS does the same). After a change of the picture's size the 3DS
        // starts its decoder anew and does not show the first picture (main.c, mvdResize)
        if (h264_second_key) {
            h264_second_key = false;
            h264_force_key = true;
            h264_key_why |= kKeyEncoder;
        }
    }
}

// The hardware decoder of the 3DS turns Y, U, V into R, G, B its own way (the colours
// came out paler than in tiles mode). Compare the picture it shows with the one sent: a fit
// over plain areas gives its conversion, and the encoder uses the inverse from then on.
void Client::CalibrateColors() {
    constexpr int W = LINK_H264_WIDTH, H = LINK_H264_HEIGHT;
    calib_last_ms = NowMs();
    uint16_t st = 0;
    std::vector<uint8_t> out;
    const int res = TryRequest(LINK_CMD_VIDEOPROBE, nullptr, 0, st, &out);
    if (res != 1) {
        return; // the connection is busy: later
    }
    calib_tries++;
    if (st == LINK_ERR_BADCMD) {
        calib_state = 2; // an older 3DS app
        return;
    }
    if (st != LINK_OK || out.size() < 4 + static_cast<size_t>(W * H * 2) ||
        last_frame.size() != static_cast<size_t>(kWidth * kHeight) ||
        h264_yuv.size() < static_cast<size_t>(W * H * 3 / 2)) {
        return;
    }
    uint32_t ts;
    std::memcpy(&ts, out.data(), 4);
    if (ts != h264_last_made) {
        Log("video: colours - the 3DS still shows an older picture, later");
        return;
    }
    std::vector<uint16_t> dec(W * H);
    std::memcpy(dec.data(), out.data() + 4, dec.size() * 2);
    {
        // for looking at it later: "LCP1", the picture sent (320x240 RGB565, rows top to
        // bottom), the I420 made of it (240x320), the picture the 3DS shows (240x320
        // RGB565), the colour matrix used
        const std::string path = LinkDir("Debug") + "colour-probe.bin";
        std::string blob = "LCP1";
        blob.append(reinterpret_cast<const char*>(last_frame.data()), last_frame.size() * 2);
        blob.append(reinterpret_cast<const char*>(h264_yuv.data()), W * H * 3 / 2);
        blob.append(reinterpret_cast<const char*>(dec.data()), dec.size() * 2);
        blob.append(reinterpret_cast<const char*>(color_matrix), sizeof(color_matrix));
        FileUtil::WriteStringToFile(false, path, blob); // binary
    }
    const uint8_t* Yp = h264_yuv.data();
    const uint8_t* Up = Yp + W * H;
    const uint8_t* Vp = Up + (W / 2) * (H / 2);
    const auto src = [&](int r, int c) { return last_frame[(239 - c) * kWidth + r]; };
    const auto expand = [](uint16_t p, int ch) {
        return ch == 0 ? ((p >> 11) & 31) * 255 / 31
                       : ch == 1 ? ((p >> 5) & 63) * 255 / 63 : (p & 31) * 255 / 31;
    };

    double xtx[4][4] = {}, xty[3][4] = {}, yty[3] = {};
    double su = 0, suu = 0, sv = 0, svv = 0, err[3] = {};
    long n = 0;
    for (int r = 2; r + 3 < H; r += 2) {
        for (int c = 2; c + 3 < W; c += 2) {
            // where the colour (U, V) hardly changes around this 2x2 block (brightness may):
            // the decoder's smoothing of the half-resolution colour does not matter there
            const int bi = (r / 2) * (W / 2) + c / 2;
            bool flat = true;
            for (const int nb : {bi - 1, bi + 1, bi - W / 2, bi + W / 2}) {
                if (std::abs(Up[nb] - Up[bi]) > 2 || std::abs(Vp[nb] - Vp[bi]) > 2) {
                    flat = false;
                }
            }
            if (!flat) {
                continue;
            }
            const double u = Up[(r / 2) * (W / 2) + c / 2], v = Vp[(r / 2) * (W / 2) + c / 2];
            for (int dy = 0; dy < 2; dy++) {
                for (int dx = 0; dx < 2; dx++) {
                    const uint16_t d = dec[(r + dy) * W + c + dx];
                    const int rgb[3] = {expand(d, 0), expand(d, 1), expand(d, 2)};
                    if (rgb[0] == 0 || rgb[0] == 255 || rgb[1] == 0 || rgb[1] == 255 ||
                        rgb[2] == 0 || rgb[2] == 255) {
                        continue; // clipped: says nothing about the conversion
                    }
                    const double x[4] = {static_cast<double>(Yp[(r + dy) * W + c + dx]), u, v, 1.0};
                    for (int i = 0; i < 4; i++) {
                        for (int j = 0; j < 4; j++) {
                            xtx[i][j] += x[i] * x[j];
                        }
                    }
                    for (int ch = 0; ch < 3; ch++) {
                        for (int i = 0; i < 4; i++) {
                            xty[ch][i] += x[i] * rgb[ch];
                        }
                        yty[ch] += static_cast<double>(rgb[ch]) * rgb[ch];
                        err[ch] += std::abs(rgb[ch] - expand(src(r + dy, c + dx), ch));
                    }
                    su += u;
                    suu += u * u;
                    sv += v;
                    svv += v * v;
                    n++;
                }
            }
        }
    }
    if (n < 2000) {
        Log(fmt::format("video: colours - too few areas of even colour on the screen ({}), later", n));
        return;
    }
    Log(fmt::format("video: colours - average difference shown vs sent: R {:.1f}, G {:.1f}, "
                    "B {:.1f} ({} pixels)",
                    err[0] / n, err[1] / n, err[2] / n, n));
    if (calib_state == 1) {
        calib_state = 2; // checked after the correction: done
        return;
    }
    const double sdu = std::sqrt(std::max(0.0, suu / n - (su / n) * (su / n)));
    const double sdv = std::sqrt(std::max(0.0, svv / n - (sv / n) * (sv / n)));
    if (sdu < 6 || sdv < 6) {
        Log("video: colours - too little colour on the screen to measure, later");
        return;
    }
    double coef[3][4];
    double rms[3];
    for (int ch = 0; ch < 3; ch++) {
        double a[4][5];
        for (int i = 0; i < 4; i++) {
            for (int j = 0; j < 4; j++) {
                a[i][j] = xtx[i][j];
            }
            a[i][4] = xty[ch][i];
        }
        if (!Solve4(a)) {
            Log("video: colours - could not measure, later");
            return;
        }
        double sse = yty[ch];
        for (int i = 0; i < 4; i++) {
            coef[ch][i] = a[i][4];
            sse -= coef[ch][i] * xty[ch][i];
        }
        rms[ch] = std::sqrt(std::max(0.0, sse / n));
    }
    // as R = a*Y + b*(U-128) + c*(V-128) + d (the standard: R = Y + 1.402 (V-128),
    // G = Y - 0.344 (U-128) - 0.714 (V-128), B = Y + 1.772 (U-128))
    const char* names = "RGB";
    for (int ch = 0; ch < 3; ch++) {
        Log(fmt::format("video: colours - the 3DS makes {} = {:.3f} Y {:+.3f} (U-128) {:+.3f} "
                        "(V-128) {:+.1f}, off by {:.1f} on average",
                        names[ch], coef[ch][0], coef[ch][1], coef[ch][2],
                        coef[ch][3] + 128 * (coef[ch][1] + coef[ch][2]), rms[ch]));
    }
    if (rms[0] > 10 || rms[1] > 10 || rms[2] > 10) {
        Log("video: colours - the measurement is too rough, later");
        return;
    }
    // the inverse: Y, U, V = L^-1 (R, G, B - d)
    double L[3][3], inv[3][3];
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
            L[i][j] = coef[i][j];
        }
    }
    const double det = L[0][0] * (L[1][1] * L[2][2] - L[1][2] * L[2][1]) -
                       L[0][1] * (L[1][0] * L[2][2] - L[1][2] * L[2][0]) +
                       L[0][2] * (L[1][0] * L[2][1] - L[1][1] * L[2][0]);
    if (std::abs(det) < 0.05) {
        Log("video: colours - the measurement makes no sense, kept as it is");
        calib_state = 2;
        return;
    }
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
            const int i1 = (j + 1) % 3, i2 = (j + 2) % 3, j1 = (i + 1) % 3, j2 = (i + 2) % 3;
            inv[i][j] = (L[i1][j1] * L[i2][j2] - L[i1][j2] * L[i2][j1]) / det;
        }
    }
    float m[3][4];
    for (int i = 0; i < 3; i++) {
        double off = 0;
        for (int j = 0; j < 3; j++) {
            m[i][j] = static_cast<float>(inv[i][j]);
            off -= inv[i][j] * coef[j][3];
            if (std::abs(inv[i][j]) > 4.0) {
                Log("video: colours - the measurement makes no sense, kept as it is");
                calib_state = 2;
                return;
            }
        }
        m[i][3] = static_cast<float>(off);
    }
    std::memcpy(color_matrix, m, sizeof(m));
    Log(fmt::format("video: colours corrected - encoder Y = {:.3f} R {:+.3f} G {:+.3f} B {:+.1f}, "
                    "U = {:.3f} R {:+.3f} G {:+.3f} B {:+.1f}, V = {:.3f} R {:+.3f} G {:+.3f} B {:+.1f}",
                    m[0][0], m[0][1], m[0][2], m[0][3], m[1][0], m[1][1], m[1][2], m[1][3],
                    m[2][0], m[2][1], m[2][2], m[2][3]));
    calib_state = 1;
    calib_tries = 0;
    h264_force_key = true; // the picture again, with the right colours
}

Client& Get() {
    static Client client;
    return client;
}

} // namespace Link
