// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <filesystem>
#include <future>
#include <mutex>
#include <optional>
#include <functional>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <shared_mutex>
#include <variant>
#include <boost/container/static_vector.hpp>
#include <tsl/robin_map.h>
#include "shader_recompiler/profile.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/specialization.h"
#include "video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_resource_pool.h"
#include "video_core/renderer_vulkan/vk_async_compiler.h"
#include "video_core/renderer_vulkan/vk_driver_pipeline_cache.h"

template <>
struct std::hash<vk::ShaderModule> {
    std::size_t operator()(const vk::ShaderModule& module) const noexcept {
        return std::hash<size_t>{}(reinterpret_cast<size_t>((VkShaderModule)module));
    }
};

namespace AmdGpu {
class Liverpool;
}

namespace Serialization {
struct Archive;
}

namespace Shader {
struct Info;
}

namespace Vulkan {

class Instance;
class Scheduler;
class ShaderCache;
struct AsyncShaderCompilation;
struct AsyncGraphicsCompilation;

struct Program {
    struct Module {
        vk::ShaderModule module;
        Shader::StageSpecialization spec;
    };
    static constexpr size_t MaxPermutations = 8;
    using ModuleList = boost::container::small_vector<Module, MaxPermutations>;

    Shader::Info info;
    ModuleList modules{};
    size_t last_used = 0; ///< gow3: permutation of the previous lookup, compared first
    /// gow3: `info` as translated, for draw-preparation workers (they must not read `info`,
    /// whose user data the GPU thread rewrites every draw). Guarded by programs_mutex.
    std::unique_ptr<Shader::Info> info_template;
    std::shared_ptr<AsyncShaderCompilation> pending;
    bool compilation_failed = false;
    std::vector<Shader::StageSpecialization> failed_permutations;
    /// gow3 21 Dec 2026: the shader cache was asked for permutations past `modules`
    /// (PipelineCache::LoadStoredPermutations); asked once per program.
    bool store_checked = false;
    /// gow3 22 Dec 2026: the stored-name listing it was last checked against (library-only mode,
    /// GOW3_LIBRARY_ONLY: checked again after each new listing).
    u32 store_generation = 0;

    Program() = default;
    Program(Shader::HwStage stage, Shader::SwStage l_stage, Shader::ShaderParams params)
        : info{stage, l_stage, params} {}

    void AddPermut(vk::ShaderModule module, Shader::StageSpecialization&& spec) {
        modules.emplace_back(module, std::move(spec));
    }

    void InsertPermut(vk::ShaderModule module, Shader::StageSpecialization&& spec,
                      size_t perm_idx) {
        modules.resize(std::max(modules.size(), perm_idx + 1)); // <-- beware of realloc
        modules[perm_idx] = {module, std::move(spec)};
    }
};

struct DrawIndirectParams {
    u16 vertex_sgpr_offset;
    u32 instance_sgpr_offset;
};

} // namespace Vulkan

namespace AmdGpu {
union Regs;
}

namespace Vulkan {

namespace VariantRecord {
struct Inputs;
}

/// gow3: state of one graphics/compute pipeline selection. The GPU thread owns one
/// (PipelineCache::sel); draw-preparation workers use their own with their register copies.
struct PipelineSelection {
    const AmdGpu::Regs* regs{};
    std::array<Shader::RuntimeInfo, MaxShaderStages> runtime_infos{};
    std::array<const Shader::Info*, MaxShaderStages> infos{};
    std::array<vk::ShaderModule, MaxShaderStages> modules{};
    std::optional<Shader::Gcn::FetchShaderData> fetch_shader{};
    GraphicsPipelineKey graphics_key{};
    bool motion = false;
    bool compilation_pending = false;
    DrawIndirectParams draw_indirect_params{};
    struct PrepWorker* worker{}; ///< set: read-only selection for a draw-preparation worker
    /// gow3 10 Nov 2026: compute: the workgroup count is in GPU memory (no WorkgroupSplit).
    bool indirect_dispatch{};
};

/// gow3: a draw-preparation worker's own program state (see vk_draw_prep.h).
struct PrepWorker {
    struct Stage {
        const Program* program;
        u64 hash;
        Shader::HwStage hw_stage;
        VAddr pgm_base;
        const std::vector<u32>* flat;
        const u32* binary_info;
    };
    // Node-based: stages keep pointers to these Infos while later stages are inserted.
    std::unordered_map<const Program*, Shader::Info> infos;
    boost::container::static_vector<Stage, MaxShaderStages> stages;
    bool failed = false;
};

struct PreparedDraw;

/// gow3 (from SpartanPort e1594f6/bc78995): GOW3_STALE_VSHARP_CHECK=0 trusts the V#s a
/// draw-preparation worker read, as before.
bool StaleVsharpCheck();
/// gow3: counts prepared draws whose V#s were stale; logs the total every 5 s at most.
void NoteStaleVertexInputs();

class PipelineCache {
public:
    /// gow3: set on a shader capture worker while the GPU command thread waits for its job. The
    /// capture's guest reads (SRT walker) can fault on GPU-modified pages; such a fault must be
    /// handled inline like the GPU thread's own, since a readback sent to the GPU thread would
    /// wait for the very thread that is waiting for this job (a level-load deadlock).
    static inline thread_local bool capturing_for_gpu_thread = false;

