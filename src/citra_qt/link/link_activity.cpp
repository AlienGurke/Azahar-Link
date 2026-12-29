// Play time on this PC - see link_activity.h

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <ratio>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <QCoreApplication>
#include <QDateTime>
#include <QDesktopServices>
#include <QDirIterator>
#include <QUrl>
#include <QDir>
#include <QFile>
#include <QRandomGenerator>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTextStream>
#include <QTimer>
#include "citra_qt/link/link_activity.h"
#include "citra_qt/link/link_activity_sync.h"
#include "citra_qt/link/link_client.h"

namespace Link::Activity {

namespace {

constexpr char kMagic[8] = {'3', 'D', 'S', 'L', 'P', 'C', 'P', 'L'};
constexpr u32 kVersion = 2;
constexpr u32 kEntrySize = 32; // version 1 had 24 (no console id): such a file is converted
constexpr u16 kFlagWith3ds = 1;  // played with the 3DS (connected the whole session)
constexpr u16 kFlagClosed = 2;   // the session ended normally (not cut off by a crash)

// Time while the PC is awake: std::chrono::steady_clock goes on in standby on Windows, so a
// night with the laptop closed and a game open counted as play time
struct AwakeClock {
    using duration = std::chrono::nanoseconds;
    using rep = duration::rep;
    using period = duration::period;
    using time_point = std::chrono::time_point<AwakeClock>;
    static constexpr bool is_steady = true;
    static time_point now() {
#ifdef _WIN32
        ULONGLONG t = 0; // (100 ns)
        QueryUnbiasedInterruptTime(&t);
        return time_point(std::chrono::duration_cast<duration>(
            std::chrono::duration<long long, std::ratio<1, 10000000>>(static_cast<long long>(t))));
#else
        return time_point(std::chrono::duration_cast<duration>(
            std::chrono::steady_clock::now().time_since_epoch()));
#endif
    }
};
using Clock = AwakeClock;

std::atomic<bool> g_enabled{true};
u64 g_game = 0; // the game that runs (also if its time is not counted)
std::string g_game_name;
std::atomic<u64> g_playing{0};
std::atomic<int> g_3ds_logs{-1};
std::atomic<u64> g_logs_tid{0}; // the game the answer is for
/// how the open session is kept: on this PC, with the 3DS (the 3DS does not note it itself),
/// or not here at all (the 3DS notes it)
enum class Mode { Pc, With3ds, OnThe3ds };
Mode g_mode = Mode::Pc;
std::atomic<bool> g_send{true};
bool g_open = false;
u64 g_tid = 0;
qint64 g_offset = -1;          // of the open session's entry in the file
u32 g_seconds = 0;             // counted before the current run
bool g_running = false;
qint64 g_run_seen = 0; // when the game was last seen running (the clock, in seconds)
Clock::time_point g_run_start;
u16 g_flags = 0;
QTimer* g_timer = nullptr;

QString RootDir() {
#ifdef _WIN32
    QString base = qEnvironmentVariable("APPDATA");
#else
    QString base = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
#endif
    return base + QStringLiteral("/3DS-Link");
}

/// this PC's id: kept next to (not in) "activity", which also holds copies from other PCs
QString PcId() {
    static std::mutex mutex; // (the client thread asks too)
    static QString id;
    std::scoped_lock lock{mutex};
    if (!id.isEmpty()) {
        return id;
    }
    const QString file = RootDir() + QStringLiteral("/pc-id.txt");
    QFile f(file);
    if (f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        id = QString::fromUtf8(f.readAll()).trimmed().toUpper();
        f.close();
    }
    if (id.size() != 16) {
        id.clear();
        // the first version kept it in activity/pc.txt
        QFile old(QString::fromStdString(Folder()) + QStringLiteral("/pc.txt"));
        if (old.open(QIODevice::ReadOnly | QIODevice::Text)) {
            while (!old.atEnd()) {
                const QString line = QString::fromUtf8(old.readLine()).trimmed();
                if (line.startsWith(QStringLiteral("id="))) {
                    id = line.mid(3).trimmed().toUpper();
                }
            }
        }
        if (id.size() != 16) {
            id = QStringLiteral("%1")
                     .arg(QRandomGenerator::system()->generate64(), 16, 16, QLatin1Char('0'))
                     .toUpper();
        }
        QDir().mkpath(RootDir());
        if (f.open(QIODevice::WriteOnly | QIODevice::Text)) {
            f.write(id.toUtf8() + "\n");
        }
    }
    return id;
}

/// activity/pc-<id>: only this PC writes here
QString OwnDir() {
    const QString dir = QString::fromStdString(Folder()) + QStringLiteral("/pc-") + PcId();
    QDir().mkpath(dir);
    return dir;
}

/// the first version wrote straight into "activity": moved into this PC's folder (only renamed)
void MoveOldFiles() {
    static bool done = false;
    if (done) {
        return;
    }
    done = true;
    const QString from = QString::fromStdString(Folder());
    const QString to = OwnDir();
    for (const char* name : {"pc.txt", "titles.txt", "azahar.bin", "melonds.bin"}) {
        const QString a = from + QLatin1Char('/') + QLatin1String(name);
        const QString b = to + QLatin1Char('/') + QLatin1String(name);
        if (QFile::exists(a) && !QFile::exists(b)) {
            QFile::rename(a, b);
        }
    }
}

QString FileName() {
    return OwnDir() + QStringLiteral("/azahar.bin");
}

/// local time (as the PC shows it) in seconds since 1.1.2000 - like the 3DS counts
u32 LocalSeconds() {
    const QDateTime now = QDateTime::currentDateTime();
    const qint64 local = now.toSecsSinceEpoch() + now.offsetFromUtc();
    return static_cast<u32>(local - 946684800);
}

/// pc.txt: this PC's random id (made once) and a name that can be changed
void EnsurePcFile() {
    MoveOldFiles();
    const QString path = OwnDir() + QStringLiteral("/pc.txt");
    if (QFile::exists(path)) {
        return;
    }
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text)) {
        return;
    }
    QTextStream out(&f);
    out << "# this PC for Dashboard-Link / 3DS Link - the name can be changed, the id not\n";
    out << "id=" << PcId() << "\n";
    out << "name=" << QSysInfo::machineHostName() << "\n";
}

