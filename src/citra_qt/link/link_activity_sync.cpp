// Play time exchange between this PC and the 3DS - see link_activity_sync.h

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include "LinkProto.h"
#include "link_activity_sync.h"

namespace Link::ActivitySync {

namespace {

namespace fs = std::filesystem;

constexpr const char* kRemoteRoot = "/3ds/3DS-Link/activity";
constexpr uint32_t kChunk = 192 * 1024;
constexpr int64_t kAgainMs = 10 * 60 * 1000; // compared again after 10 minutes

using Files = std::map<std::string, uint64_t>;  // path in the folder ("icons/x.smdh") -> size
using Folders = std::map<std::string, Files>;   // "pc-<id>" / "3ds-<id>" -> files

std::mutex g_mutex;
std::atomic<uint64_t> g_console{0};
bool g_unsupported = false;
bool g_dirty = true;
int64_t g_next = 0;
int g_told = -1; // the last answer written to the log

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool IsFolderName(const std::string& n) {
    const size_t p = n.rfind('-');
    if ((n.rfind("pc-", 0) != 0 && n.rfind("3ds-", 0) != 0) || p == std::string::npos ||
        n.size() - p - 1 != 16) {
        return false;
    }
    return std::all_of(n.begin() + p + 1, n.end(),
                       [](char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'); });
}

/// what is never exchanged: upload leftovers, the 3DS's own safety copies, its scan note
bool Skipped(const std::string& name) {
    return name.find(".part") != std::string::npos || name.find(".old") != std::string::npos ||
           name.find(".tmp") != std::string::npos || name.find("-initial") != std::string::npos ||
           name.find("-copy") != std::string::npos || name == "scanned.txt" ||
           name == "dashboard.html";
}

/// files that only grow: their sizes together say how far a folder is
bool Grows(const std::string& name) {
    return name == "playhistory.bin" || name == "steps.bin" || name == "clock.txt" ||
           name == "azahar.bin" || name == "melonds.bin" || name == "titles.txt";
}

uint64_t Progress(const Files& f) {
    uint64_t p = 0;
    for (const auto& [name, size] : f) {
        if (Grows(name)) {
            p += size;
        } else if (name.rfind("icons/", 0) == 0) {
            p++;
        }
    }
    return p;
}

// ------------------------------------------------------------------ the 3DS side

bool Call(const Transport& t, uint16_t cmd, const std::vector<uint8_t>& in, uint16_t& status,
          std::vector<uint8_t>& out) {
    out.clear();
    return t(cmd, in, status, out);
}

bool ListRemote(const Transport& t, const std::string& path,
                std::vector<std::pair<std::string, std::pair<bool, uint64_t>>>& out) {
    out.clear();
    std::vector<uint8_t> in(path.begin(), path.end()), resp;
    uint16_t st = 0;
    if (!Call(t, LINK_CMD_LISTDIR, in, st, resp)) {
        return false;
    }
    if (st != LINK_OK) {
        return true; // not there: empty
    }
    size_t o = 0;
    while (o + sizeof(LinkDirEntry) <= resp.size()) {
        LinkDirEntry e;
        std::memcpy(&e, resp.data() + o, sizeof(e));
        o += sizeof(e);
        if (o + e.nameLen > resp.size()) {
            break;
        }
        const uint64_t size = e.size;
        out.push_back({std::string(reinterpret_cast<const char*>(resp.data() + o), e.nameLen),
                       {e.isDir != 0, size}});
        o += e.nameLen;
    }
    return true;
}

bool ScanRemote(const Transport& t, Folders& out) {
    std::vector<std::pair<std::string, std::pair<bool, uint64_t>>> top, inner, icons;
    if (!ListRemote(t, kRemoteRoot, top)) {
        return false;
    }
    for (const auto& [name, info] : top) {
        if (!info.first || !IsFolderName(name)) {
            continue;
        }
        Files& files = out[name];
        const std::string dir = std::string(kRemoteRoot) + "/" + name;
        if (!ListRemote(t, dir, inner)) {
            return false;
        }
        for (const auto& [fname, finfo] : inner) {
            if (finfo.first && fname == "icons") {
                if (!ListRemote(t, dir + "/icons", icons)) {
                    return false;
                }
                for (const auto& [iname, iinfo] : icons) {
                    if (!iinfo.first && !Skipped(iname)) {
                        files["icons/" + iname] = iinfo.second;
                    }
                }
            } else if (!finfo.first && !Skipped(fname)) {
                files[fname] = finfo.second;
            }
        }
    }
    return true;
}

/// the bytes from `from` to `to` of a file on the 3DS
bool ReadTail(const Transport& t, const std::string& path, uint64_t from, uint64_t to,
              std::vector<uint8_t>& data) {
    data.clear();
    std::vector<uint8_t> in, resp;
    while (from + data.size() < to) {
        LinkReadReq r = {};
        r.offset = from + data.size();
        r.length = static_cast<uint32_t>(std::min<uint64_t>(kChunk, to - from - data.size()));
        in.resize(sizeof(r));
        std::memcpy(in.data(), &r, sizeof(r));
        in.insert(in.end(), path.begin(), path.end());
        uint16_t st = 0;
        if (!Call(t, LINK_CMD_READ, in, st, resp) || st != LINK_OK || resp.empty()) {
            return false;
        }
        data.insert(data.end(), resp.begin(), resp.end());
    }
    return true;
}

bool ReadRemote(const Transport& t, const std::string& path, uint64_t size,
                std::vector<uint8_t>& data) {
    return ReadTail(t, path, 0, size, data);
}

/// written next to it as "<file>.part" and swapped in: a cut connection leaves the old file
bool WriteRemote(const Transport& t, const std::string& path, const std::vector<uint8_t>& data) {
    const std::string part = path + ".part";
    std::vector<uint8_t> in, resp;
    uint16_t st = 0;
    uint64_t done = 0;
    do {
        const uint32_t n = static_cast<uint32_t>(std::min<uint64_t>(kChunk, data.size() - done));
        LinkWriteReq w = {};
        w.offset = done;
        w.pathLen = static_cast<uint16_t>(part.size());
        w.flags = LINK_WRITE_CREATE;
        in.resize(sizeof(w));
        std::memcpy(in.data(), &w, sizeof(w));
        in.insert(in.end(), part.begin(), part.end());
        in.insert(in.end(), data.begin() + done, data.begin() + done + n);
        if (!Call(t, LINK_CMD_WRITE, in, st, resp) || st != LINK_OK) {
            return false;
        }
        done += n;
    } while (done < data.size());
    // the .part may be an older, longer file (the 3DS keeps the replaced one there)
    LinkSetSizeReq sz = {};
    sz.size = data.size();
    in.resize(sizeof(sz));
    std::memcpy(in.data(), &sz, sizeof(sz));
    in.insert(in.end(), part.begin(), part.end());
    if (!Call(t, LINK_CMD_SETSIZE, in, st, resp) || st != LINK_OK) {
        return false;
    }
    const uint16_t from_len = static_cast<uint16_t>(part.size());
    in.resize(2);
    std::memcpy(in.data(), &from_len, 2);
    in.insert(in.end(), part.begin(), part.end());
    in.insert(in.end(), path.begin(), path.end());
    return Call(t, LINK_CMD_REPLACE, in, st, resp) && st == LINK_OK;
}

// ------------------------------------------------------------------ this PC

fs::path P(const std::string& s) {
#ifdef __cpp_char8_t
    return fs::path(reinterpret_cast<const char8_t*>(s.c_str()));
#else
    return fs::u8path(s);
#endif
}

std::string Name(const fs::path& p) {
    const auto u = p.filename().u8string();
    return std::string(u.begin(), u.end());
}

void ScanLocal(const std::string& root, Folders& out) {
    std::error_code ec;
    for (const auto& d : fs::directory_iterator(P(root), ec)) {
        const std::string name = Name(d.path());
        if (!d.is_directory(ec) || !IsFolderName(name)) {
            continue;
        }
        Files& files = out[name];
        for (const auto& f : fs::directory_iterator(d.path(), ec)) {
            const std::string fname = Name(f.path());
            if (f.is_directory(ec) && fname == "icons") {
                for (const auto& i : fs::directory_iterator(f.path(), ec)) {
                    const std::string iname = Name(i.path());
                    if (i.is_regular_file(ec) && !Skipped(iname)) {
                        files["icons/" + iname] = i.file_size(ec);
                    }
                }
            } else if (f.is_regular_file(ec) && !Skipped(fname)) {
                files[fname] = f.file_size(ec);
            }
        }
    }
}

bool ReadLocal(const fs::path& p, std::vector<uint8_t>& data) {
    std::ifstream f(p, std::ios::binary);
    if (!f) {
        return false;
    }
    data.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

/// written as "<file>.part", then put in place
bool WriteLocal(const fs::path& p, const std::vector<uint8_t>& data, const std::string& tag) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    fs::path part = p;
    part += P("." + tag + ".part");
    {
        std::ofstream f(part, std::ios::binary | std::ios::trunc);
        if (!f || !f.write(reinterpret_cast<const char*>(data.data()),
                           static_cast<std::streamsize>(data.size()))) {
            return false;
        }
    }
    fs::remove(p, ec);
    fs::rename(part, p, ec);
    return !ec;
}

// ------------------------------------------------------------------ the exchange

struct Count {
    int up = 0, down = 0, failed = 0, removed = 0;
    bool stopped = false; // a game started: the rest later
};

/// which files of a folder to bring over: missing or of another size; the ones that do not
/// grow (pld.dat, idb.dat, console.txt...) as well when the folder moved on
std::vector<std::string> ToCopy(const Files& from, const Files& to, bool moved_on) {
    std::vector<std::string> out;
    for (const auto& [name, size] : from) {
        const auto it = to.find(name);
        const bool icon = name.rfind("icons/", 0) == 0;
        if (it == to.end() || (!icon && it->second != size) ||
            (moved_on && !icon && !Grows(name))) {
            out.push_back(name);
        }
    }
    return out;
}

void Exchange(const Transport& t, const Config& c, bool copy_all, const std::string& own_3ds,
              const std::set<std::string>& blocked, Count& n, std::vector<std::string>& log) {
    Folders remote, local;
    if (!ScanRemote(t, remote)) {
        n.failed++;
        return;
    }
    ScanLocal(c.root, local);
    const std::string own_pc = "pc-" + c.pc_id;
    std::set<std::string> names;
    for (const auto& [k, v] : remote) {
        names.insert(k);
    }
    for (const auto& [k, v] : local) {
        names.insert(k);
    }
    std::vector<uint8_t> data;
    for (const std::string& f : names) {
        const Files& l = local[f];
        const Files& r = remote[f];
        if (f != own_pc && f.rfind("pc-", 0) == 0 && blocked.count(f.substr(3))) {
            // someone else's PC: no copies of it here (they are not passed on either)
            std::error_code ec;
            if (local.count(f) && fs::remove_all(P(c.root) / P(f), ec) > 0) {
                n.removed++;
            }
            continue;
        }
        const bool may_up = c.send_to_3ds && f != own_3ds;
        const bool may_down = copy_all && f != own_pc;
        std::vector<std::string> up, down;
        if (f == own_pc) {
            if (may_up) {
                up = ToCopy(l, r, false);
                // the last session grows in place (same size): this PC's files always go
                for (const auto& [name, size] : l) {
                    if (name.rfind("icons/", 0) != 0 &&
                        std::find(up.begin(), up.end(), name) == up.end()) {
                        up.push_back(name);
                    }
                }
            }
        } else if (f == own_3ds) {
            if (may_down) {
                const auto lp = l.find("playhistory.bin"), rp = r.find("playhistory.bin");
                const bool moved_on =
                    lp == l.end() || (rp != r.end() && lp->second != rp->second);
                down = ToCopy(r, l, moved_on);
            }
        } else {
            const uint64_t lp = Progress(l), rp = Progress(r);
            if (rp > lp && may_down) {
                down = ToCopy(r, l, true);
            } else if (lp > rp && may_up) {
                up = ToCopy(l, r, true);
            }
        }
        for (const std::string& name : up) {
            if (c.busy && c.busy()) {
                n.stopped = true;
                break;
            }
            if (ReadLocal(P(c.root) / P(f) / P(name), data) &&
                WriteRemote(t, std::string(kRemoteRoot) + "/" + f + "/" + name, data)) {
                n.up++;
            } else {
                n.failed++;
            }
        }
        // the icon database only changes with its index: the big one (several MB) only
        // when the small one differs
        const bool icons_wanted = std::find(down.begin(), down.end(), "idb.dat") != down.end();
        if (r.count("idbt.dat") && r.count("idb.dat") && (icons_wanted || (f == own_3ds && may_down))) {
            std::vector<uint8_t> local_idbt;
            const bool same =
                ReadRemote(t, std::string(kRemoteRoot) + "/" + f + "/idbt.dat", r.at("idbt.dat"), data) &&
                l.count("idb.dat") && l.at("idb.dat") == r.at("idb.dat") &&
                ReadLocal(P(c.root) / P(f) / P("idbt.dat"), local_idbt) && local_idbt == data;
            down.erase(std::remove(down.begin(), down.end(), "idb.dat"), down.end());
            down.erase(std::remove(down.begin(), down.end(), "idbt.dat"), down.end());
            if (!same) {
                down.push_back("idbt.dat");
                down.push_back("idb.dat");
            }
        }
        for (const std::string& name : down) {
            if (c.busy && c.busy()) {
                n.stopped = true;
                break;
            }
            const auto it = r.find(name);
            const std::string remote = std::string(kRemoteRoot) + "/" + f + "/" + name;
            const fs::path local = P(c.root) / P(f) / P(name);
            // the play log only grows: only what is new
            const auto have = l.find(name);
            if (name == "playhistory.bin" && have != l.end() && have->second >= 16 &&
                it->second > have->second) {
                std::vector<uint8_t> old;
                if (ReadLocal(local, old) && old.size() == have->second &&
                    ReadTail(t, remote, have->second, it->second, data)) {
                    old.insert(old.end(), data.begin(), data.end());
                    if (WriteLocal(local, old, c.tag)) {
                        n.down++;
                        continue;
                    }
                }
            }
            if (ReadRemote(t, remote, it->second, data) && WriteLocal(local, data, c.tag)) {
                n.down++;
            } else {
                n.failed++;
            }
        }
        if (!up.empty() || !down.empty()) {
            log.push_back("play time: " + f + ": " + std::to_string(up.size()) + " to the 3DS, " +
                          std::to_string(down.size()) + " from the 3DS");
        }
    }
    if (n.up > 0) {
        std::vector<uint8_t> resp;
        uint16_t st = 0;
        Call(t, LINK_CMD_ACTIVITY, {static_cast<uint8_t>(LINK_ACT_DONE)}, st, resp);
    }
}

} // namespace

uint64_t ConsoleId() {
    return g_console.load();
}

void Reset() {
    g_console = 0;
    std::scoped_lock lock{g_mutex};
    g_unsupported = false;
    g_dirty = true;
    g_next = 0;
    g_told = -1;
}

void MarkDirty() {
    std::scoped_lock lock{g_mutex};
    g_dirty = true;
    g_next = std::min<int64_t>(g_next, NowMs() + 3000);
}

std::vector<std::string> Step(const Transport& t, const Config& c) {
    std::scoped_lock lock{g_mutex};
    std::vector<std::string> log;
    const int64_t now = NowMs();
    if (g_unsupported || now < g_next || c.pc_id.size() != 16) {
        return log;
    }
    if (c.busy && c.busy()) {
        return log; // a game runs here: after it (its end marks a change anyway)
    }
    std::vector<uint8_t> in = {static_cast<uint8_t>(LINK_ACT_HELLO)}, resp;
    in.insert(in.end(), c.pc_id.begin(), c.pc_id.end());
    const std::string name = c.pc_name.substr(0, 39);
    in.push_back(static_cast<uint8_t>(name.size()));
    in.insert(in.end(), name.begin(), name.end());
    uint16_t st = 0;
    if (!Call(t, LINK_CMD_ACTIVITY, in, st, resp)) {
        g_next = now + 5000;
        return log;
    }
    if (st != LINK_OK || resp.size() < 11) {
        g_unsupported = true;
        log.push_back("play time: the 3DS app does not exchange play time (older version)");
        return log;
    }
    uint32_t state = 0, flags = 0;
    std::memcpy(&state, resp.data(), 4);
    std::memcpy(&flags, resp.data() + 4, 4);
    const size_t an = resp[8];
    std::string own_3ds;
    std::set<std::string> blocked;
    if (9 + an + 2 <= resp.size()) {
        own_3ds.assign(reinterpret_cast<const char*>(resp.data() + 9), an);
        uint16_t count = 0;
        std::memcpy(&count, resp.data() + 9 + an, 2);
        for (size_t i = 0, o = 11 + an; i < count && o + 16 <= resp.size(); i++, o += 16) {
            blocked.insert(std::string(reinterpret_cast<const char*>(resp.data() + o), 16));
        }
    }
    if (own_3ds.size() == 20 && own_3ds.rfind("3ds-", 0) == 0) {
        g_console = std::stoull(own_3ds.substr(4), nullptr, 16);
    }
    if (static_cast<int>(state) != g_told) {
        g_told = static_cast<int>(state);
        log.push_back(state == LINK_ACT_MINE      ? "play time: this PC is one of mine on the 3DS"
                      : state == LINK_ACT_FOREIGN ? "play time: someone else's PC - nothing is exchanged"
                      : state == LINK_ACT_LATER   ? "play time: the 3DS asks later"
                                                  : "play time: the 3DS asks whether this is my PC");
    }
    if (state == LINK_ACT_ASKING) {
        g_next = now + 3000;
        return log;
    }
    if (state != LINK_ACT_MINE) {
        g_next = now + kAgainMs; // the answer can be changed on the 3DS
        return log;
    }
    if (flags & LINK_ACT_BUSY) {
        g_next = now + 5000;
        return log;
    }
    if (!g_dirty && g_next != 0 && now < g_next) {
        return log;
    }
    Count n;
    Exchange(t, c, (flags & LINK_ACT_COPYALL) != 0, own_3ds, blocked, n, log);
    if (n.stopped) {
        log.push_back("play time: a game started - the rest after it");
        g_next = now + 5000; // waits for the game (busy) and goes on then
    } else if (n.failed > 0) {
        log.push_back("play time: " + std::to_string(n.failed) + " files failed - again in a moment");
        g_next = now + 60000;
    } else {
        g_dirty = false;
        g_next = now + kAgainMs;
    }
    if (n.removed > 0) {
        log.push_back("play time: copies of " + std::to_string(n.removed) +
                      " PCs that exchange nothing removed");
    }
    return log;
}

} // namespace Link::ActivitySync