    explicit PipelineCache(const Instance& instance, Scheduler& scheduler,
                           AmdGpu::Liverpool* liverpool, u32 sparse_page_shift);
    ~PipelineCache();

    /// Loads the pipelines of earlier sessions. gow3: called by the presenter once the window
    /// can show a loading screen; `progress(done, total)` follows the pipelines read.
    void WarmUp(const std::function<void(u32 done, u32 total)>& progress = {});
    /// gow3: the same load on low-priority threads while the game runs; the GPU thread takes
    /// the results a few at a time (PumpWarmUp). False when it cannot (zip archive store).
    bool StartBackgroundWarmUp();
    void StartOnDemand();
    void Sync();
    /// gow3 13 Nov 2026: writes the driver's pipeline cache (vk_driver_pipeline_cache.h) before
    /// the process ends, waiting at most `timeout`; any thread.
    static void SaveDriverPipelineCacheAtExit(std::chrono::milliseconds timeout);
    void ReportCompilerStats();

    bool LoadComputePipeline(Serialization::Archive& ar);
    bool LoadGraphicsPipeline(Serialization::Archive& ar);
    bool LoadPipelineStage(Serialization::Archive& ar, size_t stage);
    /// gow3 21 Dec 2026: the stored permutations of `hash` from index `program->modules.size()`
    /// on (all of them for a new program, created here: null when none is stored). Shaders the
    /// warm-up did not load were translated again although the cache held them.
    Program* LoadStoredPermutations(u64 hash, Program* program);

    const GraphicsPipeline* GetGraphicsPipeline(const DrawIndirectParams params = {},
                                                const PreparedDraw* prepared = nullptr);

    /// gow3: worker side of draw preparation: selects the pipeline key for `sel.regs` without
    /// creating anything. False when a program or permutation does not exist yet.
    bool PrepareGraphicsPipeline(PipelineSelection& sel);

    /// gow3: GPU-thread side: the pipeline for a prepared draw after checking that registers
    /// and flattened user data match; null to take the regular path.
    const GraphicsPipeline* TryPreparedPipeline(const PreparedDraw& prepared);

    /// gow3 22 Oct 2026 (GOW3_PREFETCH_PIPELINES=1): worker side, after PrepareGraphicsPipeline
    /// found the draw's key: a pipeline nobody built or requested yet is handed to the GPU
    /// thread (a snapshot of the selection), which starts its build on the compiler threads at
    /// its next draw (DrainPrefetch). The GPU thread then waits for that build at the draw
    /// instead of compiling the pipeline itself, and the builds of a burst run in parallel.
    void PrefetchGraphicsPipeline(const PipelineSelection& sel);

    /// gow3: the prepared draw the last GetGraphicsPipeline used, or null (regular path).
    [[nodiscard]] const PreparedDraw* UsedPrepared() const noexcept {
        return used_prepared;
    }

