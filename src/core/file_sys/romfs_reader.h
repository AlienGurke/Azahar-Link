// Copyright 2018-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <boost/serialization/array.hpp>
#include <boost/serialization/base_object.hpp>
#include <boost/serialization/export.hpp>
#include "common/alignment.h"
#include "common/common_types.h"
#include "common/file_util.h"
#include "common/static_lru_cache.h"
#include "core/file_sys/artic_cache.h"
#include "network/artic_base/artic_base_client.h"

namespace Loader {
enum class ResultStatus;
}

namespace FileSys {

/**
 * Interface for reading RomFS data.
 */
class RomFSReader {
public:
    virtual ~RomFSReader() = default;

    virtual std::size_t GetSize() const = 0;
    virtual std::size_t ReadFile(std::size_t offset, std::size_t length, u8* buffer) = 0;
    virtual bool AllowsCachedReads() const = 0;
    virtual bool CacheReady(std::size_t file_offset, std::size_t length) = 0;

    // 3DS Link: these are the running game's files - they may be kept in memory
    virtual void EnablePreload() {}

private:
    template <class Archive>
    void serialize(Archive& ar, const unsigned int file_version) {}
    friend class boost::serialization::access;
};

/**
 * A RomFS reader that directly reads the RomFS file.
 */
class DirectRomFSReader : public RomFSReader {
public:
    DirectRomFSReader(std::unique_ptr<FileUtil::IOFileBase>&& file_)
        : file(std::move(file_)), size(file->GetSize()) {}

    ~DirectRomFSReader() override;

    void EnablePreload() override {
        preload_allowed = true;
    }

    std::size_t GetSize() const override {
        // 3DS Link: asked once. Windows lets a question to the file wait until a read of it on
        // another thread is done, and every read of the game asks
        if (size == 0) {
            size = file->GetSize(); // (after loading a state)
        }
        return size;
    }

    std::size_t ReadFile(std::size_t offset, std::size_t length, u8* buffer) override;

    bool AllowsCachedReads() const override;

    bool CacheReady(std::size_t file_offset, std::size_t length) override;

private:
    std::unique_ptr<FileUtil::IOFileBase> file;
    mutable std::atomic<std::size_t> size{0};

    // 3DS Link: the big reads (made on threads of their own) have the file open once more: with
    // one for all, the emulation stood still for the rest of a big read (~10 ms each: a picture
    // too late, in Rumble World several times in 10 s)
    std::unique_ptr<FileUtil::IOFileBase> big_file;
    std::mutex big_mutex;

    // 3DS Link: the game's files in memory. Small reads are made on the emulation thread, and
    // some of them took ~9 ms (Rumble World: 24 in 8 minutes, each a picture too late). So once
    // allowed (the running game, not files opened for a moment) from the next read on the files are read once in the background, making way for the game's own
    // reads. Bigger games than the PC has memory for: only read once, so Windows has them ready
    void StartPreload();
    void Preload(std::unique_ptr<FileUtil::IOFileBase> source, std::size_t total);
    std::thread preload_thread;
    std::atomic<bool> preload_stop{false};
    std::atomic<s64> last_read_ms{0};
    std::atomic<bool> preload_allowed{false};
    std::atomic<bool> preload_started{false};
    std::size_t preload_reserved = 0; // of the memory all readers together may use
    std::unique_ptr<u8[]> preload_data;         // (nullptr: not kept)
    std::atomic<std::size_t> preload_ready{0}; // this many bytes from the start are there

    // Total cache size: 128KB
    static constexpr std::size_t cache_line_size = (1 << 13); // About 8KB
    static constexpr std::size_t cache_line_count = 16;

    Common::StaticLRUCache<std::size_t, std::array<u8, cache_line_size>, cache_line_count> cache;
    // TODO(PabloMK7): Make cache thread safe, read the comment in CacheReady function.
    // std::shared_mutex cache_mutex;

    DirectRomFSReader() = default;

    std::size_t OffsetToPage(std::size_t offset) {
        return Common::AlignDown<std::size_t>(offset, cache_line_size);
    }

    std::vector<std::pair<std::size_t, std::size_t>> BreakupRead(std::size_t offset,
                                                                 std::size_t length);

    template <class Archive>
    void serialize(Archive& ar, const unsigned int) {
        ar& boost::serialization::base_object<RomFSReader>(*this);
        ar & file;
    }
    friend class boost::serialization::access;
};

/**
 * A RomFS reader that reads from an artic base server.
 */
class ArticRomFSReader : public RomFSReader {
public:
    ArticRomFSReader() = default;
    ArticRomFSReader(std::shared_ptr<Network::ArticBase::Client>& cli, bool is_update_romfs);

    ~ArticRomFSReader() override;

    std::size_t GetSize() const override {
        return data_size;
    }

    std::size_t ReadFile(std::size_t offset, std::size_t length, u8* buffer) override;

    bool AllowsCachedReads() const override;

    bool CacheReady(std::size_t file_offset, std::size_t length) override;

    Loader::ResultStatus OpenStatus() {
        return load_status;
    }

    void ClearCache() {
        cache.Clear();
    }

    void CloseFile();

private:
    std::shared_ptr<Network::ArticBase::Client> client;
    size_t data_size = 0;
    s32 romfs_handle = -1;
    Loader::ResultStatus load_status;

    ArticCache cache;

    template <class Archive>
    void serialize(Archive& ar, const unsigned int) {
        ar& boost::serialization::base_object<RomFSReader>(*this);
        ar & data_size;
    }
    friend class boost::serialization::access;
};

} // namespace FileSys

BOOST_CLASS_EXPORT_KEY(FileSys::DirectRomFSReader)
BOOST_CLASS_EXPORT_KEY(FileSys::ArticRomFSReader)