/// titles.txt: "title id<TAB>name" of every game played here (for names without the 3DS)
void NoteTitle(u64 tid, const std::string& name) {
    if (tid == 0 || name.empty()) {
        return;
    }
    const QString path = OwnDir() + QStringLiteral("/titles.txt");
    const QString key = QStringLiteral("%1").arg(tid, 16, 16, QLatin1Char('0')).toUpper();
    QFile f(path);
    if (f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        while (!f.atEnd()) {
            if (QString::fromUtf8(f.readLine()).startsWith(key + QLatin1Char('\t'))) {
                return;
            }
        }
        f.close();
    }
    if (f.open(QIODevice::Append | QIODevice::Text)) {
        f.write((key + QLatin1Char('\t') + QString::fromStdString(name) + QLatin1Char('\n')).toUtf8());
    }
}

u32 SecondsNow() {
    u32 s = g_seconds;
    if (g_running) {
        s += static_cast<u32>(
            std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - g_run_start).count());
    }
    return s;
}

/// writes the open session's time and flags into its entry
void Update(bool closing) {
    if (!g_open || g_offset < 0) {
        return;
    }
    if (closing) {
        g_flags |= kFlagClosed;
    }
    QFile f(FileName());
    if (!f.open(QIODevice::ReadWrite)) {
        return;
    }
    const u32 s = SecondsNow();
    f.seek(g_offset + 12);
    f.write(reinterpret_cast<const char*>(&s), 4);
    f.seek(g_offset + 20);
    f.write(reinterpret_cast<const char*>(&g_flags), 2);
    const u64 console = ActivitySync::ConsoleId();
    if ((g_flags & kFlagWith3ds) && console != 0) {
        f.seek(g_offset + 24);
        f.write(reinterpret_cast<const char*>(&console), 8);
    }
}

/// a file of the first version (24-byte entries): the same entries, now with room for the
/// console (0 = not known)
bool Convert(QFile& f) {
    f.seek(12);
    u32 size = 0;
    if (f.read(reinterpret_cast<char*>(&size), 4) != 4 || size == kEntrySize) {
        return true;
    }
    if (size != 24) {
        return false; // (damaged or newer: left alone)
    }
    f.seek(16);
    const QByteArray old = f.readAll();
    QByteArray out(kMagic, 8);
    out.append(reinterpret_cast<const char*>(&kVersion), 4);
    out.append(reinterpret_cast<const char*>(&kEntrySize), 4);
    for (qsizetype o = 0; o + size <= old.size(); o += size) {
        QByteArray e = old.mid(o, 24);
        e.append(QByteArray(kEntrySize - 24, '\0'));
        out.append(e);
    }
    f.seek(0);
    return f.write(out) == out.size() && f.resize(out.size());
}