    /// gow3 26 Oct 2026 (GOW3_PARALLEL_PIPELINES=1): for a draw that goes to the recording
    /// thread (SetPendingAllowed), a new pipeline is built on the compiler threads instead of
    /// here: GetGraphicsPipeline returns null and TakePendingBuild the build, which the draw
    /// carries; the recording thread waits for it (WaitPending). The builds of a burst run in
    /// parallel and no draw is skipped. Builds stay alive until ReleasePendingBuilds (after the
    /// recording thread is drained).
    void SetPendingAllowed(bool allowed) noexcept {
        pending_allowed = allowed;
    }
    [[nodiscard]] const void* TakePendingBuild() noexcept;
    static std::span<const Shader::Info* const> PendingStages(const void* build);
    static const GraphicsPipeline* WaitPending(const void* build);
    void ReleasePendingBuilds();
    using PendingBuilds = std::vector<std::shared_ptr<AsyncGraphicsCompilation>>;
    /// Those builds, on the GPU command thread, for the draw recording thread to release once it is
    /// past the draws that use them. Null when there are none.
    [[nodiscard]] PendingBuilds* TakePendingBuilds();

    /// gow3: `indirect`: the workgroup count is in GPU memory (no WorkgroupSplit).
    const ComputePipeline* GetComputePipeline(bool indirect = false);

    /// gow3 18 Oct 2026: compiles the compute program of a dispatch seen ahead of the GPU thread
    /// (Liverpool's precompile scanner, at submit time) on a compiler worker: translation,
    /// specialization, module and pipeline. Any thread; never waits for the GPU thread.
    void PrecompileCompute(const AmdGpu::ComputeProgram& cs);

    /// gow3: the stage's fetch shader data, when it has one, is assigned to `fetch` in place
    /// (its attribute vector keeps its allocation from draw to draw; a copy per draw cost up to
    /// three heap allocations) and the bool is true; otherwise `fetch` is left as it is.
    using Result = std::tuple<const Shader::Info*, vk::ShaderModule, bool, u64>;
    Result GetProgram(PipelineSelection& sel, Shader::HwStage stage, Shader::SwStage l_stage,
                      const Shader::ShaderParams& params, Shader::Backend::Bindings& binding,
                      std::optional<Shader::Gcn::FetchShaderData>& fetch);

    std::optional<vk::ShaderModule> ReplaceShader(vk::ShaderModule module,
                                                  std::span<const u32> spv_code);

    static std::string GetShaderName(Shader::HwStage stage, u64 hash,
                                     std::optional<size_t> perm = {});

    auto& GetProfile() const {
        return profile;
    }

    /// gow3 statistics: sizes of the cache's maps (growth over time).
    std::string DebugSizes() const;

