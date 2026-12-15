// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/path_util.h"
#include "common/singleton.h"
#include "common/types.h"
#include "video_core/blob_pack.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace Storage {

enum class BlobType : u32 {
    ShaderMeta,
    ShaderBinary,
    PipelineKey,
    ShaderProfile,
};

class DataBase {
public:
    static DataBase& Instance() {
        return *Common::Singleton<DataBase>::Instance();
    }

    void Open();
    void Close();
    /// gow3: waits for queued and running writes; false if the timeout expires first.
    bool Flush(std::chrono::milliseconds timeout);
    [[nodiscard]] bool IsOpened() const {
        return opened;
    }
    void FinishPreload();
    /// gow3: removes every cached blob (an incompatible cache is rebuilt, not ignored).
    void Clear();
    /// gow3: puts the current cache aside (it belongs to another GPU) and moves back a cache put
    /// aside earlier whose stored profile `matches`. True when one was moved back; otherwise the
    /// cache starts empty.
    bool SwapCache(const std::function<bool(const std::vector<u8>&)>& matches);
    /// gow3: whether two blobs were written by the same save (within seconds of each other, no
    /// write of either left unfinished): a pair that is not was half replaced by a later session.
    [[nodiscard]] bool WrittenTogether(BlobType type_a, const std::string& name_a,
                                       BlobType type_b, const std::string& name_b) const;
    /// gow3: deletes a blob, in order with the saves queued before it.
    void Remove(BlobType type, const std::string& name);

    bool Save(BlobType type, const std::string& name, std::vector<u8>&& data);
    bool Save(BlobType type, const std::string& name, std::vector<u32>&& data);

    void Load(BlobType type, const std::string& name, std::vector<u8>& data);
    void Load(BlobType type, const std::string& name, std::vector<u32>& data);

    /// gow3: `stop` returning true ends the walk early (background warm-up at exit).
    void ForEachBlob(BlobType type, const std::function<void(std::vector<u8>&& data)>& func,
                     const std::function<bool()>& stop = {});
    /// gow3: blobs are plain files written beside and renamed into place, so other threads
    /// may read them while the IO thread saves (the zip archive cannot).
    [[nodiscard]] bool ConcurrentReads() const;
    /// gow3: number of blobs ForEachBlob visits (the loading screen's total).
    size_t CountBlobs(BlobType type);
    /// gow3: the names of the blobs of a type (as Load takes them), without reading them.
    void ForEachBlobName(BlobType type, const std::function<void(const std::string& name)>& func);
    /// gow3: whether a blob is stored (Load of a missing one logs an error). Plain files only:
    /// false for the zip archive.
    [[nodiscard]] bool Exists(BlobType type, const std::string& name) const;
    /// gow3 5 Dec 2026: the folder of the loose blobs (empty for the zip archive or before Open).
    [[nodiscard]] std::filesystem::path LooseFolder() const;

    /// gow3 5 Dec 2026 (GOW3_SEED_CACHE): a read-only seed pack (tools/make_seed_cache.py) whose
    /// blobs are served where the cache folder has none: Load, Exists and the walks see them as
    /// cache blobs, and a blob the session saves or removes is the cache's from then on. Call
    /// after the cache folder is settled (Clear/SwapCache). False when `file` is not a seed pack
    /// or `matches` refuses its stored profile; `id` gets the seed's identity. Several can be
    /// attached (the shipped seed, the prepared packs); a blob is served by the first that has it.
    bool AttachSeed(const std::filesystem::path& file,
                    const std::function<bool(std::span<const u8> profile)>& matches,
                    std::string& id);
    /// A file of an attached seed pack by its file name (warmup-order.bin), whether or not the
    /// cache has one.
    bool ReadSeedFile(const std::string& file_name, std::vector<u8>& data);
    /// "Seed cache: ..." with the reads each attached pack served.
    void ReportSeed() const;

    /// gow3 15 Dec 2026: shader preparation writes its blobs into one pack in the cache folder
    /// (prepared-<n>.pack, the seed layout) instead of ~60,000 loose files, which took 30-40 s
    /// (each new file is created, renamed into place and scanned by the antivirus; more threads
    /// do not help in one folder). Between BeginCapture and EndCapture, saves of blobs that have
    /// no loose file go into the pack's data; EndCapture writes the pack beside, renames it into
    /// place and attaches it. False from BeginCapture: the loose files as before (zip archive).
    bool BeginCapture();
    /// `progress(done, total)` in bytes while the pack is written. False (nothing kept) when
    /// the pack could not be written.
    bool EndCapture(std::span<const u8> profile, const std::string& id,
                    const std::function<void(u64 done, u64 total)>& progress);
    /// Attaches the cache folder's prepared packs (after the folder is settled, as AttachSeed);
    /// the number attached.
    size_t AttachPrepared(const std::function<bool(std::span<const u8> profile)>& matches);

    /// gow3 13 Nov 2026 (blob_pack.h): the pack of `directory`'s files when it is the pipeline
    /// binary store of this cache, else null.
    [[nodiscard]] BlobPack* PackFor(const std::filesystem::path& directory) const;
    /// gow3 13 Nov 2026: once a session, after the warm-up: the new packs written from its reads
    /// (when the current ones missed enough files) are completed for the next start.
    void FinishPacks();
    /// gow3: "Cache pack: ..." with the reads served by the packs so far.
    void ReportPacks() const;

private:
    std::jthread io_worker{};
    std::unique_ptr<BlobPack> shader_pack;
    std::unique_ptr<BlobPack> binary_pack;
    struct Seed;
    std::vector<std::shared_ptr<Seed>> seeds;
    /// The attached pack serving a blob file name, or null.
    [[nodiscard]] Seed* Server(const std::string& file_name) const;
    void ShadowSeeds(const std::string& file_name);
    struct Capture;
    std::shared_ptr<Capture> capture; ///< shared_ptr: Capture is incomplete here
    /// A save during a capture: true when it went into the pack.
    bool Captured(BlobType type, const std::string& name, std::span<const u8> bytes);
    std::atomic<bool> packs_finished{};
    std::filesystem::path cache_path{};
    std::atomic<bool> opened{}; ///< gow3: read by the window thread's exit flush
};

} // namespace Storage