/// a new entry at the end of the file (a cut-off last entry is overwritten)
bool Append(u64 tid) {
    QFile f(FileName());
    if (!f.open(QIODevice::ReadWrite)) {
        return false;
    }
    char head[16];
    if (f.size() < 16 || f.read(head, 16) != 16 || std::memcmp(head, kMagic, 8) != 0) {
        if (f.size() >= 16) {
            return false; // not a file of ours: never touched
        }
        f.resize(0);
        f.write(kMagic, 8);
        f.write(reinterpret_cast<const char*>(&kVersion), 4);
        f.write(reinterpret_cast<const char*>(&kEntrySize), 4);
    }
    if (!Convert(f)) {
        return false;
    }
    const qint64 count = (f.size() - 16) / kEntrySize;
    g_offset = 16 + count * kEntrySize;
    char e[kEntrySize] = {};
    const u32 start = LocalSeconds();
    std::memcpy(e, &tid, 8);
    std::memcpy(e + 8, &start, 4);
    std::memcpy(e + 20, &g_flags, 2);
    f.seek(g_offset);
    return f.write(e, kEntrySize) == kEntrySize && f.resize(g_offset + kEntrySize);
}

/// The 3DS came or went while the game runs: the session ends there and a new one begins,
/// so time with the 3DS counts as the 3DS's and the rest as this PC's.
Mode CurrentMode() {
    if (Get().GetState() != State::Connected) {
        return Mode::Pc;
    }
    // not known yet (or an answer for another game): nothing is counted for the moment - the
    // answer comes within a second
    if (g_logs_tid.load() != g_tid && g_logs_tid.load() != kEveryGame) {
        return Mode::OnThe3ds;
    }
    return g_3ds_logs.load() == 0 ? Mode::With3ds : Mode::OnThe3ds;
}

/// a new part of the session in the current way (an entry unless the 3DS notes it)
bool Begin() {
    g_mode = CurrentMode();
    g_seconds = 0;
    g_offset = -1;
    if (g_mode == Mode::OnThe3ds) {
        return true;
    }
    g_flags = g_mode == Mode::With3ds ? kFlagWith3ds : 0;
    return Append(g_tid);
}

/// more than half an hour since the game last ran (standby, a long pause): what comes now is a
/// session of its own - it all counted for the day the first one began
bool LongBreak() {
    return g_run_seen != 0 && QDateTime::currentSecsSinceEpoch() - g_run_seen > 1800;
}

bool Split() {
    if (!g_open || (CurrentMode() == g_mode && !LongBreak())) {
        return false;
    }
    const bool was_running = g_running;
    g_seconds = SecondsNow();
    g_running = false;
    if (g_offset >= 0 && g_seconds == 0) {
        // nothing played in that part: its entry goes again
        QFile f(FileName());
        if (f.open(QIODevice::ReadWrite) && f.size() == g_offset + kEntrySize) {
            f.resize(g_offset);
        }
        g_offset = -1;
    }
    Update(true);
    if (!Begin()) {
        g_open = false;
        g_offset = -1;
        return false;
    }
    g_run_seen = 0;
    if (was_running) {
        g_running = true;
        g_run_start = Clock::now();
    }
    return true;
}

void EnsureTimer() {
    if (g_timer) {
        return;
    }
    g_timer = new QTimer(QCoreApplication::instance());
    g_timer->setInterval(1000); // the 3DS coming or going is seen within a second
    QObject::connect(g_timer, &QTimer::timeout, [] {
        static int ticks = 0;
        if (Split() || ++ticks >= 30) {
            ticks = 0;
            Update(false);
        }
        g_run_seen = QDateTime::currentSecsSinceEpoch();
    });
}

} // namespace

void SetEnabled(bool on) {
    if (!on && g_open) {
        const u64 game = g_game;
        const u64 now = g_playing;
        End();
        g_game = game; // it goes on, only not counted
        g_playing = now;
    }
    const bool was = g_enabled.exchange(on);
    if (on && !was && g_game != 0 && g_playing != 0) {
        Resume(g_game, g_game_name); // switched on while a game runs: counted from now on
    }
}

bool Enabled() {
    return g_enabled;
}

std::string Folder() {
    const QString dir = RootDir() + QStringLiteral("/activity");
    QDir().mkpath(dir);
    return dir.toStdString();
}