    /// gow3 6 Dec 2026 (shader preparation, vk_shader_list.h): before the warm-up, at a cache
    /// not prepared from the shipped shader list yet, translates its variants from the game's
    /// files into the cache and stores its pipeline keys. `progress(done, total)` is called
    /// from this thread while it works. Nothing to do: returns at once.
    void PrepareShaders(const std::function<void(u32, u32)>& progress);
    /// gow3 24 Dec 2026 (GOW3_PREP_COMPILE): after it, the driver compiles the prepared pipelines
    /// that have no pipeline binary yet, on several threads. `progress(done, total)` runs on this
    /// thread; false stops it, and the next start (or the background precompile) goes on.
    void CompilePrepared(const std::function<bool(u32, u32)>& progress);
    /// gow3 24 Dec 2026: before it, the one file of the compiled pipelines (pipeline_store.h).
    /// Those of earlier builds, a file each, move into it: `progress(done, total)` returns false
    /// to leave the rest for the next start.
    void OpenPipelineStore(const std::function<bool(u32, u32)>& progress);

private:
    struct PrecompiledCompute;
    void RunPrecompile(PrecompiledCompute& job);
    /// GPU thread: takes the finished precompiles into the caches.
    void AdoptPrecompiled();
    void Adopt(PrecompiledCompute& job);
    /// GPU thread, at a compute program it has not got: waits for its precompile while it runs
    /// (true: adopted), or takes back one not started yet (false: compile it here).
    bool TakePrecompiled(u64 hash);
    std::mutex precompile_mutex;
    std::condition_variable precompile_cv;
    tsl::robin_map<u64, std::shared_ptr<PrecompiledCompute>> precompile_jobs; ///< by program hash
    std::atomic<bool> precompile_ready{false};
    std::atomic<u32> precompile_stats[5]{}; ///< queued, adopted in time, waited, taken back, failed
    std::atomic<u64> precompile_wait_ns{};
    bool QueueShader(Program& program, Shader::HwStage stage, Shader::SwStage l_stage,
                     const Shader::ShaderParams& params, Shader::RuntimeInfo runtime_info,
                     Shader::Backend::Bindings binding, size_t permutation, bool initial,
                     std::optional<Shader::StageSpecialization> specialization = {});
    void PublishShaders(bool wait = false);
    void PublishGraphics(bool wait = false);
    /// GOW3_PREFETCH_PIPELINES: GPU thread, starts the builds the workers requested.
    void DrainPrefetch();
    std::mutex prefetch_mutex;
    std::vector<std::shared_ptr<AsyncGraphicsCompilation>> prefetch_inbox; ///< prefetch_mutex
    std::unordered_set<u64> prefetch_requested; ///< key hashes requested so far; prefetch_mutex
    std::atomic<u32> prefetch_inbox_size{0};
    /// Requested, queued, built (published), waited for at the draw, compiled by the GPU thread
    /// anyway with a key a worker had prepared, compiled without one, failed.
    std::atomic<u32> prefetch_stats[7]{};
    std::atomic<u64> prefetch_wait_ns{};
    void FinishCompilations();
    void SeedWorkerCaches();
    bool CheckCacheProfile();
    std::optional<bool> cache_profile_checked; ///< CheckCacheProfile's answer (it runs once)
    /// GOW3_SHADER_LIST_EXPORT=<file> (with GOW3_VARIANT_CHECK_CACHE=1): the cache's recorded
    /// variants, pipeline keys and warm-up order written as a shader list (vk_shader_list.h).
    void ExportShaderList(const std::vector<VariantRecord::Inputs>& variants, const char* path);
    struct BackgroundWarmup;
    struct WarmStage;
    void ReadWarmEntries(BackgroundWarmup& warm);
    void ReadWarmEntry(BackgroundWarmup& warm, std::vector<u8>&& data);
    bool MergeWarmStage(WarmStage& stage);
    void PumpWarmUp();
    void StopWarmUp();
    /// gow3 5 Dec 2026 (GOW3_PRECOMPILE): after the background warm-up, the stored graphics
    /// pipelines it left out are checked on its threads; those without a pipeline binary for
    /// this driver (a new driver, a seed cache) are compiled once so the binary is saved, and
    /// thrown away. Once per driver (the stamp blob "precompile-stamp").
    void StartPrecompile(BackgroundWarmup& warm);
    /// gow3 6 Dec 2026 (GOW3_VARIANT_CHECK_CACHE=1): every meta with recorded translation inputs
    /// translated again from them alone and compared with its stored binary (background thread).
    void CheckVariantRecords();
    void RunPrecompilePass(BackgroundWarmup& warm);
    /// Fills warm.precompile_names; returns how many earlier sessions checked.
    u32 ListPrecompileNames(BackgroundWarmup& warm);
    /// gow3 25 Oct 2026: the cached pipelines in order of their last use, most recent first, for
    /// the next background warm-up (vk_pipeline_serialization.cpp).
    void NoteWarmupOrder();
    void SaveWarmupOrder();
    std::vector<std::string> ReadWarmupOrder();
    std::vector<std::string> previous_warm_order; ///< the last session's (its reader fills it)
    bool previous_warm_order_read = false;
    u32 warm_order_calls = 0;
    std::chrono::steady_clock::time_point warm_order_saved{};
    bool AsyncCompilation() const;
    /// gow3: this draw's shaders and pipeline compile at once instead of being skipped while
    /// they compile in the background (draws into small color targets only).
    bool sync_compile = false;
    bool RefreshGraphicsKey(PipelineSelection& sel);
    bool RefreshGraphicsStages(PipelineSelection& sel);
    bool RefreshComputeKey();

    void DumpShader(std::span<const u32> code, u64 hash, Shader::HwStage stage, size_t perm_idx,
                    std::string_view ext);
    std::optional<std::vector<u32>> GetShaderPatch(u64 hash, Shader::HwStage stage, size_t perm_idx,
                                                   std::string_view ext);
    vk::ShaderModule CompileModule(Shader::Info& info, Shader::RuntimeInfo& runtime_info,
                                   const std::span<const u32>& code, size_t perm_idx,
                                   Shader::Backend::Bindings& binding);
    const Shader::RuntimeInfo& BuildRuntimeInfo(PipelineSelection& sel, Shader::HwStage stage,
                                                Shader::SwStage l_stage);

