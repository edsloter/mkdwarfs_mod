// SPDX-License-Identifier: AGPL-3.0-only
//
// Copyright (C) 2026 Edward Sloter
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU Affero General Public License as published
// by the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU Affero General Public License for more details.
//
// You should have received a copy of the GNU Affero General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.

/* vim:set ts=2 sw=2 sts=2 et: */
/**
 * \author     Marcus Holland-Moritz (github@mhxnet.de)
 * \copyright  Copyright (c) Marcus Holland-Moritz
 *
 * This file is part of dwarfs.
 *
 * dwarfs is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * dwarfs is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with dwarfs.  If not, see <https://www.gnu.org/licenses/>.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <xxhash.h>

#include <dwarfs/compiler.h>
#include <dwarfs/compression_constraints.h>
#include <dwarfs/error.h>
#include <dwarfs/logger.h>
#include <dwarfs/malloc_byte_buffer.h>
#include <dwarfs/types.h>
#include <dwarfs/util.h>

#include <dwarfs/writer/segmenter.h>

#include <dwarfs/writer/internal/block_manager.h>
#include <dwarfs/writer/internal/cdc_chunker.h>
#include <dwarfs/writer/internal/chunkable.h>
#include <dwarfs/writer/internal/checkpoint_journal.h>
#include <dwarfs/writer/internal/global_dedup_index.h>
#include <dwarfs/writer/internal/global_dedup_segmenter.h>
#include <dwarfs/writer/internal/progress.h>

namespace dwarfs::writer::internal {

namespace {

/**
 * Global Dedup Segmenter Strategy
 *
 * In contrast to the "lookback" segmenter, which can only find duplicate
 * segments in a small, bounded window of recently written blocks, this
 * segmenter de-duplicates content-defined chunks across the *entire*
 * input data set:
 *
 * - Data is split into variable-size chunks using content-defined
 *   chunking (CDC) with a 64-bit gear hash. Chunk boundaries only depend
 *   on the content itself, so identical data always produces identical
 *   chunk boundaries, even if the data is shifted (e.g. by insertions or
 *   deletions in otherwise identical files).
 *
 * - For each chunk, a strong hash (XXH3-128) is computed and looked up
 *   in a global, never-expiring index. On a hit, only a reference to the
 *   already stored chunk is emitted. On a miss, the chunk is stored in
 *   the current block and its location is added to the index.
 *
 * - The index is shared between all category streams, which are processed
 *   sequentially when global de-duplication is enabled. This keeps the
 *   resulting images fully deterministic (reproducible builds) without
 *   requiring any coordination between concurrent workers.
 *
 * - When multi-pass mode is enabled (global_dedup_max_chunk_size > 0),
 *   the segmenter processes data hierarchically: first at the coarsest
 *   level (max), then re-chunks unmatched regions at each finer level
 *   (max/2, max/4, ..., min) in powers of two. Each level only processes
 *   byte ranges that were not matched at coarser levels, saving both
 *   CPU and memory for data that deduplicates at larger granularities.
 *
 * The produced images are fully compatible with the DwarFS format: they
 * only contain ordinary chunks referencing ranges of ordinary blocks.
 */

class global_dedup_progress : public progress::context {
 public:
  using status = progress::context::status;

  global_dedup_progress(std::string context, uint64_t total_size)
      : context_{std::move(context)}
      , bytes_total_{total_size} {}

  status get_status() const override {
    auto f = current_file.load();
    status st;
    st.color = termcolor::GREEN;
    st.context = context_;
    {
      auto ss = status_string_.load();
      if (ss) {
        st.status_string = *ss;
      }
    }
    if (f) {
      st.path.emplace(f.path_as_string());
    }
    uint64_t const bar_processed = pass_bytes_processed.load() > 0
                                       ? pass_bytes_processed.load()
                                       : bytes_processed.load();
    st.processed.emplace(bar_processed);
    st.total.emplace(bytes_total_);
    st.unit = "B";
    return st;
  }

  void set_level_info(std::string const& level_info) {
    status_string_.store(level_info);
  }

  // NOLINTBEGIN(cppcoreguidelines-non-private-member-variables-in-classes)
  dwarfs::internal::synchronized<const_file_handle> current_file{};
  std::atomic<uint64_t> bytes_processed{0};
  std::atomic<uint64_t> pass_bytes_processed{0};
  // NOLINTEND(cppcoreguidelines-non-private-member-variables-in-classes)

 private:
  std::string const context_;
  uint64_t const bytes_total_;
  dwarfs::internal::synchronized<std::optional<std::string>> status_string_;
};

struct global_dedup_stats {
  uint64_t chunks_total{0};
  uint64_t chunks_stored{0};
  uint64_t chunks_referenced{0};
  uint64_t bytes_stored{0};
  uint64_t bytes_referenced{0};
};

} // namespace

template <typename LoggerPolicy>
class global_dedup_segmenter_ final : public segmenter::impl {
 public:
  global_dedup_segmenter_(logger& lgr, progress& prog,
                          std::shared_ptr<block_manager> blkmgr,
                          segmenter::config const& cfg,
                          compression_constraints const& cc,
                          file_size_t total_size,
                          segmenter::block_ready_cb block_ready)
      : LOG_PROXY_INIT(lgr)
      , prog_{prog}
      , blkmgr_{std::move(blkmgr)}
      , cfg_{cfg}
      , block_ready_{std::move(block_ready)}
      , pctx_{prog.create_context<global_dedup_progress>(cfg.context,
                                                         total_size)}
      , block_capacity_{static_cast<size_t>(1) << cfg.block_size_bits}
      , params_{make_cdc_params(cfg.global_dedup_chunk_size,
                                cc.granularity.value_or(1), block_capacity_)}
      , index_{cfg.global_dedup_index} {
    DWARFS_CHECK(index_, "global dedup index not configured");
    DWARFS_CHECK(params_.max_size <= block_capacity_,
                 "CDC maximum chunk size must not exceed block size");

    // Build the multi-pass level table if max > min.
    if (cfg.global_dedup_max_chunk_size > cfg.global_dedup_chunk_size) {
      size_t level_target = cfg.global_dedup_max_chunk_size;
      while (level_target >= cfg.global_dedup_chunk_size) {
        levels_.push_back(
            make_cdc_params(level_target, cc.granularity.value_or(1),
                            block_capacity_));
        if (level_target == cfg.global_dedup_chunk_size) {
          break;
        }
        level_target /= 2;
      }
      // Ensure the finest level is always present.
      if (levels_.back().avg_size != params_.avg_size) {
        levels_.push_back(params_);
      }
    } else {
      levels_.push_back(params_);
    }

    scratch_.reserve(block_capacity_);
    block_.reserve(block_capacity_);

    if (levels_.size() > 1) {
      LOG_VERBOSE << cfg_.context << "global dedup multi-pass: "
                  << levels_.size() << " levels from "
                  << size_with_unit(levels_.front().avg_size) << " down to "
                  << size_with_unit(levels_.back().avg_size)
                  << ((cfg_.dedup_pipeline && cfg_.dedup_pipeline_multipass)
                          ? " (pipeline multipass enabled)"
                          : (cfg_.dedup_pipeline
                                 ? " (pipeline requested, using legacy multi-pass path)"
                                 : ""));
    } else {
      LOG_VERBOSE << cfg_.context << "global dedup using CDC with target "
                  << size_with_unit(params_.avg_size) << " ["
                  << size_with_unit(params_.min_size) << ", "
                  << size_with_unit(params_.max_size) << "]"
                  << (params_.granularity > 1
                          ? fmt::format(", {}-byte granularity",
                                        params_.granularity)
                          : std::string())
                  << (cfg_.dedup_pipeline ? " (pipeline enabled)" : "");
    }
  }

