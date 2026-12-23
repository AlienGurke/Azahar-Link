// Play time exchange between this PC and the 3DS - see link_activity_sync.h

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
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

// (atomics, no lock: MarkDirty comes from the GUI thread and must never wait for an
// exchange, which takes many requests)
std::atomic<uint64_t> g_console{0};
std::atomic<bool> g_unsupported{false};
std::atomic<bool> g_dirty{true};
std::atomic<int64_t> g_next{0};
std::atomic<int> g_told{-1}; // the last answer written to the log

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
           name == "azahar.bin" || name == "melonds.bin" || name == "mgba.bin" ||
           name == "titles.txt";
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

/// how a request went: done, the 3DS said no (status), the connection is gone, or the file
/// changed on the 3DS while it was read (shorter than listed: read again after a new scan)
enum class Io { Ok, Status, Lost, Changed };

Io Call(const Transport& t, uint16_t cmd, const std::vector<uint8_t>& in, uint16_t& status,
        std::vector<uint8_t>& out) {
    out.clear();
    if (!t(cmd, in, status, out)) {
        return Io::Lost;
    }
    return status == LINK_OK ? Io::Ok : Io::Status;
}

/// a plain name from the 3DS (never a path: a file of that name is written here)
bool SafeName(const std::string& n) {
    return !n.empty() && n != "." && n != ".." && n.find_first_of("/\\:") == std::string::npos;
}

Io ListRemote(const Transport& t, const std::string& path,
              std::vector<std::pair<std::string, std::pair<bool, uint64_t>>>& out) {
    out.clear();
    std::vector<uint8_t> in(path.begin(), path.end()), resp;
    uint16_t st = 0;
    const Io r = Call(t, LINK_CMD_LISTDIR, in, st, resp);
    if (r != Io::Ok) {
        return r == Io::Lost ? Io::Lost : Io::Ok; // not there: empty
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
        std::string name(reinterpret_cast<const char*>(resp.data() + o), e.nameLen);
        o += e.nameLen;
        if (SafeName(name) && size <= 64 * 1024 * 1024) { // (the biggest is a few MB)
            out.push_back({std::move(name), {e.isDir != 0, size}});
        }
    }
    return Io::Ok;
}