    [[nodiscard]] bool IsPipelineCacheDirty() const {
        return num_new_pipelines > 0;
    }

private:
    const Instance& instance;
    Scheduler& scheduler;
    AmdGpu::Liverpool* liverpool;
    DescriptorHeap desc_heap;
    vk::UniquePipelineCache pipeline_cache;
    /// gow3 13 Nov 2026 (vk_driver_pipeline_cache.h): the store of the stored cache's data; empty
    /// path = off. Saved a minute after the warm-up when pipelines were added, and at exit.
    /// Without pipeline binaries the stored cache is pipeline_cache (every pipeline); with them it
    /// is compute_pipeline_cache, which only compute pipelines use.
    std::filesystem::path driver_cache_file;
    vk::UniquePipelineCache compute_pipeline_cache;
    vk::PipelineCache StoredPipelineCache() const {
        return compute_pipeline_cache ? *compute_pipeline_cache : *pipeline_cache;
    }
    DriverCacheStamp driver_cache_stamp{};
    std::atomic<size_t> driver_cache_saved_size{0};
    size_t driver_cache_saved_pipelines = 0;
    std::chrono::steady_clock::time_point driver_cache_saved_at{};
    std::future<void> driver_cache_saving;
    std::mutex driver_cache_exit_mutex;
    vk::UniquePipelineLayout pipeline_layout;
    Shader::Profile profile{};
    Shader::Pools pools;
    CompilerPool<Shader::Pools> compiler_pools{8};
    std::unique_ptr<AsyncCompiler> compiler, capture_compiler;
    std::vector<vk::UniquePipelineCache> worker_pipeline_caches;
    /// The cache a compiler worker builds with: its own, or the main one with the store on.
    vk::PipelineCache WorkerPipelineCache() const;
    void SaveDriverPipelineCache(bool force);
    bool worker_caches_seeded = false;
    /// gow3: GOW3_PARALLEL_WARMUP: WarmUp builds the cached pipelines on these threads.
    struct WarmupPool;
    WarmupPool* warmup_pool = nullptr;
    std::mutex warmup_results_mutex;
    std::vector<std::pair<GraphicsPipelineKey, std::unique_ptr<GraphicsPipeline>>> warmup_graphics;
    std::vector<std::pair<ComputePipelineKey, std::unique_ptr<ComputePipeline>>> warmup_compute;
    /// gow3: StartBackgroundWarmUp state; owned here, deleted by StopWarmUp.
    BackgroundWarmup* background = nullptr;
    tsl::robin_map<GraphicsPipelineKey, std::shared_ptr<AsyncGraphicsCompilation>> pending_graphics;
    bool pending_allowed = false;                              ///< GOW3_PARALLEL_PIPELINES
    std::shared_ptr<AsyncGraphicsCompilation> last_pending;    ///< for TakePendingBuild
    PendingBuilds pending_keepalive;
    /// gow3: background builds that failed (moved out of pending_graphics; never queued again).
    tsl::robin_map<GraphicsPipelineKey, std::shared_ptr<AsyncGraphicsCompilation>> failed_graphics;
    tsl::robin_map<size_t, std::unique_ptr<Program>> program_cache;
    std::vector<Program*> pending_programs;
    /// gow3: exclusive for program/permutation insertions, shared for worker lookups.
    std::shared_mutex programs_mutex;
    u64 prepared_hits = 0, prepared_misses = 0;
    const PreparedDraw* used_prepared = nullptr;
    tsl::robin_map<ComputePipelineKey, std::unique_ptr<ComputePipeline>> compute_pipelines;
    tsl::robin_map<GraphicsPipelineKey, std::unique_ptr<GraphicsPipeline>> graphics_pipelines;
    PipelineSelection sel{}; ///< GPU thread selection state
    ComputePipelineKey compute_key{};
    u32 num_new_pipelines{}; // new pipelines added to the cache since the game start

    // Only if Config::collectShadersForDebug()
    tsl::robin_map<vk::ShaderModule,
                   std::vector<std::variant<GraphicsPipelineKey, ComputePipelineKey>>>
        module_related_pipelines;
};

} // namespace Vulkan
