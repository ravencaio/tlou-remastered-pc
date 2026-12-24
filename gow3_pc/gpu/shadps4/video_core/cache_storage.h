// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/path_util.h"
#include "common/singleton.h"
#include "common/types.h"
#include "video_core/blob_pack.h"
#include "video_core/pipeline_store.h"
#include "video_core/prepared_pack.h"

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
    /// gow3: writes queued or running (a progress count while a large batch drains).
    size_t PendingWrites();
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
    /// or `matches` refuses its stored profile; `id` gets the seed's identity.
    bool AttachSeed(const std::filesystem::path& file,
                    const std::function<bool(std::span<const u8> profile)>& matches,
                    std::string& id);
    /// A file of the attached seed pack by its file name (warmup-order.bin), whether or not the
    /// cache has one.
    bool ReadSeedFile(const std::string& file_name, std::vector<u8>& data);
    /// "Seed cache: ..." with the reads the seed served.
    void ReportSeed() const;

    /// gow3 23 Dec 2026 (prepared_pack.h): from here on the blobs saved go into one new pack
    /// (those with a loose file still replace it) until FinishPrepared. False: they stay files.
    bool BeginPrepared();
    PreparedPack::WriteResult FinishPrepared();
    /// The id of the prepared pack this cache reads from, 0 without one.
    [[nodiscard]] u64 PreparedId() const;
    /// "Prepared shaders: ..." with the reads the pack served.
    void ReportPrepared() const;

    /// gow3 13 Nov 2026 (blob_pack.h): the pack of `directory`'s files when it is the pipeline
    /// binary store of this cache, else null.
    [[nodiscard]] BlobPack* PackFor(const std::filesystem::path& directory) const;
    /// gow3 24 Dec 2026 (pipeline_store.h): the driver's compiled pipelines in one file, for the
    /// driver `driver` names (its global pipeline binary key, hashed). Once, after the cache
    /// folder is settled (Clear/SwapCache).
    void OpenPipelineStore(u64 driver);
    /// The store that has `directory`'s files, or null: they are files of their own.
    [[nodiscard]] PipelineStore* StoreFor(const std::filesystem::path& directory) const;
    [[nodiscard]] bool HasPipelineStore() const {
        return pipeline_store != nullptr;
    }
    /// The pipelines still in files of their own (<directory>/<name>), the first written first:
    /// a hard disk has them in that order.
    [[nodiscard]] std::vector<std::filesystem::path> LoosePipelines() const;
    /// The pack of such files (PackFor) goes: they are in the store.
    void DropBinaryPack();
    /// Reads the pipeline store and the prepared pack into memory in the background and keeps them
    /// there while the system has memory to spare (GOW3_CACHE_READ_AHEAD=0: off, 1: always).
    void StartReadAhead();
    /// gow3 13 Nov 2026: once a session, after the warm-up: the new packs written from its reads
    /// (when the current ones missed enough files) are completed for the next start.
    void FinishPacks();
    /// gow3: "Cache pack: ..." with the reads served by the packs so far.
    void ReportPacks() const;

private:
    template <typename T>
    bool SaveBlob(BlobType type, const std::string& name, std::vector<T>&& data);
    template <typename T>
    void LoadBlob(BlobType type, const std::string& name, std::vector<T>& data);
    /// The prepared pack's, or the seed's, copy of a blob is the one to read.
    [[nodiscard]] bool PreparedServes(const std::string& file_name) const;
    [[nodiscard]] bool SeedServes(const std::string& file_name) const;

    /// gow3 11 Dec 2026: several cache writers (cache_storage.cpp IoShards).
    std::vector<std::jthread> io_workers{};
    std::unique_ptr<BlobPack> shader_pack;
    std::unique_ptr<BlobPack> binary_pack;
    std::unique_ptr<PreparedPack> prepared;
    std::unique_ptr<PipelineStore> pipeline_store;
    struct Seed;
    std::shared_ptr<Seed> seed;
    std::atomic<bool> packs_finished{};
    std::filesystem::path cache_path{};
    std::atomic<bool> opened{}; ///< gow3: read by the window thread's exit flush
    std::jthread read_ahead; ///< StartReadAhead; the last member: it uses the ones above
};

} // namespace Storage