Io ScanRemote(const Transport& t, Folders& out) {
    std::vector<std::pair<std::string, std::pair<bool, uint64_t>>> top, inner, icons;
    if (ListRemote(t, kRemoteRoot, top) == Io::Lost) {
        return Io::Lost;
    }
    for (const auto& [name, info] : top) {
        if (!info.first || !IsFolderName(name)) {
            continue;
        }
        Files& files = out[name];
        const std::string dir = std::string(kRemoteRoot) + "/" + name;
        if (ListRemote(t, dir, inner) == Io::Lost) {
            return Io::Lost;
        }
        for (const auto& [fname, finfo] : inner) {
            if (finfo.first && fname == "icons") {
                if (ListRemote(t, dir + "/icons", icons) == Io::Lost) {
                    return Io::Lost;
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
    return Io::Ok;
}

/// the bytes from `from` to `to` of a file on the 3DS
Io ReadTail(const Transport& t, const std::string& path, uint64_t from, uint64_t to,
            std::vector<uint8_t>& data, uint16_t& st) {
    data.clear();
    std::vector<uint8_t> in, resp;
    st = LINK_OK;
    while (from + data.size() < to) {
        LinkReadReq r = {};
        r.offset = from + data.size();
        r.length = static_cast<uint32_t>(std::min<uint64_t>(kChunk, to - from - data.size()));
        in.resize(sizeof(r));
        std::memcpy(in.data(), &r, sizeof(r));
        in.insert(in.end(), path.begin(), path.end());
        const Io res = Call(t, LINK_CMD_READ, in, st, resp);
        if (res != Io::Ok) {
            return res;
        }
        if (resp.empty()) {
            // the end of the file before the size it was listed with: it was written anew
            // on the 3DS meanwhile
            return Io::Changed;
        }
        data.insert(data.end(), resp.begin(), resp.end());
    }
    if (data.size() > to - from) {
        data.resize(static_cast<size_t>(to - from));
    }
    return Io::Ok;
}

Io ReadRemote(const Transport& t, const std::string& path, uint64_t size,
              std::vector<uint8_t>& data, uint16_t& st) {
    return ReadTail(t, path, 0, size, data, st);
}

/// written next to it as "<file>.part" and swapped in: a cut connection leaves the old file
Io WriteRemote(const Transport& t, const std::string& path, const std::vector<uint8_t>& data,
               uint16_t& st, const std::string& tag) {
    // (named after this emulator: two of them sending the same file must not share it)
    const std::string part = path + "." + tag + ".part";
    std::vector<uint8_t> in, resp;
    st = LINK_OK;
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
        const Io r = Call(t, LINK_CMD_WRITE, in, st, resp);
        if (r != Io::Ok) {
            return r;
        }
        done += n;
    } while (done < data.size());
    // the .part may be an older, longer file (the 3DS keeps the replaced one there)
    LinkSetSizeReq sz = {};
    sz.size = data.size();
    in.resize(sizeof(sz));
    std::memcpy(in.data(), &sz, sizeof(sz));
    in.insert(in.end(), part.begin(), part.end());
    const Io r = Call(t, LINK_CMD_SETSIZE, in, st, resp);
    if (r != Io::Ok) {
        return r;
    }
    const uint16_t from_len = static_cast<uint16_t>(part.size());
    in.resize(2);
    std::memcpy(in.data(), &from_len, 2);
    in.insert(in.end(), part.begin(), part.end());
    in.insert(in.end(), path.begin(), path.end());
    return Call(t, LINK_CMD_REPLACE, in, st, resp);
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

// ------------------------------------------------------------------ what each 3DS has

uint64_t Fnv64(const std::vector<uint8_t>& data) {
    uint64_t h = LINK_FNV64_INIT;
    for (const uint8_t b : data) {
        h = (h ^ b) * LINK_FNV64_PRIME;
    }
    return h;
}

/// this PC's own files as last sent to each 3DS: "3ds-<id>" -> file -> size, hash
using Sent = std::map<std::string, std::map<std::string, std::pair<uint64_t, uint64_t>>>;

Sent LoadSent(const std::string& file) {
    Sent out;
    if (file.empty()) {
        return out;
    }
    std::ifstream f(P(file));
    std::string line;
    while (std::getline(f, line)) {
        // console TAB file TAB size TAB hash (hex)
        const size_t a = line.find('\t');
        const size_t b = a == std::string::npos ? a : line.find('\t', a + 1);
        const size_t c = b == std::string::npos ? b : line.find('\t', b + 1);
        if (c == std::string::npos) {
            continue; // a broken line: that file just goes again
        }
        try {
            out[line.substr(0, a)][line.substr(a + 1, b - a - 1)] = {
                std::stoull(line.substr(b + 1, c - b - 1)), std::stoull(line.substr(c + 1), nullptr, 16)};
        } catch (...) {
        }
    }
    return out;
}

/// written as "<file>.tmp" and put in place (a crash leaves the old one; a lost note only
/// means a file goes once more)
void SaveSent(const std::string& file, const Sent& sent) {
    if (file.empty()) {
        return;
    }
    std::error_code ec;
    const fs::path p = P(file);
    fs::create_directories(p.parent_path(), ec);
    fs::path tmp = p;
    tmp += P(".tmp");
    {
        std::ofstream f(tmp, std::ios::trunc);
        if (!f) {
            return;
        }
        char hash[20];
        for (const auto& [console, files] : sent) {
            for (const auto& [name, info] : files) {
                std::snprintf(hash, sizeof(hash), "%016llx",
                              static_cast<unsigned long long>(info.second));
                f << console << '\t' << name << '\t' << info.first << '\t' << hash << '\n';
            }
        }
        if (!f.flush()) {
            return;
        }
    }
    fs::rename(tmp, p, ec);
}

// ------------------------------------------------------------------ the exchange

struct Count {
    int up = 0, down = 0, failed = 0, removed = 0, changed = 0;
    bool stopped = false; // a game started: the rest later
    bool lost = false;    // the connection is gone (or ending): stopped at once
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

std::string IoText(Io r, uint16_t st) {
    return r == Io::Lost ? std::string("connection gone")
                         : "status " + std::to_string(st);
}

void Exchange(const Transport& t, const Config& c, bool copy_all, const std::string& own_3ds,
              const std::set<std::string>& blocked, Sent& sent, bool& sent_changed, Count& n,
              std::vector<std::string>& log) {
    Folders remote, local;
    if (ScanRemote(t, remote) == Io::Lost) {
        n.lost = true;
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
    // a failure: in the log with the file and why (the summary alone said nothing)
    const auto fail = [&](const std::string& what, const std::string& path, Io r, uint16_t st) {
        if (r == Io::Lost) {
            n.lost = true;
            return;
        }
        if (r == Io::Changed) {
            n.changed++;
            log.push_back("play time: " + path + " changed on the 3DS while it was read - again soon");
            return;
        }
        n.failed++;
        log.push_back("play time: " + what + " " + path + " failed (" + IoText(r, st) + ")");
    };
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
                // the last session grows in place (same size): this PC's files go whenever
                // they differ from what this 3DS got last time (size and hash)
                const auto& mine = sent[own_3ds];
                for (const auto& [name, size] : l) {
                    if (name.rfind("icons/", 0) == 0 ||
                        std::find(up.begin(), up.end(), name) != up.end()) {
                        continue;
                    }
                    const auto it = mine.find(f + "/" + name);
                    if (it == mine.end() || it->second.first != size ||
                        !ReadLocal(P(c.root) / P(f) / P(name), data) ||
                        Fnv64(data) != it->second.second) {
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
                bool other = lp != l.end() && (rp == r.end() || rp->second < lp->second);
                if (!other && lp != l.end() && lp->second > 16 && rp->second > lp->second) {
                    // longer: the same one, gone on? (its end as it was here, before what is new)
                    std::vector<uint8_t> old;
                    uint16_t st = 0;
                    const uint64_t check = std::min<uint64_t>(384, lp->second - 16);
                    if (ReadLocal(P(c.root) / P(f) / P("playhistory.bin"), old) &&
                        old.size() == lp->second) {
                        const Io res =
                            ReadTail(t, std::string(kRemoteRoot) + "/" + f + "/playhistory.bin",
                                     lp->second - check, lp->second, data, st);
                        if (res != Io::Ok) {
                            fail("reading", f + "/playhistory.bin", res, st);
                            if (n.lost) {
                                return;
                            }
                            continue; // (next time)
                        }
                        other = data.size() != check ||
                                !std::equal(data.begin(), data.end(), old.end() - check);
                    }
                }
                if (other) {
                    // the 3DS began anew (new SD card, folder gone): this PC's copy goes back
                    // further - never replaced by that one, nor what belongs to its entries
                    static bool told = false; // (every exchange comes here)
                    if (!told) {
                        told = true;
                        log.push_back("play time: the 3DS's play history is another one than the "
                                      "copy here - the copy stays");
                    }
                    down = ToCopy(r, l, false);
                    down.erase(std::remove_if(down.begin(), down.end(),
                                              [](const std::string& name) {
                                                  return name == "playhistory.bin" ||
                                                         name == "clock.txt" || name == "steps.bin";
                                              }),
                               down.end());
                }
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
            const std::string rpath = std::string(kRemoteRoot) + "/" + f + "/" + name;
            if (!ReadLocal(P(c.root) / P(f) / P(name), data)) {
                n.failed++;
                log.push_back("play time: reading " + f + "/" + name + " on this PC failed");
                continue;
            }
            uint16_t st = 0;
            const Io res = WriteRemote(t, rpath, data, st, c.tag);
            if (res == Io::Ok) {
                n.up++;
                if (f == own_pc) {
                    sent[own_3ds][f + "/" + name] = {data.size(), Fnv64(data)};
                    sent_changed = true;
                }
            } else {
                fail("writing", rpath, res, st);
                if (n.lost) {
                    return;
                }
            }
        }
        if (n.stopped) {
            break;
        }
        // the icon database only changes with its index: the big one (several MB) only
        // when the small one differs
        const bool icons_wanted = std::find(down.begin(), down.end(), "idb.dat") != down.end();
        if (r.count("idbt.dat") && r.count("idb.dat") && (icons_wanted || (f == own_3ds && may_down))) {
            std::vector<uint8_t> local_idbt;
            uint16_t st = 0;
            const Io res = ReadRemote(t, std::string(kRemoteRoot) + "/" + f + "/idbt.dat",
                                      r.at("idbt.dat"), data, st);
            if (res == Io::Lost) {
                n.lost = true;
                return;
            }
            const bool same = res == Io::Ok && l.count("idb.dat") &&
                              l.at("idb.dat") == r.at("idb.dat") &&
                              ReadLocal(P(c.root) / P(f) / P("idbt.dat"), local_idbt) &&
                              local_idbt == data;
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
            const std::string rpath = std::string(kRemoteRoot) + "/" + f + "/" + name;
            const fs::path lpath = P(c.root) / P(f) / P(name);
            // the play log only grows: only what is new
            const auto have = l.find(name);
            if (name == "playhistory.bin" && have != l.end() && have->second >= 16 &&
                it->second > have->second) {
                std::vector<uint8_t> old;
                uint16_t st = 0;
                if (ReadLocal(lpath, old) && old.size() == have->second) {
                    // (from a little before the end on: only the same history goes on here)
                    const uint64_t check = std::min<uint64_t>(384, have->second - 16);
                    const Io res = ReadTail(t, rpath, have->second - check, it->second, data, st);
                    if (res == Io::Lost) {
                        n.lost = true;
                        return;
                    }
                    if (res != Io::Ok || data.size() < check ||
                        !std::equal(data.begin(), data.begin() + check, old.end() - check)) {
                        if (res != Io::Ok) {
                            fail("reading", rpath, res, st);
                        }
                        continue; // (next time)
                    }
                    if (res == Io::Ok) {
                        old.insert(old.end(), data.begin() + check, data.end());
                        if (WriteLocal(lpath, old, c.tag)) {
                            n.down++;
                            continue;
                        }
                    }
                }
            }
            uint16_t st = 0;
            const Io res = ReadRemote(t, rpath, it->second, data, st);
            if (res != Io::Ok) {
                fail("reading", rpath, res, st);
                if (n.lost) {
                    return;
                }
            } else if (WriteLocal(lpath, data, c.tag)) {
                n.down++;
            } else {
                n.failed++;
                log.push_back("play time: writing " + f + "/" + name + " on this PC failed");
            }
        }
        if (n.stopped) {
            break;
        }
        if (!up.empty() || !down.empty()) {
            log.push_back("play time: " + f + ": " + std::to_string(up.size()) + " to the 3DS, " +
                          std::to_string(down.size()) + " from the 3DS");
        }
    }
    if (n.up > 0) {
        std::vector<uint8_t> resp;
        uint16_t st = 0;
        if (Call(t, LINK_CMD_ACTIVITY, {static_cast<uint8_t>(LINK_ACT_DONE)}, st, resp) == Io::Lost) {
            n.lost = true;
        }
    }
}

} // namespace

uint64_t ConsoleId() {
    return g_console.load();
}

void Reset() {
    // (the play time thread is not running now: a new connection starts it)
    g_console = 0;
    g_unsupported = false;
    g_dirty = true;
    g_next = 0;
    g_told = -1;
}

// from the GUI thread: never waits (an exchange may be going on)
void MarkDirty() {
    g_dirty = true;
    const int64_t soon = NowMs() + 3000;
    int64_t next = g_next.load();
    while (next > soon && !g_next.compare_exchange_weak(next, soon)) {
    }
}

// (only one thread calls it: the play time thread of the connection)
std::vector<std::string> Step(const Transport& t, const Config& c) {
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
    const Io hello = Call(t, LINK_CMD_ACTIVITY, in, st, resp);
    if (hello == Io::Lost) {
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
        try {
            g_console = std::stoull(own_3ds.substr(4), nullptr, 16);
        } catch (...) {
        }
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
    // (a change marked from now on counts for the next round)
    g_dirty = false;
    Count n;
    Sent sent = LoadSent(c.state_file);
    bool sent_changed = false;
    Exchange(t, c, (flags & LINK_ACT_COPYALL) != 0, own_3ds, blocked, sent, sent_changed, n, log);
    if (sent_changed) {
        SaveSent(c.state_file, sent); // also after a cut: what went is noted
    }
    const int64_t end = NowMs();
    bool again_soon = true;
    if (n.lost) {
        log.push_back("play time: the connection ended - the rest next time");
        g_next = end + 5000;
    } else if (n.stopped) {
        log.push_back("play time: a game started - the rest after it");
        g_next = end + 5000; // waits for the game (busy) and goes on then
    } else if (n.failed > 0) {
        log.push_back("play time: " + std::to_string(n.failed) + " files failed - again in a moment");
        g_next = end + 60000;
    } else if (n.changed > 0) {
        g_next = end + 5000; // read again after a new look at the 3DS
    } else {
        again_soon = false;
        g_next = end + kAgainMs;
    }
    // marked from outside while the exchange went on (a game ended) - read before this round
    // marks itself, so its own waits above (60 s after failures) are kept
    const bool marked = g_dirty.exchange(again_soon);
    if (marked) {
        g_dirty = true;
        // marked while the exchange went on (a game ended): soon
        int64_t next = g_next.load();
        while (next > end + 3000 && !g_next.compare_exchange_weak(next, end + 3000)) {
        }
    }
    if (n.removed > 0) {
        log.push_back("play time: copies of " + std::to_string(n.removed) +
                      " PCs that exchange nothing removed");
    }
    return log;
}

} // namespace Link::ActivitySync