  void add_chunkable(chunkable& chkable) override {
    if (chkable.size() == 0) {
      return;
    }

    LOG_TRACE << cfg_.context << "adding " << chkable.description();

    pctx_->current_file.store(chkable.get_file());

    if (levels_.size() > 1) {
      if (cfg_.dedup_pipeline && cfg_.dedup_pipeline_multipass) {
        add_chunkable_multi_pass_pipelined(chkable);
      } else {
        add_chunkable_multi_pass(chkable);
      }
    } else {
      add_chunkable_single_pass(chkable);
    }
  }

  void finish() override {
    flush_block();

    if (stats_.chunks_total > 0) {
      LOG_VERBOSE << cfg_.context << "global dedup: "
                  << stats_.chunks_referenced << "/" << stats_.chunks_total
                  << " chunks deduplicated ("
                  << size_with_unit(stats_.bytes_referenced) << " saved, "
                  << size_with_unit(stats_.bytes_stored) << " stored), index "
                  << index_->size() << " entries (~"
                  << size_with_unit(index_->memory_usage()) << " RAM"
                  << (index_->spill_file_count() > 0
                          ? ", " + std::to_string(index_->spill_file_count()) +
                                " spill files (" +
                                size_with_unit(index_->spill_file_disk_bytes()) +
                                " on disk)"
                          : std::string())
                  << ", index lock find/insert "
                  << std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::nanoseconds(index_->find_lock_ns())).count()
                  << "/"
                  << std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::nanoseconds(index_->insert_lock_ns())).count()
                  << "ms)";
      if (pipeline_extents_ > 0) {
        LOG_VERBOSE << cfg_.context << "global dedup pipeline total: "
                    << pipeline_extents_ << " extents, spilled "
                    << size_with_unit(pipeline_spill_bytes_)
                    << ", probe hits/misses " << pipeline_probe_hits_ << "/"
                    << pipeline_probe_misses_ << ", queue wait "
                    << std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::nanoseconds(pipeline_queue_wait_ns_))
                           .count()
                    << "ms, commit "
                    << std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::nanoseconds(pipeline_commit_ns_))
                           .count()
                    << "ms, payload read "
                    << size_with_unit(pipeline_payload_read_bytes_);
      }
    }
  }

 private:
  void update_progress(uint64_t bytes) {
    prog_.total_bytes_read += bytes;
    pctx_->bytes_processed += bytes;
  }

  // =========================================================================
  // Single-pass path (backward compatible, identical to original)
  // =========================================================================

  void add_chunkable_single_pass(chunkable& chkable) {
    for (auto const& ext : chkable.extents()) {
      if (cfg_.enable_sparse_files && ext.kind() == extent_kind::hole) {
        chkable.add_hole(ext.size());
        continue;
      }

      if (ext.size() == 0) {
        continue;
      }

      if (params_.granularity > 1) {
        DWARFS_CHECK(ext.size() % params_.granularity == 0,
                     fmt::format("unexpected extent size {} for given "
                                 "granularity {}",
                                 ext.size(), params_.granularity));
      }

      if (ext.supports_raw_bytes()) {
        auto const raw = ext.raw_bytes();
        if (cfg_.dedup_staged_pipeline && cfg_.dedup_pipeline && cfg_.hash_worker_pool) {
          process_raw_extent_staged(chkable, raw);
        } else if (cfg_.dedup_pipeline && cfg_.hash_worker_pool) {
          process_raw_extent_pipelined(chkable, raw);
        } else if (cfg_.hash_worker_pool) {
          process_raw_extent_parallel(chkable, raw);
        } else {
          process_raw_extent(chkable, raw);
        }
        update_progress(raw.size());
      } else {
        process_queued_extent(chkable, ext);
        update_progress(ext.size());
      }
    }
  }

  void process_raw_extent(chunkable& chkable, std::span<std::byte const> data) {
    auto const p = reinterpret_cast<uint8_t const*>(data.data());
    auto const size = data.size();
    size_t start = 0;

    while (start < size) {
      cdc_hasher cdc;
      size_t len = size - start;
      size_t i = start;

      while (i < size) {
        cdc.update(p[i]);
        ++i;
        if (cdc_should_cut(params_, cdc.value(), i - start)) {
          len = i - start;
          break;
        }
      }

      handle_chunk(chkable, p + start, len);
      update_progress(len);
      start += len;
    }
  }

  void process_queued_extent(chunkable& chkable, file_extent const& ext) {
    cdc_hasher cdc;

    scratch_.clear();

    for (auto const& seg : ext.segments()) {
      for (auto b : seg.span<uint8_t>()) {
        cdc.update(b);
        scratch_.push_back(b);
        if (cdc_should_cut(params_, cdc.value(), scratch_.size())) {
          handle_chunk(chkable, scratch_.data(), scratch_.size());
          update_progress(scratch_.size());
          scratch_.clear();
          cdc.clear();
        }
      }
    }

    if (!scratch_.empty()) {
      handle_chunk(chkable, scratch_.data(), scratch_.size());
      update_progress(scratch_.size());
    }
  }

  // =========================================================================
  // Multi-pass path
  // =========================================================================

  void add_chunkable_multi_pass(chunkable& chkable) {
    for (auto const& ext : chkable.extents()) {
      if (cfg_.enable_sparse_files && ext.kind() == extent_kind::hole) {
        chkable.add_hole(ext.size());
        continue;
      }

      if (ext.size() == 0) {
        continue;
      }

      if (params_.granularity > 1) {
        DWARFS_CHECK(ext.size() % params_.granularity == 0,
                     fmt::format("unexpected extent size {} for given "
                                 "granularity {}",
                                 ext.size(), params_.granularity));
      }

      if (ext.supports_raw_bytes()) {
        auto const raw = ext.raw_bytes();
        process_raw_extent_multi_pass(chkable, raw);
        prog_.total_bytes_read += raw.size();
      } else {
        process_queued_extent_multi_pass(chkable, ext);
        prog_.total_bytes_read += ext.size();
      }
    }

    pctx_->set_level_info({});
  }

  void add_chunkable_multi_pass_pipelined(chunkable& chkable) {
    add_chunkable_multi_pass(chkable);
  }

  struct multipass_item {
    size_t offset{0};
    size_t len{0};
    uint64_t h0{0};
    uint64_t h1{0};
    std::optional<global_dedup_index::chunk_location> loc;
  };

  void multipass_hash_probe(std::vector<multipass_item>& batch,
                            uint8_t const* base) {
    if (batch.empty()) {
      return;
    }
    if (cfg_.hash_worker_pool) {
      for (size_t i = 0; i < batch.size(); ++i) {
        cfg_.hash_worker_pool->add_job([this, &batch, base, i]() {
          auto& it = batch[i];
          auto const h = XXH3_128bits(base + it.offset, it.len);
          it.h0 = h.low64;
          it.h1 = h.high64;
        });
      }
      cfg_.hash_worker_pool->wait();
      for (size_t i = 0; i < batch.size(); ++i) {
        cfg_.hash_worker_pool->add_job([this, &batch, i]() {
          auto& it = batch[i];
          it.loc = index_->find(global_dedup_index::key_type{it.h0, it.h1});
        });
      }
      cfg_.hash_worker_pool->wait();
    } else {
      for (auto& it : batch) {
        auto const h = XXH3_128bits(base + it.offset, it.len);
        it.h0 = h.low64;
        it.h1 = h.high64;
        it.loc = index_->find(global_dedup_index::key_type{it.h0, it.h1});
      }
    }
  }

  void multipass_collect_cuts(std::vector<multipass_item>& out,
                              uint8_t const* data, size_t base_offset,
                              size_t size, cdc_params const& lparams) {
    out.clear();
    size_t start = 0;
    while (start < size) {
      if (dwarfs::writer::internal::checkpoint_interrupt_requested.load()) {
        throw std::runtime_error("interrupted by user");
      }
      cdc_hasher cdc;
      size_t chunk_len = size - start; // hard cut at region boundary
      size_t i = start;
      while (i < size) {
        cdc.update(data[i]);
        ++i;
        if (cdc_should_cut(lparams, cdc.value(), i - start)) {
          chunk_len = i - start;
          break;
        }
      }
      multipass_item it;
      it.offset = base_offset + start;
      it.len = chunk_len;
      out.push_back(it);
      start += chunk_len;
    }
  }

  void process_region_at_level(chunkable& chkable, uint8_t const* base,
                               size_t base_offset, size_t size, size_t li) {
    auto const& lparams = levels_[li];
    bool const is_last = (li + 1 == levels_.size());

    std::vector<multipass_item> items;
    multipass_collect_cuts(items, base + base_offset, base_offset, size, lparams);

    auto const batch_limit =
        cfg_.hash_batch_bytes > 0 ? cfg_.hash_batch_bytes : (size_t{1} << 30);
    std::vector<multipass_item> batch;
    size_t batch_bytes = 0;

    auto flush_batch = [&]() {
      if (batch.empty()) {
        return;
      }
      multipass_hash_probe(batch, base);
      for (auto& it : batch) {
        if (it.loc) {
          commit_known_hit(chkable, *it.loc, it.len);
        } else if (is_last) {
          commit_known_miss(chkable, base + it.offset, it.len, it.h0, it.h1);
        } else {
          // Miss: re-chunk this byte range at the next finer level now,
          // so chunks are emitted in data order.
          process_region_at_level(chkable, base, it.offset, it.len, li + 1);
        }
      }
      batch.clear();
      batch_bytes = 0;
    };

    for (auto& it : items) {
      batch_bytes += it.len;
      batch.push_back(std::move(it));
      if (batch_bytes >= batch_limit) {
        flush_batch();
      }
    }
    flush_batch();
  }

  void process_raw_extent_multi_pass(chunkable& chkable,
                                     std::span<std::byte const> data) {
    auto const* const base = reinterpret_cast<uint8_t const*>(data.data());
    auto const total_size = data.size();
    if (total_size == 0) {
      return;
    }
    // The whole extent is processed with the coarsest level.  Chunks
    // that are not found in the global dedup index are re-chunked
    // recursively at finer levels, which keeps chunk emission in
    // data order.
    process_region_at_level(chkable, base, 0, total_size, 0);
  }

  void process_queued_extent_multi_pass(chunkable& chkable,
                                        file_extent const& ext) {
    // Buffer the entire extent into scratch_, then run multi-pass.
    scratch_.clear();
    for (auto const& seg : ext.segments()) {
      for (auto b : seg.span<uint8_t>()) {
        scratch_.push_back(b);
      }
    }

    if (scratch_.empty()) {
      return;
    }

    auto const* const base = scratch_.data();
    auto const total_size = scratch_.size();
    process_region_at_level(chkable, base, 0, total_size, 0);
  }

  // Process a contiguous byte region at the given multi-pass level.
  // =========================================================================
  // Shared block management
  // =========================================================================

  void handle_chunk(chunkable& chkable, uint8_t const* data, size_t len) {
    auto const hash = XXH3_128bits(data, len);
    return handle_chunk_with_hash(chkable, data, len, hash.low64, hash.high64);
  }

  void commit_known_hit(chunkable& chkable, global_dedup_index::chunk_location const& loc,
                        size_t len, bool count_checkpoint_bytes = false) {
    DWARFS_CHECK(loc.size == len,
                 "global dedup: chunk size mismatch for identical hash");
    ++stats_.chunks_total;
    chkable.add_chunk(loc.block, loc.offset, loc.size);
    ++prog_.chunk_count;
    prog_.saved_by_global_dedup += len;
    ++stats_.chunks_referenced;
    stats_.bytes_referenced += len;
    if (count_checkpoint_bytes) {
      bytes_since_checkpoint_ += len;
    }
    maybe_checkpoint();
  }

  void commit_known_miss(chunkable& chkable, uint8_t const* data, size_t len,
                         uint64_t lo, uint64_t hi) {
    ++stats_.chunks_total;
    bytes_since_checkpoint_ += len;

    global_dedup_index::key_type const key{lo, hi};

    if (block_.size() + len > block_capacity_ && block_.size() > 0) {
      flush_block();
    }

    if (!block_active_) {
      block_num_ = blkmgr_->get_logical_block();
      block_active_ = true;
    }

    auto const offset = block_.size();

    block_.append(data, len);

    chkable.add_chunk(block_num_, offset, len);
    ++prog_.chunk_count;
    prog_.filesystem_size += len;
    ++stats_.chunks_stored;
    stats_.bytes_stored += len;

    index_->insert(key,
                   global_dedup_index::chunk_location{
                       static_cast<uint32_t>(block_num_),
                       static_cast<uint32_t>(offset),
                       static_cast<uint32_t>(len)});

    if (block_.size() == block_capacity_) {
      flush_block();
    }

    maybe_checkpoint();
  }

  void handle_chunk_with_hash(chunkable& chkable, uint8_t const* data, size_t len,
                               uint64_t lo, uint64_t hi) {
    ++stats_.chunks_total;
    bytes_since_checkpoint_ += len;

    global_dedup_index::key_type const key{lo, hi};

    if (auto loc = index_->find(key)) {
      DWARFS_CHECK(loc->size == len,
                   "global dedup: chunk size mismatch for identical hash");
      chkable.add_chunk(loc->block, loc->offset, loc->size);
      ++prog_.chunk_count;
      prog_.saved_by_global_dedup += len;
      ++stats_.chunks_referenced;
      stats_.bytes_referenced += len;
      maybe_checkpoint();
      return;
    }

    if (block_.size() + len > block_capacity_ && block_.size() > 0) {
      flush_block();
    }

    if (!block_active_) {
      block_num_ = blkmgr_->get_logical_block();
      block_active_ = true;
    }

    auto const offset = block_.size();

    block_.append(data, len);

    chkable.add_chunk(block_num_, offset, len);
    ++prog_.chunk_count;
    prog_.filesystem_size += len;
    ++stats_.chunks_stored;
    stats_.bytes_stored += len;

    index_->insert(key,
                   global_dedup_index::chunk_location{
                       static_cast<uint32_t>(block_num_),
                       static_cast<uint32_t>(offset),
                       static_cast<uint32_t>(len)});

    if (block_.size() == block_capacity_) {
      flush_block();
    }

    maybe_checkpoint();
  }

  struct local_dedup_chunk {
    uint64_t lo{0};
    uint64_t hi{0};
    size_t size{0};
    size_t data_offset{0};
    uint8_t const* base{nullptr};
  };

  // =========================================================================
  // Pipelined parallel hashing / ordered de-duplication (gated by flag)
  // =========================================================================

  struct pipeline_record {
    uint64_t seq{0};
    uint64_t lo{0};
    uint64_t hi{0};
    uint32_t len{0};
    uint64_t payload_off{0};
    std::atomic<uint8_t> probe_state{0}; // 0=none,1=miss,2=hit
    std::atomic<uint8_t> payload_state{0}; // 0=none,1=ready,2=failed
    global_dedup_index::chunk_location probe_loc{};
    std::vector<uint8_t> payload;
  };

  void process_raw_extent_staged(chunkable& chkable,
                                 std::span<std::byte const> data) {
    auto const* const p = reinterpret_cast<uint8_t const*>(data.data());
    auto const size = data.size();
    if (size == 0) {
      return;
    }

    std::error_code spill_ec;
    std::filesystem::create_directories(cfg_.dedup_spill_dir, spill_ec);
    auto base = cfg_.dedup_spill_dir / ("staged-" + std::to_string(reinterpret_cast<uintptr_t>(&chkable)) + "-" + std::to_string(pipeline_spill_id_++));
    auto meta_path = base;
    meta_path += ".meta";
    auto payload_path = base;
    payload_path += ".data";

    std::fstream meta_w(meta_path, std::ios::out | std::ios::binary | std::ios::trunc);
    std::fstream payload_w(payload_path, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!meta_w.is_open() || !payload_w.is_open()) {
      std::filesystem::remove(meta_path, spill_ec);
      std::filesystem::remove(payload_path, spill_ec);
      process_raw_extent_pipelined(chkable, data);
      return;
    }

    auto remove_spill = [&]() {
      meta_w.close();
      payload_w.close();
      std::error_code ec;
      std::filesystem::remove(meta_path, ec);
      std::filesystem::remove(payload_path, ec);
    };

    // Stage 1: CDC collection + parallel hash, spill everything to disk.
    pctx_->set_level_info("staged 1/2: CDC collection");
    LOG_VERBOSE << cfg_.context << "global dedup staged 1/2: CDC collection + parallel hash + spill";
    uint64_t total_records = 0;
    uint64_t total_payload_bytes = 0;
    auto const batch_limit =
        cfg_.hash_batch_bytes > 0 ? cfg_.hash_batch_bytes : (size_t{1} << 30);

    size_t pos = 0;
    while (pos < size) {
      if (dwarfs::writer::internal::checkpoint_interrupt_requested.load()) {
        remove_spill();
        throw std::runtime_error("interrupted by user");
      }

      pctx_->set_level_info(fmt::format("staged 1/2: CDC collection ({}/{}, {} chunks)", size_with_unit(pos), size_with_unit(size), total_records));
      std::vector<std::pair<size_t, size_t>> refs;
      size_t batch_bytes = 0;
      size_t i = pos;
      while (i < size) {
        size_t len = size - i;
        if (params_.min_size == params_.max_size) {
          len = std::min(params_.max_size, size - i);
        } else {
          cdc_hasher cdc;
          size_t j = i;
          while (j < size) {
            cdc.update(p[j]);
            ++j;
            if (cdc_should_cut(params_, cdc.value(), j - i)) {
              len = j - i;
              break;
            }
          }
        }
        refs.emplace_back(i, len);
        batch_bytes += len;
        i += len;
        if (batch_bytes >= batch_limit) {
          break;
        }
      }

      pctx_->set_level_info(fmt::format("staged 1/2: parallel hash ({} chunks, {}/{}, {} total)", refs.size(), size_with_unit(pos), size_with_unit(size), total_records));
      std::vector<XXH128_hash_t> hashes(refs.size());
      for (size_t k = 0; k < refs.size(); ++k) {
        cfg_.hash_worker_pool->add_job([&hashes, &refs, p, k]() {
          hashes[k] = XXH3_128bits(p + refs[k].first, refs[k].second);
        });
      }
      cfg_.hash_worker_pool->wait();

      if (dwarfs::writer::internal::checkpoint_interrupt_requested.load()) {
        remove_spill();
        throw std::runtime_error("interrupted by user");
      }

      pctx_->set_level_info(fmt::format("staged 1/2: spilling CDC+hash to disk (0/{} chunks, {} total)", refs.size(), total_records));
      for (size_t k = 0; k < refs.size(); ++k) {
        auto const off = refs[k].first;
        auto const len = refs[k].second;
        auto const h = hashes[k];
        uint32_t const len32 = static_cast<uint32_t>(len);
        uint64_t const payload_off = total_payload_bytes;
        meta_w.write(reinterpret_cast<char const*>(&len32), sizeof(len32));
        meta_w.write(reinterpret_cast<char const*>(&h.low64), sizeof(h.low64));
        meta_w.write(reinterpret_cast<char const*>(&h.high64), sizeof(h.high64));
        meta_w.write(reinterpret_cast<char const*>(&payload_off), sizeof(payload_off));
        if (!meta_w.good()) {
          remove_spill();
          throw std::runtime_error("failed writing staged dedup metadata");
        }
        payload_w.write(reinterpret_cast<char const*>(p + off), static_cast<std::streamsize>(len));
        if (!payload_w.good()) {
          remove_spill();
          throw std::runtime_error("failed writing staged dedup payload");
        }
        total_payload_bytes += len;
        ++total_records;
        if ((k + 1) % 1000000 == 0 || k + 1 == refs.size()) {
          pctx_->set_level_info(fmt::format("staged 1/2: spilling CDC+hash to disk ({}/{} chunks, {} total)", k + 1, refs.size(), total_records));
        }
      }

      pos = i;
      update_progress(batch_bytes);
    }

    meta_w.flush();
    payload_w.flush();
    if (!meta_w.good() || !payload_w.good()) {
      remove_spill();
      throw std::runtime_error("failed flushing staged dedup spill files");
    }
    meta_w.close();
    payload_w.close();
    pctx_->set_level_info(fmt::format("staged 1/2 complete: {} chunks spilled ({})",
                                      total_records, size_with_unit(total_payload_bytes)));
    LOG_VERBOSE << cfg_.context << "global dedup staged 1/2 complete: " << total_records
                << " chunks, " << size_with_unit(total_payload_bytes) << " spilled; starting probe+commit";

    // Stage 2: parallel probe + ordered commit from spilled data.
    pctx_->set_level_info(fmt::format("staged 2/2: reading spilled records (0/{} chunks)", total_records));
    std::ifstream meta_r(meta_path, std::ios::binary);
    std::ifstream payload_r(payload_path, std::ios::binary);
    if (!meta_r.is_open() || !payload_r.is_open()) {
      remove_spill();
      throw std::runtime_error("failed reopening staged dedup spill files");
    }

    struct staged_rec {
      uint32_t len{0};
      uint64_t lo{0};
      uint64_t hi{0};
      uint64_t payload_off{0};
      std::optional<global_dedup_index::chunk_location> loc;
      std::vector<uint8_t> payload;
      bool need_payload{false};
    };

    uint64_t staged_done = 0;
    auto commit_batch = [&](std::vector<staged_rec>& batch) {
      if (batch.empty()) {
        return;
      }
      pctx_->set_level_info(fmt::format("staged 2/2: parallel probe ({}/{} chunks, batch {})",
                                        staged_done, total_records, batch.size()));
      for (size_t i = 0; i < batch.size(); ++i) {
        cfg_.hash_worker_pool->add_job([this, &batch, i]() {
          auto& r = batch[i];
          r.loc = index_->find(global_dedup_index::key_type{r.lo, r.hi});
          r.need_payload = !r.loc.has_value();
        });
      }
      cfg_.hash_worker_pool->wait();

      pctx_->set_level_info(fmt::format("staged 2/2: reading spilled payloads for misses ({}/{} chunks)", staged_done, total_records));
      // Read payloads for misses (sequential; avoids per-record file handle overhead)
      for (auto& r : batch) {
        if (!r.need_payload) {
          continue;
        }
        r.payload.resize(r.len);
        payload_r.seekg(static_cast<std::streamoff>(r.payload_off));
        payload_r.read(reinterpret_cast<char*>(r.payload.data()), static_cast<std::streamsize>(r.len));
        if (!payload_r.good()) {
          remove_spill();
          throw std::runtime_error("failed reading staged dedup payload");
        }
      }

      pctx_->set_level_info(fmt::format("staged 2/2: ordered commit ({}/{} chunks, batch {})",
                                        staged_done, total_records, batch.size()));
      for (auto& r : batch) {
        if (r.loc) {
          commit_known_hit(chkable, *r.loc, r.len);
        } else {
          commit_known_miss(chkable, r.payload.data(), r.len, r.lo, r.hi);
        }
        ++staged_done;
      }
      batch.clear();
    };

    std::vector<staged_rec> batch;
    batch.clear();
    size_t batch_bytes = 0;
    for (uint64_t n = 0; n < total_records; ++n) {
      if (dwarfs::writer::internal::checkpoint_interrupt_requested.load()) {
        remove_spill();
        throw std::runtime_error("interrupted by user");
      }
      staged_rec r;
      meta_r.read(reinterpret_cast<char*>(&r.len), sizeof(r.len));
      meta_r.read(reinterpret_cast<char*>(&r.lo), sizeof(r.lo));
      meta_r.read(reinterpret_cast<char*>(&r.hi), sizeof(r.hi));
      meta_r.read(reinterpret_cast<char*>(&r.payload_off), sizeof(r.payload_off));
      if (!meta_r.good()) {
        remove_spill();
        throw std::runtime_error("failed reading staged dedup metadata");
      }
      batch_bytes += r.len;
      batch.push_back(std::move(r));
      if ((n + 1) % 1000000 == 0) {
        pctx_->set_level_info(fmt::format("staged 2/2: reading spilled records ({}/{} chunks)", n + 1, total_records));
      }
      if (batch_bytes >= batch_limit) {
        commit_batch(batch);
        batch_bytes = 0;
      }
    }
    commit_batch(batch);

    remove_spill();

    LOG_VERBOSE << cfg_.context << "global dedup staged pipeline: "
                << total_records << " chunks, "
                << size_with_unit(total_payload_bytes) << " spilled payload";
  }

  void process_raw_extent_pipelined(chunkable& chkable,
                                    std::span<std::byte const> data) {
    auto const* const p = reinterpret_cast<uint8_t const*>(data.data());
    auto const size = data.size();
    if (size == 0) {
      return;
    }

    auto spill_path = cfg_.dedup_spill_dir / ("payload-" + std::to_string(reinterpret_cast<uintptr_t>(&chkable)) + "-" + std::to_string(pipeline_spill_id_++) + ".spill");
    std::error_code spill_ec;
    std::filesystem::create_directories(cfg_.dedup_spill_dir, spill_ec);
    std::fstream spill_w(spill_path, std::ios::out | std::ios::binary | std::ios::trunc);
    std::ifstream spill_r(spill_path, std::ios::binary);
    if (!spill_w.is_open() || !spill_r.is_open()) {
      spill_w.close();
      spill_r.close();
      std::filesystem::remove(spill_path, spill_ec);
      process_raw_extent_parallel(chkable, data);
      return;
    }

    std::mutex mtx;
    std::condition_variable cv_not_full;
    std::condition_variable cv_not_empty;
    std::deque<std::shared_ptr<pipeline_record>> q;
    std::mutex mtx2;
    std::condition_variable cv2_not_empty;
    std::deque<std::shared_ptr<pipeline_record>> q2;
    bool done = false;
    bool prep_done = false;
    bool failed = false;
    std::exception_ptr ep;
    size_t queued_bytes = 0;
    uint64_t next_seq = 0;
    size_t const max_queue_bytes = cfg_.dedup_queue_bytes > 0 ? cfg_.dedup_queue_bytes : (size_t{512} * 1024 * 1024);
    std::atomic<uint64_t> spill_bytes_written{0};
    std::atomic<uint64_t> probe_hits{0};
    std::atomic<uint64_t> probe_misses{0};
    std::atomic<uint64_t> queue_wait_ns{0};
    std::atomic<uint64_t> commit_ns{0};
    std::atomic<uint64_t> payload_read_bytes{0};


    auto prep_thread = std::thread([&]() {
      try {
        for (;;) {
          std::vector<std::shared_ptr<pipeline_record>> batch;
          {
            std::unique_lock lk(mtx);
            cv_not_empty.wait(lk, [&] { return done || !q.empty(); });
            if (q.empty()) {
              if (done) break;
              continue;
            }
            size_t drained_bytes = 0;
            while (!q.empty() && batch.size() < 4096 && drained_bytes < (size_t{16} * 1024 * 1024)) {
              auto r = q.front();
              q.pop_front();
              drained_bytes += r->len;
              if (queued_bytes >= r->len) {
                queued_bytes -= r->len;
              } else {
                queued_bytes = 0;
              }
              batch.push_back(std::move(r));
            }
            cv_not_full.notify_all();
          }

          // Prep phase: optimistic parallel recheck for probable misses.
          // Final authoritative check still happens in commit thread.
          auto const nworkers = std::max<size_t>(1, std::min<size_t>(
              cfg_.hash_worker_pool ? cfg_.hash_worker_pool->num_workers() : size_t{1},
              batch.size()));
          std::vector<std::thread> workers;
          workers.reserve(nworkers);
          auto const chunk_n = (batch.size() + nworkers - 1) / nworkers;
          for (size_t t = 0; t < nworkers; ++t) {
            auto const begin = t * chunk_n;
            auto const end = std::min(batch.size(), begin + chunk_n);
            if (begin >= end) break;
            workers.emplace_back([&, begin, end]() {
              for (size_t i = begin; i < end; ++i) {
                auto& r = *batch[i];
                if (r.probe_state.load(std::memory_order_acquire) == 2) {
                  continue;
                }
                if (auto loc = index_->find(global_dedup_index::key_type{r.lo, r.hi})) {
                  r.probe_loc = *loc;
                  r.probe_state.store(2, std::memory_order_release);
                }
              }
            });
          }
          for (auto& w : workers) {
            w.join();
          }

          {
            std::lock_guard lk(mtx2);
            for (auto& r : batch) {
              q2.push_back(std::move(r));
            }
          }
          cv2_not_empty.notify_all();
        }
      } catch (...) {
        std::lock_guard lk(mtx);
        if (!failed) {
          failed = true;
          ep = std::current_exception();
        }
        done = true;
        cv_not_full.notify_all();
      }
      {
        std::lock_guard lk(mtx2);
        prep_done = true;
      }
      cv2_not_empty.notify_all();
    });

    auto commit_thread = std::thread([&]() {
      try {
        std::vector<uint8_t> buf;
        for (;;) {
          std::shared_ptr<pipeline_record> rec;
          {
            std::unique_lock lk(mtx2);
            cv2_not_empty.wait(lk, [&] { return prep_done || !q2.empty(); });
            if (q2.empty()) {
              if (prep_done) break;
              continue;
            }
            rec = q2.front();
            q2.pop_front();
          }

          auto const tc0 = std::chrono::steady_clock::now();
          global_dedup_index::key_type const key{rec->lo, rec->hi};
          if (rec->probe_state.load(std::memory_order_acquire) == 2) {
            commit_known_hit(chkable, rec->probe_loc, rec->len, true);
            commit_ns.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - tc0).count()), std::memory_order_relaxed);
            continue;
          }

          // probable miss - final authoritative recheck under commit (insert path is serialized here)
          if (auto loc = index_->find(key)) {
            commit_known_hit(chkable, *loc, rec->len, true);
            commit_ns.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - tc0).count()), std::memory_order_relaxed);
            continue;
          }

          if (rec->payload_state.load(std::memory_order_acquire) == 1) {
            commit_known_miss(chkable, rec->payload.data(), rec->len, rec->lo, rec->hi);
            rec->payload.clear();
            rec->payload.shrink_to_fit();
          } else {
            buf.resize(rec->len);
            spill_r.clear();
            spill_r.seekg(static_cast<std::streamoff>(rec->payload_off));
            spill_r.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(rec->len));
            if (!spill_r) {
              throw std::runtime_error("failed to read dedup spill payload");
            }
            payload_read_bytes.fetch_add(rec->len, std::memory_order_relaxed);
            commit_known_miss(chkable, buf.data(), rec->len, rec->lo, rec->hi);
          }
          commit_ns.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - tc0).count()), std::memory_order_relaxed);
        }
      } catch (...) {
        std::lock_guard lk(mtx);
        if (!failed) {
          failed = true;
          ep = std::current_exception();
        }
        done = true;
        cv_not_full.notify_all();
        cv_not_empty.notify_all();
      }
      {
        std::lock_guard lk(mtx2);
        prep_done = true;
      }
      cv2_not_empty.notify_all();
    });

    auto enqueue_records = [&](std::vector<std::shared_ptr<pipeline_record>>& recs, std::vector<uint8_t> const& payloads) {
      uint64_t base_off = 0;
      if (!payloads.empty()) {
        std::lock_guard lk(mtx);
        spill_w.clear();
        spill_w.seekp(0, std::ios::end);
        base_off = static_cast<uint64_t>(spill_w.tellp());
        spill_w.write(reinterpret_cast<char const*>(payloads.data()), static_cast<std::streamsize>(payloads.size()));
        if (!spill_w) {
          throw std::runtime_error("failed to write dedup spill payload");
        }
        spill_w.flush();
        spill_bytes_written.fetch_add(payloads.size(), std::memory_order_relaxed);
      }

      size_t off = 0;
      for (auto& r : recs) {
        if (r->probe_state.load(std::memory_order_acquire) == 2) {
          r->payload_off = 0;
          continue;
        }
        r->payload_off = base_off + off;
        off += r->len;
      }

      std::unique_lock lk(mtx);
      for (auto& r : recs) {
        auto const tw0 = std::chrono::steady_clock::now();
        cv_not_full.wait(lk, [&] { return failed || queued_bytes + r->len <= max_queue_bytes || q.empty(); });
        queue_wait_ns.fetch_add(
            static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now() - tw0)
                                      .count()),
            std::memory_order_relaxed);
        if (failed) {
          if (ep) std::rethrow_exception(ep);
          throw std::runtime_error("dedup pipeline commit failed");
        }
        queued_bytes += r->len;
        q.push_back(r);
        cv_not_empty.notify_one();
      }
    };

    try {
      size_t pos = 0;
      size_t const batch_limit = cfg_.hash_batch_bytes > 0 ? cfg_.hash_batch_bytes : (size_t{1} << 30);

      while (pos < size) {
        if (dwarfs::writer::internal::checkpoint_interrupt_requested.load()) {
          throw std::runtime_error("interrupted by user");
        }

        std::vector<std::pair<size_t, size_t>> refs;
        size_t batch_bytes = 0;
        size_t i = pos;
        while (i < size) {
          size_t len = size - i;
          if (params_.min_size == params_.max_size) {
            len = std::min(params_.max_size, size - i);
          } else {
            cdc_hasher cdc;
            size_t j = i;
            while (j < size) {
              cdc.update(p[j]);
              ++j;
              if (cdc_should_cut(params_, cdc.value(), j - i)) {
                len = j - i;
                break;
              }
            }
          }
          refs.emplace_back(i, len);
          batch_bytes += len;
          i += len;
          if (batch_bytes >= batch_limit) {
            break;
          }
        }

        std::vector<XXH128_hash_t> hashes(refs.size());
        for (size_t k = 0; k < refs.size(); ++k) {
          cfg_.hash_worker_pool->add_job([this, &hashes, &refs, p, k] mutable {
            hashes[k] = XXH3_128bits(p + refs[k].first, refs[k].second);
          });
        }
        cfg_.hash_worker_pool->wait();

        std::vector<std::shared_ptr<pipeline_record>> recs;
        recs.reserve(refs.size());
        for (size_t k = 0; k < refs.size(); ++k) {
          auto const len = refs[k].second;
          auto const h = hashes[k];
          auto r = std::make_shared<pipeline_record>();
          r->seq = next_seq++;
          r->lo = h.low64;
          r->hi = h.high64;
          r->len = static_cast<uint32_t>(len);
          recs.push_back(std::move(r));
        }

        // Parallel probe (read-only)
        for (size_t k = 0; k < recs.size(); ++k) {
          cfg_.hash_worker_pool->add_job([this, &recs, k]() {
            auto& r = *recs[k];
            if (auto loc = index_->find(global_dedup_index::key_type{r.lo, r.hi})) {
              r.probe_loc = *loc;
              r.probe_state.store(2, std::memory_order_release);
            } else {
              r.probe_state.store(1, std::memory_order_release);
            }
          });
        }
        cfg_.hash_worker_pool->wait();

        // Parallel miss-payload prep (two-phase: prep here, ordered apply in commit thread)
        for (size_t k = 0; k < recs.size(); ++k) {
          if (recs[k]->probe_state.load(std::memory_order_acquire) == 2) {
            continue;
          }
          cfg_.hash_worker_pool->add_job([&recs, &refs, p, k]() {
            auto& r = *recs[k];
            auto const off = refs[k].first;
            auto const len = refs[k].second;
            r.payload.assign(p + off, p + off + len);
            r.payload_state.store(1, std::memory_order_release);
          });
        }
        cfg_.hash_worker_pool->wait();

        std::vector<uint8_t> payloads; // no spill payload needed when payload_state==1
        {
          std::lock_guard lk(mtx);
          if (failed) {
            if (ep) std::rethrow_exception(ep);
            throw std::runtime_error("dedup pipeline commit failed");
          }
        }

        enqueue_records(recs, payloads);
        pos = i;
      }
    } catch (...) {
      {
        std::lock_guard lk(mtx);
        failed = true;
        if (!ep) ep = std::current_exception();
        done = true;
      }
      cv_not_empty.notify_all();
      cv_not_full.notify_all();
      if (prep_thread.joinable()) prep_thread.join();
      if (commit_thread.joinable()) commit_thread.join();
      spill_w.close();
      spill_r.close();
      std::filesystem::remove(spill_path, spill_ec);
      throw;
    }

    {
      std::lock_guard lk(mtx);
      done = true;
    }
    cv_not_empty.notify_all();
    if (prep_thread.joinable()) prep_thread.join();
    if (commit_thread.joinable()) commit_thread.join();
    spill_w.close();
    spill_r.close();
    std::filesystem::remove(spill_path, spill_ec);

    {
      std::lock_guard lk(mtx);
      if (failed) {
        if (ep) std::rethrow_exception(ep);
        throw std::runtime_error("dedup pipeline commit failed");
      }
    }

    pipeline_spill_bytes_ += spill_bytes_written.load();
    pipeline_probe_hits_ += probe_hits.load();
    pipeline_probe_misses_ += probe_misses.load();
    pipeline_queue_wait_ns_ += queue_wait_ns.load();
    pipeline_commit_ns_ += commit_ns.load();
    pipeline_payload_read_bytes_ += payload_read_bytes.load();
    ++pipeline_extents_;

    LOG_VERBOSE << cfg_.context << "global dedup pipeline: spilled "
                << size_with_unit(spill_bytes_written.load())
                << ", probe hits/misses " << probe_hits.load() << "/"
                << probe_misses.load() << ", queue limit "
                << size_with_unit(max_queue_bytes)
                << ", queue wait "
                << std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::nanoseconds(queue_wait_ns.load()))
                       .count()
                << "ms, commit "
                << std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::nanoseconds(commit_ns.load()))
                       .count()
                << "ms, payload read "
                << size_with_unit(payload_read_bytes.load());
  }

  // =========================================================================
  // Batched parallel hashing / ordered de-duplication
  // =========================================================================

  void add_chunkables(
      std::vector<std::unique_ptr<internal::chunkable>>& batch) override {
    if (levels_.size() > 1) {
      // Multi-pass processing resolves finer levels only for regions that
      // remained unmatched after coarser levels; this has to stay serial
      // within the ordered stream, so fall back to the streaming path.
      for (auto& c : batch) {
        add_chunkable(*c);
      }
      return;
    }

    if (!cfg_.hash_worker_pool) {
      // Parallel hashing is optional; without a worker pool we simply
      // process the batch serially.
      for (auto& c : batch) {
        add_chunkable(*c);
      }
      return;
    }

    process_batch(batch);
  }

  size_t estimated_parallel_chunk_bytes(chunkable& chkable) const {
    size_t chunks = 0;
    for (auto const& ext : chkable.extents()) {
      if (cfg_.enable_sparse_files && ext.kind() == extent_kind::hole) {
        continue;
      }
      if (ext.size() == 0 || !ext.supports_raw_bytes()) {
        continue;
      }
      size_t const min_chunk = params_.min_size > 0 ? params_.min_size : 1;
      chunks += static_cast<size_t>(ext.size()) / min_chunk + 1;
    }
    return chunks * sizeof(local_dedup_chunk);
  }

  void process_raw_extent_parallel(chunkable& chkable,
                                   std::span<std::byte const> data) {
    auto const* const p = reinterpret_cast<uint8_t const*>(data.data());
    auto const size = data.size();

    size_t pos = 0;
    size_t const batch_limit =
        cfg_.hash_batch_bytes > 0 ? cfg_.hash_batch_bytes : (size_t{1} << 30);

    while (pos < size) {
      if (dwarfs::writer::internal::checkpoint_interrupt_requested.load()) {
        throw std::runtime_error("interrupted by user");
      }
      std::vector<std::pair<size_t, size_t>> refs;
      size_t batch_bytes = 0;
      size_t i = pos;

      while (i < size) {
        size_t len = size - i;
        if (params_.min_size == params_.max_size) {
          len = std::min(params_.max_size, size - i);
        } else {
          cdc_hasher cdc;
          size_t j = i;
          while (j < size) {
            cdc.update(p[j]);
            ++j;
            if (cdc_should_cut(params_, cdc.value(), j - i)) {
              len = j - i;
              break;
            }
          }
        }
        refs.emplace_back(i, len);
        batch_bytes += len;
        i += len;
        if (batch_bytes >= batch_limit) {
          break;
        }
      }

      std::vector<XXH128_hash_t> hashes(refs.size());
      for (size_t k = 0; k < refs.size(); ++k) {
        cfg_.hash_worker_pool->add_job([this, &hashes, &refs, p, k] mutable {
          hashes[k] = XXH3_128bits(p + refs[k].first, refs[k].second);
        });
      }
      cfg_.hash_worker_pool->wait();

      for (size_t k = 0; k < refs.size(); ++k) {
        auto const off = refs[k].first;
        auto const len = refs[k].second;
        auto const h = hashes[k];
        handle_chunk_with_hash(chkable, p + off, len, h.low64, h.high64);
      }

      update_progress(batch_bytes);
      pos = i;
    }
  }

  void process_batch(
      std::vector<std::unique_ptr<internal::chunkable>>& batch) {
    if (batch.empty()) {
      return;
    }

    for (auto& up : batch) {
      if (!up) {
        continue;
      }

      auto& chkable = *up;

      if (!chunkable_is_hashable(chkable)) {
        add_chunkable(chkable);
        up.reset();
        continue;
      }

      bool has_queued = false;
      for (auto const& ext : chkable.extents()) {
        if (cfg_.enable_sparse_files && ext.kind() == extent_kind::hole) {
          has_queued = true;
          break;
        }
        if (ext.size() == 0) {
          continue;
        }
        if (!ext.supports_raw_bytes()) {
          has_queued = true;
          break;
        }
      }

      if (has_queued) {
        add_chunkable(chkable);
        up.reset();
        continue;
      }

      for (auto const& ext : chkable.extents()) {
        if (cfg_.enable_sparse_files && ext.kind() == extent_kind::hole) {
          chkable.add_hole(ext.size());
          continue;
        }
        if (ext.size() == 0) {
          continue;
        }
        if (cfg_.dedup_pipeline && cfg_.hash_worker_pool) {
          process_raw_extent_pipelined(chkable, ext.raw_bytes());
        } else if (cfg_.hash_worker_pool) {
          process_raw_extent_parallel(chkable, ext.raw_bytes());
        } else {
          process_raw_extent(chkable, ext.raw_bytes());
        }
        update_progress(ext.size());
      }

      up.reset();
    }

    batch.clear();
  }

  bool chunkable_is_hashable(internal::chunkable& chkable) {
    for (auto const& ext : chkable.extents()) {
      if (cfg_.enable_sparse_files && ext.kind() == extent_kind::hole) {
        return false;
      }
      if (ext.size() == 0) {
        continue;
      }
      if (!ext.supports_raw_bytes()) {
        return false;
      }
    }
    return true;
  }

  std::vector<local_dedup_chunk> hash_chunkable(internal::chunkable& chkable) {
    std::vector<local_dedup_chunk> out;
    for (auto const& ext : chkable.extents()) {
      if (cfg_.enable_sparse_files && ext.kind() == extent_kind::hole) {
        continue;
      }
      if (ext.size() == 0) {
        continue;
      }
      if (params_.granularity > 1) {
        DWARFS_CHECK(ext.size() % params_.granularity == 0,
                     fmt::format("unexpected extent size {} for given granularity {}",
                                 ext.size(), params_.granularity));
      }
      if (!ext.supports_raw_bytes()) {
        continue;
      }
      auto const raw = ext.raw_bytes();
      auto const p = reinterpret_cast<uint8_t const*>(raw.data());
      auto const size = raw.size();
      size_t start = 0;
      while (start < size) {
        cdc_hasher cdc;
        size_t len = size - start;
        size_t i = start;
        while (i < size) {
          cdc.update(p[i]);
          ++i;
          if (cdc_should_cut(params_, cdc.value(), i - start)) {
            len = i - start;
            break;
          }
        }
        auto const hash = XXH3_128bits(p + start, len);
        out.push_back(local_dedup_chunk{hash.low64, hash.high64, len, start, p});
        start += len;
      }
    }
    return out;
  }

  // Perform a durable checkpoint if enough input has been processed since the
  // last one. Only called at chunk boundaries, so there is no partial CDC
  // state to carry over: we flush the current block, wait for the writer to
  // drain, and then advance the dedup index's durable offset. Resuming simply
  // replays Phase 2 from the start; everything up to the durable offset is a
  // dedup hit and is therefore neither recompressed nor rewritten.
  void maybe_checkpoint() {
    if (dwarfs::writer::internal::checkpoint_interrupt_requested.load()) {
      if (cfg_.checkpoint.enabled()) {
        flush_block();
        if (cfg_.checkpoint.drain_cb) {
          cfg_.checkpoint.drain_cb();
        }
        auto const off = index_->capture_log_offset();
        index_->set_durable_offset(off);
        cfg_.checkpoint.commit_cb(off);
        bytes_since_checkpoint_ = 0;
      }
      throw std::runtime_error("interrupted by user");
    }

    if (!cfg_.checkpoint.enabled() ||
        bytes_since_checkpoint_ < cfg_.checkpoint.interval_bytes) {
      return;
    }

    flush_block();

    if (cfg_.checkpoint.drain_cb) {
      cfg_.checkpoint.drain_cb();
    }

    auto const off = index_->capture_log_offset();
    index_->set_durable_offset(off);

    cfg_.checkpoint.commit_cb(off);

    bytes_since_checkpoint_ = 0;
  }

  void flush_block() {
    if (block_active_) {
      DWARFS_CHECK(!block_.empty(), "global dedup: unexpected empty block");
      // The block data is shared with the writer, which may still be
      // compressing it asynchronously. Never touch the buffer again;
      // instead, use a fresh buffer for the next block.
      block_ready_(block_.share(), block_num_);
      ++prog_.block_count;
      block_ = malloc_byte_buffer::create_reserve(block_capacity_);
      block_active_ = false;
    }
  }

  LOG_PROXY_DECL(LoggerPolicy);
  progress& prog_;
  std::shared_ptr<block_manager> blkmgr_;
  segmenter::config const cfg_;
  segmenter::block_ready_cb block_ready_;
  std::shared_ptr<global_dedup_progress> pctx_;

  size_t const block_capacity_;
  cdc_params const params_;
  std::shared_ptr<global_dedup_index> index_;

  // Multi-pass levels, ordered coarsest to finest.
  // When levels_.size() == 1, single-pass (backward compatible).
  std::vector<cdc_params> levels_;

  mutable_byte_buffer block_ = malloc_byte_buffer::create();
  std::vector<uint8_t> scratch_;

  size_t block_num_{0};
  bool block_active_{false};
  uint64_t bytes_since_checkpoint_{0};

  global_dedup_stats stats_;
  uint64_t pipeline_spill_id_{0};
  uint64_t pipeline_spill_bytes_{0};
  uint64_t pipeline_probe_hits_{0};
  uint64_t pipeline_probe_misses_{0};
  uint64_t pipeline_queue_wait_ns_{0};
  uint64_t pipeline_commit_ns_{0};
  uint64_t pipeline_payload_read_bytes_{0};
  uint64_t pipeline_extents_{0};
};

std::unique_ptr<segmenter::impl>
create_global_dedup_segmenter(logger& lgr, progress& prog,
                              std::shared_ptr<block_manager> blkmgr,
                              segmenter::config const& cfg,
                              compression_constraints const& cc,
                              file_size_t total_size,
                              segmenter::block_ready_cb block_ready) {
  return make_unique_logging_object<segmenter::impl, global_dedup_segmenter_,
                                    hot_path_logger_policy>(
      lgr, prog, std::move(blkmgr), cfg, cc, total_size,
      std::move(block_ready));
}

} // namespace dwarfs::writer::internal
