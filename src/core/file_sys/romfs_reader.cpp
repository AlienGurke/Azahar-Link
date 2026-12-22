// Copyright 2018-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <algorithm>
#include <chrono>
#include <cstring>
#include <exception>
#include <new>
#include <string>
#include <vector>
#include <cryptopp/aes.h>
#include <cryptopp/modes.h>
#include "common/archives.h"
#include "common/logging/log.h"
#include "common/memory_detect.h"
#include "common/thread.h"
#include "core/file_sys/archive_artic.h"
#include "core/file_sys/archive_backend.h"
#include "core/file_sys/romfs_reader.h"
#include "core/hle/service/fs/fs_user.h"
#include "core/loader/loader.h"

SERIALIZE_EXPORT_IMPL(FileSys::DirectRomFSReader)

namespace FileSys {

namespace {
std::atomic<std::size_t> preload_memory{0}; // kept by all readers together
std::mutex warmed_mutex;
std::string warmed; // the last file only read once (too big to keep): not again with every state

s64 NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
} // namespace

DirectRomFSReader::~DirectRomFSReader() {
    preload_stop = true;
    if (preload_thread.joinable()) {
        preload_thread.join();
    }
    preload_memory -= preload_reserved;
}

void DirectRomFSReader::StartPreload() {
    if (!preload_allowed || preload_started.exchange(true)) {
        return;
    }
    const std::size_t total = GetSize();
    const u64 memory = Common::GetMemInfo().total_physical_memory;
    // (the system's small archives are opened and closed again and again: not those)
    constexpr std::size_t min_size = 4 * 1024 * 1024;
    if (total < min_size || total > memory / 4) {
        return;
    }
    auto source = file->OpenCopy();
    if (!source || !source->IsOpen()) {
        return;
    }
    const std::size_t limit =
        static_cast<std::size_t>(std::min<u64>(memory / 16, 1024ULL * 1024 * 1024));
    if (total <= limit) {
        if (preload_memory.fetch_add(total) + total <= limit) {
            preload_data.reset(new (std::nothrow) u8[total]);
        }
        if (preload_data) {
            preload_reserved = total;
        } else {
            preload_memory -= total;
        }
    }
    if (!preload_data) {
        std::scoped_lock lock{warmed_mutex};
        const std::string id = file->Filename() + "|" + std::to_string(total);
        if (warmed == id) {
            return;
        }
        warmed = id;
    }
    try {
        preload_thread = std::thread([this, total, source = std::move(source)]() mutable {
            try {
                Preload(std::move(source), total);
            } catch (const std::exception& e) {
                LOG_WARNING(Service_FS, "reading the game's files ahead ended: {}", e.what());
            }
        });
    } catch (const std::exception& e) {
        LOG_WARNING(Service_FS, "no thread for reading the game's files ahead: {}", e.what());
    }
}

void DirectRomFSReader::Preload(std::unique_ptr<FileUtil::IOFileBase> source, std::size_t total) {
    Common::SetCurrentThreadName("RomFS preload");
    constexpr std::size_t chunk_size = 256 * 1024;
    std::vector<u8> scratch(preload_data ? 0 : chunk_size);
    const s64 started = NowMs();
    std::size_t done = 0;
    while (done < total && !preload_stop) {
        // The game reads: it goes first (but it may read all the time - music, films)
        for (int i = 0; i < 6 && !preload_stop && NowMs() - last_read_ms < 20; i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const std::size_t length = std::min(chunk_size, total - done);
        u8* const target = preload_data ? preload_data.get() + done : scratch.data();
        if (source->ReadAtBytes(target, length, done) != length) {
            LOG_WARNING(Service_FS, "the game's files could not be read ahead from {} on", done);
            break;
        }
        done += length;
        if (preload_data) {
            preload_ready.store(done, std::memory_order_release);
        }
    }
    LOG_INFO(Service_FS, "{} of {} MB of the game's files read ahead in {} ms{}", done >> 20,
             total >> 20, NowMs() - started, preload_data ? ", kept in memory" : "");
}

std::size_t DirectRomFSReader::ReadFile(std::size_t offset, std::size_t length, u8* buffer) {
    if (offset >= GetSize()) {
        return 0;
    }
    length = std::min(length, GetSize() - offset);
    if (length == 0)
        return 0; // Crypto++ does not like zero size buffer

    StartPreload();
    if (offset + length <= preload_ready.load(std::memory_order_acquire)) {
        std::memcpy(buffer, preload_data.get() + offset, length);
        return length;
    }
    last_read_ms.store(NowMs(), std::memory_order_relaxed);

    const auto segments = BreakupRead(offset, length);
    std::size_t read_progress = 0;

    // Skip cache if the read is too big
    if (segments.size() == 1 && segments[0].second > cache_line_size) {
        {
            std::scoped_lock lock{big_mutex};
            if (!big_file) {
                big_file = file->OpenCopy();
            }
            if (big_file && big_file->IsOpen()) {
                const std::size_t read = big_file->ReadAtBytes(buffer, length, offset);
                if (read == length) {
                    return read;
                }
            }
        }
        length = file->ReadAtBytes(buffer, length, offset);
        LOG_TRACE(Service_FS, "RomFS Cache SKIP: offset={}, length={}", offset, length);
        return length;
    }

    // TODO(PabloMK7): Make cache thread safe, read the comment in CacheReady function.
    // std::unique_lock<std::shared_mutex> read_guard(cache_mutex);
    for (const auto& seg : segments) {
        std::size_t read_size = cache_line_size;
        std::size_t page = OffsetToPage(seg.first);
        // Check if segment is in cache
        auto cache_entry = cache.request(page);
        if (!cache_entry.first) {
            // If not found, read from disk and cache the data
            read_size = file->ReadAtBytes(cache_entry.second.data(), read_size, page);
            LOG_TRACE(Service_FS, "RomFS Cache MISS: page={}, length={}, into={}", page, seg.second,
                      (seg.first - page));
        } else {
            LOG_TRACE(Service_FS, "RomFS Cache HIT: page={}, length={}, into={}", page, seg.second,
                      (seg.first - page));
        }
        std::size_t copy_amount =
            (read_size > (seg.first - page))
                ? std::min((seg.first - page) + seg.second, read_size) - (seg.first - page)
                : 0;
        std::memcpy(buffer + read_progress, cache_entry.second.data() + (seg.first - page),
                    copy_amount);
        read_progress += copy_amount;
    }
    return read_progress;
}

bool DirectRomFSReader::AllowsCachedReads() const {
    return true;
}

bool DirectRomFSReader::CacheReady(std::size_t file_offset, std::size_t length) {
    auto segments = BreakupRead(file_offset, length);
    if (segments.size() == 1 && segments[0].second > cache_line_size) {
        return false;
    } else {
        // TODO(PabloMK7): Since the LRU cache is not thread safe, a lock must be used.
        // However, this completely breaks the point of using a cache, because
        // smaller reads may be blocked by bigger reads. For now, always return
        // data being in cache to prevent the need of a lock, and only read data
        // asynchronously if it is too big to use the cache.
        /*
        std::shared_lock<std::shared_mutex> read_guard(cache_mutex);
        for (auto it = segments.begin(); it != segments.end(); it++) {
            if (!cache.contains(OffsetToPage(it->first)))
                return false;
        }
        */
        return true;
    }
}

std::vector<std::pair<std::size_t, std::size_t>> DirectRomFSReader::BreakupRead(
    std::size_t offset, std::size_t length) {

    std::vector<std::pair<std::size_t, std::size_t>> ret;

    // Reads bigger than the cache line size will probably never hit again
    if (length > cache_line_size) {
        ret.push_back(std::make_pair(offset, length));
        return ret;
    }

    std::size_t curr_offset = offset;
    while (length) {
        std::size_t next_page = OffsetToPage(curr_offset + cache_line_size);
        std::size_t curr_page_len = std::min(length, next_page - curr_offset);
        ret.push_back(std::make_pair(curr_offset, curr_page_len));
        curr_offset = next_page;
        length -= curr_page_len;
    }
    return ret;
}

ArticRomFSReader::ArticRomFSReader(std::shared_ptr<Network::ArticBase::Client>& cli,
                                   bool is_update_romfs)
    : client(cli), cache(cli) {
    auto req = client->NewRequest("FSUSER_OpenFileDirectly");

    FileSys::Path archive(FileSys::LowPathType::Empty, {});
    std::vector<u8> fileVec(0xC);
    fileVec[0] = static_cast<u8>(is_update_romfs ? 5 : 0);
    FileSys::Path file(FileSys::LowPathType::Binary, fileVec);

    req.AddParameterS32(static_cast<s32>(Service::FS::ArchiveIdCode::SelfNCCH));

    auto archive_buf = ArticArchive::BuildFSPath(archive);
    req.AddParameterBuffer(archive_buf.data(), archive_buf.size());
    auto file_buf = ArticArchive::BuildFSPath(file);
    req.AddParameterBuffer(file_buf.data(), file_buf.size());

    req.AddParameterS32(1);
    req.AddParameterS32(0);

    auto resp = client->Send(req);

    if (!resp.has_value() || !resp->Succeeded()) {
        load_status = Loader::ResultStatus::Error;
        return;
    }
    if (resp->GetMethodResult() != 0) {
        load_status = Loader::ResultStatus::ErrorNotUsed;
        return;
    }

    auto handle_buf = resp->GetResponseBuffer(0);
    if (!handle_buf.has_value() || handle_buf->second != sizeof(s32)) {
        load_status = Loader::ResultStatus::Error;
        return;
    }

    romfs_handle = *reinterpret_cast<s32*>(handle_buf->first);

    req = client->NewRequest("FSFILE_GetSize");

    req.AddParameterS32(romfs_handle);

    resp = client->Send(req);

    if (!resp.has_value() || !resp->Succeeded()) {
        load_status = Loader::ResultStatus::Error;
        return;
    }
    if (resp->GetMethodResult() != 0) {
        load_status = Loader::ResultStatus::ErrorNotUsed;
        return;
    }

    auto size_buf = resp->GetResponseBuffer(0);
    if (!size_buf.has_value() || size_buf->second != sizeof(u64)) {
        load_status = Loader::ResultStatus::Error;
        return;
    }

    data_size = static_cast<size_t>(*reinterpret_cast<u64*>(size_buf->first));
    load_status = Loader::ResultStatus::Success;
}

ArticRomFSReader::~ArticRomFSReader() {
    if (romfs_handle != -1) {
        auto req = client->NewRequest("FSFILE_Close");
        req.AddParameterS32(romfs_handle);
        client->Send(req);
        romfs_handle = -1;
    }
}

std::size_t ArticRomFSReader::ReadFile(std::size_t offset, std::size_t length, u8* buffer) {
    length = std::min(length, static_cast<std::size_t>(data_size) - offset);
    auto res = cache.Read(romfs_handle, offset, length, buffer);
    if (res.Failed())
        return 0;
    return res.Unwrap();
}

bool ArticRomFSReader::AllowsCachedReads() const {
    return true;
}

bool ArticRomFSReader::CacheReady(std::size_t file_offset, std::size_t length) {
    return cache.CacheReady(file_offset, length);
}

void ArticRomFSReader::CloseFile() {
    if (romfs_handle != -1) {
        auto req = client->NewRequest("FSFILE_Close");
        req.AddParameterS32(romfs_handle);
        client->Send(req);
        romfs_handle = -1;
    }
}

} // namespace FileSys