void NoteIcon(u64 title_id, const std::vector<u8>& smdh) {
    if (!g_enabled || title_id == 0 || smdh.size() < 0x36C0) {
        return;
    }
    const QString dir = OwnDir() + QStringLiteral("/icons");
    const QString path =
        dir + QLatin1Char('/') + QStringLiteral("%1").arg(title_id, 16, 16, QLatin1Char('0')).toUpper() +
        QStringLiteral(".smdh");
    if (QFile::exists(path)) {
        return;
    }
    QDir().mkpath(dir);
    QFile f(path);
    if (f.open(QIODevice::WriteOnly)) {
        f.write(reinterpret_cast<const char*>(smdh.data()), 0x36C0);
    }
}

void SetSend(bool on) {
    g_send = on;
}

SyncInfo SyncConfig() {
    EnsurePcFile();
    SyncInfo s;
    s.root = Folder();
    s.pc_id = PcId().toStdString();
    s.send = g_send;
    s.pc_name = QSysInfo::machineHostName().toStdString();
    QFile f(OwnDir() + QStringLiteral("/pc.txt"));
    if (f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        while (!f.atEnd()) {
            const QString line = QString::fromUtf8(f.readLine()).trimmed();
            if (line.startsWith(QStringLiteral("name=")) && line.size() > 5) {
                s.pc_name = line.mid(5).toStdString();
            }
        }
    }
    return s;
}

std::string OpenDashboard() {
    QFile tpl(QStringLiteral(":/link/dashboard.html"));
    if (!tpl.open(QIODevice::ReadOnly)) {
        return "no dashboard in this build";
    }
    QByteArray html = tpl.readAll();
    Update(false); // the running session as it is now
    EnsurePcFile();
    // every file in "activity" (this PC, copies of other PCs and of the 3DS), as base64
    const QString root = QString::fromStdString(Folder());
    QByteArray json = "{";
    QDirIterator it(root, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString path = it.next();
        const QString name = it.fileName();
        if (name.contains(QStringLiteral("-initial")) || name.contains(QStringLiteral("-copy")) ||
            it.fileInfo().size() > 32 * 1024 * 1024) {
            continue;
        }
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) {
            continue;
        }
        const QString rel = QStringLiteral("activity/") + QDir(root).relativeFilePath(path);
        if (json.size() > 1) {
            json += ',';
        }
        json += '"' + rel.toUtf8().replace('\\', "\\\\").replace('"', "\\\"") + "\":\"" +
                f.readAll().toBase64() + '"';
    }
    json += '}';
    const int head = html.indexOf("<head>");
    html.insert(head < 0 ? 0 : head + 6, "<script>window.__LINK_FILES__=" + json + ";</script>");
    const QString out = RootDir() + QStringLiteral("/dashboard.html");
    QFile o(out);
    if (!o.open(QIODevice::WriteOnly) || o.write(html) != html.size()) {
        return "could not write " + out.toStdString();
    }
    o.close();
    QDesktopServices::openUrl(QUrl::fromLocalFile(out));
    return {};
}

u64 PlayingTid() {
    return g_playing.load();
}

void Set3dsLogs(u64 title_id, int logs) {
    g_3ds_logs = logs;
    g_logs_tid = title_id;
}

void Resume(u64 title_id, const std::string& name) {
    if (g_open && title_id != 0 && g_tid != title_id) {
        End();
    }
    g_playing = title_id;
    g_game = title_id;
    g_game_name = name;
    if (!g_enabled || title_id == 0) {
        return;
    }
    if (!g_open) {
        g_run_seen = 0;
        EnsurePcFile();
        NoteTitle(title_id, name);
        g_tid = title_id;
        if (!Begin()) {
            return;
        }
        g_open = true;
    }
    Split(); // connected or not changed during a pause
    if (!g_running) {
        g_running = true;
        g_run_start = Clock::now();
    }
    g_run_seen = QDateTime::currentSecsSinceEpoch();
    EnsureTimer();
    g_timer->start();
    Update(false);
}

void Pause() {
    g_playing = 0;
    if (!g_open || !g_running) {
        return;
    }
    g_seconds = SecondsNow();
    g_running = false;
    g_run_seen = QDateTime::currentSecsSinceEpoch();
    Update(false);
    if (g_timer) {
        g_timer->stop();
    }
}

void End() {
    g_playing = 0;
    g_game = 0;
    if (!g_open) {
        return;
    }
    ActivitySync::MarkDirty(); // to the 3DS soon
    g_seconds = SecondsNow();
    g_running = false;
    Update(true);
    g_open = false;
    g_offset = -1;
    if (g_timer) {
        g_timer->stop();
    }
}

} // namespace Link::Activity
