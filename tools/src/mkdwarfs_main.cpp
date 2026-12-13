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
#include <array>
#include <bit>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#ifdef _WIN32
#include <io.h>
#endif

#include <boost/algorithm/string/join.hpp>
#include <boost/program_options.hpp>

#include <fmt/format.h>
#include <fmt/ostream.h>
#if FMT_VERSION >= 110000
#include <fmt/ranges.h>
#endif

#include <range/v3/view/enumerate.hpp>
#include <range/v3/view/map.hpp>

#include <dwarfs/binary_literals.h>
#include <dwarfs/block_compressor.h>
#include <dwarfs/block_compressor_parser.h>
#include <dwarfs/checksum.h>
#include <dwarfs/compiler.h>
#include <dwarfs/compressor_registry.h>
#include <dwarfs/config.h>
#include <dwarfs/conv.h>
#include <dwarfs/decompressor_registry.h>
#include <dwarfs/error.h>
#include <dwarfs/file_access.h>
#include <dwarfs/filesystem_digests.h>
#include <dwarfs/fs_source_os.h>
#include <dwarfs/superblock_editor.h>
#include <dwarfs/integral_value_parser.h>
#include <dwarfs/logger.h>
#include <dwarfs/match.h>
#include <dwarfs/os_access.h>
#include <dwarfs/reader/compute_fs_digests.h>
#include <dwarfs/reader/filesystem_options.h>
#include <dwarfs/reader/filesystem_v2.h>
#include <dwarfs/container/sorted_array_map.h>
#include <dwarfs/string.h>
#include <dwarfs/terminal.h>
#include <dwarfs/thread_pool.h>
#include <dwarfs/tool/iolayer.h>
#include <dwarfs/tool/program_options_helpers.h>
#include <dwarfs/tool/sysinfo.h>
#include <dwarfs/tool/tool.h>
#include <dwarfs/util.h>
#include <dwarfs/utility/rewrite_filesystem.h>
#include <dwarfs/utility/rewrite_options.h>
#include <dwarfs/writer/categorizer.h>
#include <dwarfs/writer/category_parser.h>
#include <dwarfs/writer/console_writer.h>
#include <dwarfs/writer/entry_interface.h>
#include <dwarfs/writer/filesystem_block_category_resolver.h>
#include <dwarfs/writer/filesystem_writer.h>
#include <dwarfs/writer/filesystem_writer_options.h>
#include <dwarfs/writer/filter_debug.h>
#include <dwarfs/writer/fragment_order_parser.h>
#include <dwarfs/writer/input_entry_reader.h>
#include <dwarfs/writer/rule_based_entry_filter.h>
#include <dwarfs/writer/scanner.h>
#include <dwarfs/writer/scanner_options.h>
#include <dwarfs/writer/internal/checkpoint_journal.h>
#include <dwarfs/writer/segmenter_factory.h>
#include <dwarfs/writer/writer_progress.h>
#include <dwarfs_tool_main.h>
#include <dwarfs_tool_manpage.h>

namespace po = boost::program_options;

namespace dwarfs::tool {

namespace {

using namespace std::string_view_literals;
using namespace dwarfs::binary_literals;

constexpr auto kProgressModeNone = "none"sv;
constexpr auto kProgressModeSimple = "simple"sv;
constexpr auto kProgressModeAscii = "ascii"sv;
constexpr auto kProgressModeUnicode = "unicode"sv;

constexpr container::sorted_array_map progress_modes{
    std::pair{kProgressModeNone, writer::console_writer::NONE},
    std::pair{kProgressModeSimple, writer::console_writer::SIMPLE},
    std::pair{kProgressModeAscii, writer::console_writer::ASCII},
    std::pair{kProgressModeUnicode, writer::console_writer::UNICODE},
};

constexpr container::sorted_array_map debug_filter_modes{
    std::pair{"included"sv, writer::debug_filter_mode::INCLUDED},
    std::pair{"included-files"sv, writer::debug_filter_mode::INCLUDED_FILES},
    std::pair{"excluded"sv, writer::debug_filter_mode::EXCLUDED},
    std::pair{"excluded-files"sv, writer::debug_filter_mode::EXCLUDED_FILES},
    std::pair{"files"sv, writer::debug_filter_mode::FILES},
    std::pair{"all"sv, writer::debug_filter_mode::ALL},
};

// Replace `to` with `from`, overwriting any existing file. Kept non-throwing
// so callers can report the error through the normal logging path.
void replace_file_atomically(iolayer const& iol, std::filesystem::path const& from,
                            std::filesystem::path const& to,
                            std::error_code& ec) {
  iol.file->rename(from, to, ec);
}

constexpr size_t min_block_size_bits{10};
constexpr size_t max_block_size_bits{30};

struct level_defaults {
  unsigned block_size_bits;
  std::string_view data_compression;
  std::string_view schema_history_compression;
  std::string_view metadata_compression;
  unsigned window_size;
  unsigned window_step;
  std::string_view order;
};

#if defined(DWARFS_HAVE_LIBLZ4)
#define ALG_DATA_1 "lz4"
#define ALG_DATA_2 "lz4hc:level=9"
#define ALG_DATA_3 "lz4hc:level=9"
#elif defined(DWARFS_HAVE_LIBZSTD)
#define ALG_DATA_1 "zstd:level=1"
#define ALG_DATA_2 "zstd:level=4"
#define ALG_DATA_3 "zstd:level=7"
#elif defined(DWARFS_HAVE_LIBLZMA)
#define ALG_DATA_1 "lzma:level=1"
#define ALG_DATA_2 "lzma:level=2"
#define ALG_DATA_3 "lzma:level=3"
#else
#define ALG_DATA_1 "null"
#define ALG_DATA_2 "null"
#define ALG_DATA_3 "null"
#endif

#if defined(DWARFS_HAVE_LIBZSTD)
#define ALG_DATA_4 "zstd:level=11"
#define ALG_DATA_5 "zstd:level=19"
#define ALG_DATA_6 "zstd:level=22"
#define ALG_DATA_7 "zstd:level=22"
#elif defined(DWARFS_HAVE_LIBLZMA)
#define ALG_DATA_4 "lzma:level=3"
#define ALG_DATA_5 "lzma:level=4"
#define ALG_DATA_6 "lzma:level=5"
#define ALG_DATA_7 "lzma:level=8"
#elif defined(DWARFS_HAVE_LIBLZ4)
#define ALG_DATA_4 "lz4hc:level=9"
#define ALG_DATA_5 "lz4hc:level=9"
#define ALG_DATA_6 "lz4hc:level=9"
#define ALG_DATA_7 "lz4hc:level=9"
#else
#define ALG_DATA_4 "null"
#define ALG_DATA_5 "null"
#define ALG_DATA_6 "null"
#define ALG_DATA_7 "null"
#endif

#if defined(DWARFS_HAVE_LIBLZMA)
#define ALG_DATA_8 "lzma:level=9"
#define ALG_DATA_9 "lzma:level=9"
#elif defined(DWARFS_HAVE_LIBZSTD)
#define ALG_DATA_8 "zstd:level=22"
#define ALG_DATA_9 "zstd:level=22"
#elif defined(DWARFS_HAVE_LIBLZ4)
#define ALG_DATA_8 "lz4hc:level=9"
#define ALG_DATA_9 "lz4hc:level=9"
#else
#define ALG_DATA_8 "null"
#define ALG_DATA_9 "null"
#endif

#if defined(DWARFS_HAVE_LIBZSTD)
#define ALG_SCHEMA "zstd:level=16"
#elif defined(DWARFS_HAVE_LIBLZMA)
#define ALG_SCHEMA "lzma:level=4"
#elif defined(DWARFS_HAVE_LIBLZ4)
#define ALG_SCHEMA "lz4hc:level=9"
#else
#define ALG_SCHEMA "null"
#endif

#if defined(DWARFS_HAVE_LIBZSTD)
#define ALG_METADATA_7 "zstd:level=22"
#elif defined(DWARFS_HAVE_LIBLZMA)
#define ALG_METADATA_7 "lzma:level=9"
#elif defined(DWARFS_HAVE_LIBLZ4)
#define ALG_METADATA_7 "lz4hc:level=9"
#else
#define ALG_METADATA_7 "null"
#endif

#if defined(DWARFS_HAVE_LIBLZMA)
#define ALG_METADATA_9 "lzma:level=9"
#elif defined(DWARFS_HAVE_LIBZSTD)
#define ALG_METADATA_9 "zstd:level=22"
#elif defined(DWARFS_HAVE_LIBLZ4)
#define ALG_METADATA_9 "lz4hc:level=9"
#else
#define ALG_METADATA_9 "null"
#endif

constexpr std::array<level_defaults, 10> levels{{
    // clang-format off
    /* 0 */ {20, "null",     "null"    , "null",          0, 0, "none"},
    /* 1 */ {20, ALG_DATA_1, ALG_SCHEMA, "null",          0, 0, "path"},
    /* 2 */ {20, ALG_DATA_2, ALG_SCHEMA, "null",          0, 0, "path"},
    /* 3 */ {21, ALG_DATA_3, ALG_SCHEMA, "null",         12, 1, "similarity"},
    /* 4 */ {22, ALG_DATA_4, ALG_SCHEMA, "null",         12, 2, "similarity"},
    /* 5 */ {23, ALG_DATA_5, ALG_SCHEMA, "null",         12, 2, "similarity"},
    /* 6 */ {24, ALG_DATA_6, ALG_SCHEMA, "null",         12, 3, "nilsimsa"},
    /* 7 */ {24, ALG_DATA_7, ALG_SCHEMA, ALG_METADATA_7, 12, 3, "nilsimsa"},
    /* 8 */ {24, ALG_DATA_8, ALG_SCHEMA, ALG_METADATA_9, 12, 4, "nilsimsa"},
    /* 9 */ {26, ALG_DATA_9, ALG_SCHEMA, ALG_METADATA_9, 12, 4, "nilsimsa"},
    // clang-format on
}};

using categorize_defaults_type =
    std::unordered_map<std::string, std::vector<std::string>>;

categorize_defaults_type const& categorize_defaults_common() {
  static categorize_defaults_type const defaults{
      // clang-format off
      {"--compression", {"incompressible::null"}},
      // clang-format on
  };

  return defaults;
}

categorize_defaults_type const& categorize_defaults_level(unsigned level) {
  static categorize_defaults_type const defaults_off;

  static categorize_defaults_type const defaults_fast{
      // clang-format off
      {"--order",       {"pcmaudio/waveform::revpath", "fits/image::revpath"}},
      {"--window-size", {"pcmaudio/waveform::0", "fits/image::0"}},
      {"--compression", {
#ifdef DWARFS_HAVE_FLAC
                         "pcmaudio/waveform::flac:level=3",
#else
                         "pcmaudio/waveform::zstd:level=3",
#endif
#ifdef DWARFS_HAVE_RICEPP
                         "fits/image::ricepp",
#else
                         "fits/image::zstd:level=3",
#endif
                        }},
      // clang-format on
  };

  static categorize_defaults_type const defaults_medium{
      // clang-format off
      {"--order",       {"pcmaudio/waveform::revpath", "fits/image::revpath"}},
      {"--window-size", {"pcmaudio/waveform::20", "fits/image::0"}},
      {"--compression", {
#ifdef DWARFS_HAVE_FLAC
                         "pcmaudio/waveform::flac:level=5",
#else
                         "pcmaudio/waveform::zstd:level=5",
#endif
#ifdef DWARFS_HAVE_RICEPP
                         "fits/image::ricepp",
#else
                         "fits/image::zstd:level=5",
#endif
                        }},
      // clang-format on
  };

  static categorize_defaults_type const defaults_slow{
      // clang-format off
      {"--order",       {"fits/image::revpath"}},
      {"--window-size", {"pcmaudio/waveform::16", "fits/image::0"}},
      {"--compression", {
#ifdef DWARFS_HAVE_FLAC
                         "pcmaudio/waveform::flac:level=8",
#else
                         "pcmaudio/waveform::zstd:level=8",
#endif
#ifdef DWARFS_HAVE_RICEPP
                         "fits/image::ricepp",
#else
                         "fits/image::zstd:level=8",
#endif
                        }},
      // clang-format on
  };

  static constexpr std::array<categorize_defaults_type const*, 10>
      defaults_level{{
          // clang-format off
          /* 0 */ &defaults_off,
          /* 1 */ &defaults_fast,
          /* 2 */ &defaults_fast,
          /* 3 */ &defaults_fast,
          /* 4 */ &defaults_fast,
          /* 5 */ &defaults_medium,
          /* 6 */ &defaults_medium,
          /* 7 */ &defaults_medium,
          /* 8 */ &defaults_slow,
          /* 9 */ &defaults_slow,
          // clang-format on
      }};

  return *defaults_level.at(level);
}

constexpr unsigned default_level = 7;

class categorize_optval {
 public:
  categorize_optval() = default;
  explicit categorize_optval(std::string const& val, bool expl = false)
      : value_{val}
      , is_explicit_{expl} {}

  bool empty() const { return value_.empty(); }
  std::string const& value() const { return value_; }

  bool is_explicit() const { return is_explicit_; }

  template <typename T>
  void add_implicit_defaults(T& cop) const {
    if (cop.has_category_resolver()) {
      if (auto it = defaults_.find(cop.name()); it != defaults_.end()) {
        for (auto const& v : it->second) {
          cop.parse_fallback(v);
        }
      }
    }
  }

  void add_defaults(categorize_defaults_type const& defaults) {
    for (auto const& [key, values] : defaults) {
      auto& vs = defaults_[key];
      vs.insert(vs.end(), values.begin(), values.end());
    }
  }

 private:
  categorize_defaults_type defaults_;
  std::string value_;
  bool is_explicit_{false};
};

std::ostream& operator<<(std::ostream& os, categorize_optval const& optval) {
  return os << optval.value() << (optval.is_explicit() ? " (explicit)" : "");
}

void validate(boost::any& v, std::vector<std::string> const& values,
              categorize_optval*, int) {
  po::validators::check_first_occurrence(v);
  v = categorize_optval{po::validators::get_single_string(values), true};
}

uint64_t
compute_memory_limit(uint64_t const block_size, uint64_t const num_cpu) {
  auto const sys_mem = std::max(tool::sysinfo::get_total_memory(), 256_MiB);
  auto wanted_mem = num_cpu * block_size;
  if (wanted_mem < sys_mem / 64) {
    wanted_mem = sys_mem / 64;
  } else {
    wanted_mem += std::min(num_cpu, UINT64_C(8)) * block_size;
  }
  return std::min(wanted_mem, sys_mem / 8);
}

class time_value_tsv_logger {
 public:
  time_value_tsv_logger(std::unique_ptr<output_stream> output,
                        std::initializer_list<std::string_view> header)
      : output_{std::move(output)}
      , start_time_{std::chrono::steady_clock::now()} {
    fmt::print(output_->os(), "{}\t{}\n", "time", fmt::join(header, "\t"));
  }

  ~time_value_tsv_logger() {
    std::error_code ec;
    output_->close(ec);
    assert(!ec);
  }

  template <typename... Args>
  void log(Args&&... args) const {
    auto const now = std::chrono::steady_clock::now();
    auto const elapsed =
        std::chrono::duration_cast<std::chrono::duration<double>>(now -
                                                                  start_time_)
            .count();
    auto& os = output_->os();
    fmt::print(os, "{}", elapsed);
    ((fmt::print(os, "\t{}", std::forward<Args>(args))), ...);
    fmt::print(os, "\n");
    os.flush();
  }

 private:
  std::unique_ptr<output_stream> output_;
  std::chrono::steady_clock::time_point start_time_;
};

std::uint64_t parse_timestamp(std::string const& value) {
  if (value == "now") {
    return std::time(nullptr);
  }
  if (auto const val = try_to<std::uint64_t>(value)) {
    return *val;
  }
  return std::chrono::duration_cast<std::chrono::seconds>(
              parse_time_point(value).time_since_epoch())
      .count();
}

} // namespace


static int checkpoint_status_report(iolayer const& iol, std::string const& checkpoint_dir_str) {
  auto const dir = std::filesystem::path(checkpoint_dir_str);
  auto const manifest = writer::internal::read_checkpoint_manifest(dir);
  bool ok = true;
  iol.out << "checkpoint_dir: " << checkpoint_dir_str << "\n";
  if (manifest.version > 0) {
    iol.out << "manifest.version: " << manifest.version << "\n";
    iol.out << "manifest.phase: " << manifest.phase << "\n";
    iol.out << "manifest.inputs_hash: " << fmt::format("{:#x}", manifest.inputs_hash) << "\n";
    iol.out << "manifest.config_hash: " << fmt::format("{:#x}", manifest.config_hash) << "\n";
    iol.out << "manifest.image_size: " << manifest.image_size << "\n";
    iol.out << "manifest.num_blocks: " << manifest.num_blocks << "\n";
    if (!manifest.command.empty()) iol.out << "manifest.command: " << manifest.command << "\n";
    if (!manifest.config_summary.empty()) iol.out << "manifest.config_summary: " << manifest.config_summary << "\n";
  } else {
    iol.out << "manifest: (missing or unreadable)\n";
  }
  auto const p1 = dir / "phase1.journal";
  auto const p2 = dir / "phase2.state";
  iol.out << "phase1.journal: " << (std::filesystem::exists(p1) ? "present" : "missing") << "\n";
  iol.out << "phase2.state: " << (std::filesystem::exists(p2) ? "present" : "missing") << "\n";
  if (std::filesystem::exists(p2)) {
    try {
      auto st = writer::internal::read_phase2_state(p2);
      iol.out << "phase2.image_size: " << st.image_size << "\n";
      iol.out << "phase2.num_blocks: " << st.num_blocks << "\n";
      iol.out << "phase2.section_number: " << st.section_number << "\n";
      iol.out << "phase2.index_durable_offset: " << st.index_durable_offset << "\n";
      if (!st.command_line.empty()) iol.out << "phase2.command: " << st.command_line << "\n";
      if (!st.config_summary.empty()) iol.out << "phase2.config_summary: " << st.config_summary << "\n";
    } catch (std::exception const& e) {
      iol.out << "phase2.state: invalid (" << e.what() << ")\n";
      ok = false;
    }
  }
  return ok ? 0 : 1;
}
int mkdwarfs_main(int argc, sys_char** argv, iolayer const& iol) {
  using namespace std::chrono_literals;

  size_t const num_cpu = std::max(hardware_concurrency(), 1U);
  static constexpr size_t const kDefaultMaxActiveBlocks{1};
  static constexpr size_t const kDefaultBloomFilterSize{4};

  std::string const default_progress_mode{[&iol] {
    if (!iol.term->is_tty(iol.err)) {
      return kProgressModeNone;
    }
    if (iol.is_utf8_locale) {
      return kProgressModeUnicode;
    }
    return kProgressModeAscii;
  }()};

  writer::segmenter_factory::config sf_config;
  sys_string path_str, input_list_str, output_str, header_str, fs_label,
      root_like_str;
  std::vector<sys_string> source_path_strs;
  std::string memory_limit, schema_compression, metadata_compression, timestamp,
      time_resolution, progress_mode, recompress_opts, pack_metadata,
      file_hash_algo, debug_filter, max_similarity_size, chmod_str,
      history_compression, recompress_categories, image_size_alignment_str,
      rebuild_metadata_source_os_hint, uuid_str, superblock_digests_str,
      root_mode_str, root_time_str, synthetic_time_str, dereference_str,
      input_list_format_str;
  std::vector<sys_string> filter;
  std::vector<std::string> order, max_lookback_blocks, window_size, window_step,
      bloom_filter_size, compression;
  std::string dedup_global, dedup_min_str, dedup_max_str,
      max_index_memory_str, checkpoint_dir_str, checkpoint_interval_str,
      hash_batch_bytes_str, dedup_queue_bytes_str;
  bool dedup_pipeline = false;
  bool dedup_pipeline_multipass = false;
  bool dedup_staged_pipeline = false;
  size_t num_workers, num_scanner_workers, num_walk_workers,
      num_segmenter_workers;
   bool no_progress = false, remove_header = false, no_section_index = false,
       force_overwrite = false, no_history = false, no_sparse_files = false,
       no_history_timestamps = false, no_history_command_line = false,
       rebuild_metadata = false, change_block_size = false, no_check = false,
       file_dedup = false, checkpoint_resume = false, checkpoint_keep = false,
       checkpoint_restart = false, checkpoint_status = false,
       no_dedupe = false, no_superblock = false, no_superblock_init = false,
       clear_label = false, no_backwards_compat = false, reproducible = false,
       estimate_compression_memory = false;
  unsigned level;
  int compress_niceness;
  uint16_t uid, gid;
  file_stat::uid_type root_uid;
  file_stat::gid_type root_gid;
  categorize_optval categorizer_list;

  integral_value_parser<size_t> max_lookback_parser;
  integral_value_parser<unsigned> window_size_parser(0, 24);
  integral_value_parser<unsigned> window_step_parser(0, 8);
  integral_value_parser<unsigned> bloom_filter_size_parser(0, 10);
  block_compressor_parser compressor_parser;

  writer::scanner_options options;
  logger_options logopts;

  auto const input_list_formats = writer::input_entry_reader_factory::names();
  auto const input_list_format_desc = fmt::format(
      "input list format ({})", fmt::join(input_list_formats, ", "));

  auto order_desc = "inode fragments order (" +
                    dwarfs::writer::fragment_order_parser::choices() + ")";

  auto progress_desc =
      fmt::format("progress mode ({})",
                  fmt::join(ranges::views::keys(progress_modes), ", "));

  auto debug_filter_desc =
      fmt::format("show effect of filter rules without producing an image ({})",
                  fmt::join(ranges::views::keys(debug_filter_modes), ", "));

  auto const uuid_desc =
      fmt::format("set UUID in superblock ({}, {}, keep, or RFC 9562 string)",
                  superblock_editor::kUuidRandom, superblock_editor::kUuidNil);

  auto hash_list = checksum::available_algorithms();

  auto file_hash_desc = fmt::format(
      "choice of file hashing function (none, {})", fmt::join(hash_list, ", "));

  writer::categorizer_registry catreg;

  auto categorize_desc =
      fmt::format("enable categorizers in the given order ({})",
                  fmt::join(catreg.categorizer_names(), ", "));

  auto const source_os_hint_desc =
      fmt::format("hint for source OS when rebuilding metadata ({})",
                  fmt::join(get_fs_source_os_names(), ", "));

  auto lvl_def_val = [](auto opt) {
    return fmt::format("arg (={})", levels[default_level].*opt);
  };

  auto dep_def_val = [](auto dep) { return fmt::format("arg (={})", dep); };

  auto cat_def_val = [](auto def) {
    return fmt::format("[cat::]arg (={})", def);
  };

  auto lvl_cat_def_val = [](auto opt) {
    return fmt::format("[cat::]arg (={})", levels[default_level].*opt);
  };

  // clang-format off
  po::options_description basic_opts("Options");
  basic_opts.add_options()
    ("input,i",
        po_sys_value<sys_string>(&path_str),
        "path to root directory or source filesystem")
    ("input-list",
        po_sys_value<sys_string>(&input_list_str),
        "file containing list of file paths relative to root directory "
        "or - for stdin")
    ("input-list-format",
        po::value<std::string>(&input_list_format_str)->default_value("plain"),
        input_list_format_desc.c_str())
    ("output,o",
        po_sys_value<sys_string>(&output_str),
        "filesystem output name or - for stdout")
    ("force,f",
        po::value<bool>(&force_overwrite)->zero_tokens(),
        "force overwrite of existing output image")
    ("compress-level,l",
        po::value<unsigned>(&level)->default_value(default_level),
        "compression level (0=fast, 9=best, see -H and man page for details)")
    ;
  tool::add_common_options(basic_opts, logopts);
  basic_opts.add_options()
    ("long-help,H",
        "output full help message and exit")
    ;

  po::options_description advanced_opts("Advanced options");
  advanced_opts.add_options()
    ("block-size-bits,S",
        po::value<unsigned>(&sf_config.block_size_bits)
          ->value_name(lvl_def_val(&level_defaults::block_size_bits)),
        "block size bits (size = 2^arg bits)")
    ("num-workers,N",
        po::value<size_t>(&num_workers)->default_value(num_cpu),
        "number of writer (compression) worker threads")
    ("compress-niceness",
        po::value<int>(&compress_niceness)->default_value(5),
        "compression worker threads niceness")
    ("num-walk-workers",
        po::value<size_t>(&num_walk_workers)->default_value(4),
        "number of directory walking worker threads")
    ("num-scanner-workers",
        po::value<size_t>(&num_scanner_workers)
          ->value_name(dep_def_val("num-workers")),
        "number of scanner (hasher/categorizer) worker threads")
    ("num-segmenter-workers",
        po::value<size_t>(&num_segmenter_workers)
          ->value_name(dep_def_val("num-workers")),
        "number of segmenter worker threads")
    ("num-file-prep-workers",
        po::value<size_t>(&options.num_file_prep_workers)->default_value(2),
        "file preparation workers (0: synchronous preparation)")
    ("file-prep-queue-size",
        po::value<size_t>(&options.file_prep_queue_size)->default_value(64),
        "maximum outstanding file preparations per category")
    ("memory-limit,L",
        po::value<std::string>(&memory_limit)->default_value("auto"),
        "block manager memory limit")
    ("recompress",
        po::value<std::string>(&recompress_opts)->implicit_value("all"),
        "recompress an existing filesystem (none, block, metadata, all)")
    ("rebuild-metadata",
        po::value<bool>(&rebuild_metadata)->zero_tokens(),
        "fully rebuild metadata")
    ("rebuild-metadata-source-os-hint",
        po::value<std::string>(&rebuild_metadata_source_os_hint),
        source_os_hint_desc.c_str())
    ("change-block-size",
        po::value<bool>(&change_block_size)->zero_tokens(),
        "change block size when recompressing")
    ("no-metadata-version-history",
        po::value<bool>(&options.metadata.no_metadata_version_history)->zero_tokens(),
        "remove metadata version history")
    ("recompress-categories",
        po::value<std::string>(&recompress_categories),
        "only recompress blocks of these categories")
    ("categorize",
        po::value<categorize_optval>(&categorizer_list)
          ->implicit_value(categorize_optval("fits,pcmaudio,binary,incompressible")),
        categorize_desc.c_str())
    ("order",
        po::value<std::vector<std::string>>(&order)
          ->value_name(lvl_cat_def_val(&level_defaults::order))
          ->multitoken()->composing(),
        order_desc.c_str())
    ("max-similarity-size",
        po::value<std::string>(&max_similarity_size),
        "maximum file size to compute similarity")
    ("file-hash",
        po::value<std::string>(&file_hash_algo)->default_value("xxh3-128"),
        file_hash_desc.c_str())
    ("progress",
        po::value<std::string>(&progress_mode)->default_value(default_progress_mode),
        progress_desc.c_str())
    ("no-progress",
        po::value<bool>(&no_progress)->zero_tokens(),
        "don't show progress")
    ("no-check",
        po::value<bool>(&no_check)->zero_tokens(),
        "don't check input filesystem when recompressing")
    ;

  po::options_description filesystem_opts("File system options");
  filesystem_opts.add_options()
    ("with-devices",
        po::value<bool>(&options.with_devices)->zero_tokens(),
        "include block and character devices")
    ("with-specials",
        po::value<bool>(&options.with_specials)->zero_tokens(),
        "include named fifo and sockets")
    ("no-sparse-files",
        po::value<bool>(&no_sparse_files)->zero_tokens(),
        "don't store sparse files as sparse")
    ("header",
        po_sys_value<sys_string>(&header_str),
        "prepend output filesystem with contents of this file")
    ("remove-header",
        po::value<bool>(&remove_header)->zero_tokens(),
        "remove any header present before filesystem data"
        " (use with --recompress)")
    ("no-superblock",
        po::value<bool>(&no_superblock)->zero_tokens(),
        "don't add superblock to filesystem")
    ("no-superblock-init",
        po::value<bool>(&no_superblock_init)->zero_tokens(),
        "don't initialize superblock fields after writing filesystem")
    ("superblock-digests",
        po::value<std::string>(&superblock_digests_str)->default_value("auto"),
        "digests to store in superblock (auto, none, attr, tree, both)")
    ("clear-label",
        po::value<bool>(&clear_label)->zero_tokens(),
        "clear inherited filesystem label")
    ("label",
        po_sys_value<sys_string>(&fs_label),
        "set filesystem label to this string")
    ("uuid",
        po::value<std::string>(&uuid_str),
        uuid_desc.c_str())
    ("image-size-alignment",
        po::value<std::string>(&image_size_alignment_str),
        "make output image size a multiple of this value (must be a power of 2)")
    ("no-section-index",
        po::value<bool>(&no_section_index)->zero_tokens(),
        "don't add section index to file system")
    ("no-history",
        po::value<bool>(&no_history)->zero_tokens(),
        "don't add history to file system")
    ("reproducible",
        po::value<bool>(&reproducible)->zero_tokens(),
        "omit non-deterministic timestamps and use a nil superblock UUID")
    ("no-history-timestamps",
        po::value<bool>(&no_history_timestamps)->zero_tokens(),
        "don't add timestamps to file system history")
    ("no-history-command-line",
        po::value<bool>(&no_history_command_line)->zero_tokens(),
        "don't add command line to file system history")
    ("hollow",
        po::value<bool>(&options.hollow_filesystem)->zero_tokens(),
        "create hollow filesystem (only zero-filled files)")
    ("no-backwards-compat",
        po::value<bool>(&no_backwards_compat)->zero_tokens(),
        "don't try to produce a backwards compatible filesystem")
    ;

  po::options_description segmenter_opts("Segmenter options");
  segmenter_opts.add_options()
    ("max-lookback-blocks,B",
        po::value<std::vector<std::string>>(&max_lookback_blocks)
          ->value_name(cat_def_val(kDefaultMaxActiveBlocks))
          ->multitoken()->composing(),
        "how many blocks to scan for segments")
    ("window-size,W",
        po::value<std::vector<std::string>>(&window_size)
          ->value_name(lvl_cat_def_val(&level_defaults::window_size))
          ->multitoken()->composing(),
        "window sizes for block hashing")
    ("window-step,w",
        po::value<std::vector<std::string>>(&window_step)
          ->value_name(lvl_cat_def_val(&level_defaults::window_step))
          ->multitoken()->composing(),
        "window step (as right shift of size)")
    ("bloom-filter-size",
        po::value<std::vector<std::string>>(&bloom_filter_size)
          ->value_name(cat_def_val(kDefaultBloomFilterSize))
          ->multitoken()->composing(),
        "bloom filter size (2^N*values bits)")
    ("dedup-global",
        po::value<std::string>(&dedup_global)
          ->value_name("4k")
          ->implicit_value("4k"),
        "enable global chunk-level deduplication with the given target "
        "chunk size (k, m, g suffixes allowed; must be a power of two); "
        "chunks are deduplicated across the entire input data set; "
        "file-level deduplication is disabled unless --file-dedup is set")
    ("file-dedup",
        po::value<bool>(&file_dedup)->zero_tokens(),
        "enable file-level deduplication (on by default without "
        "--dedup-global; must be explicitly enabled with --dedup-global)")
    ("no-dedupe",
        po::value<bool>(&no_dedupe)->zero_tokens(),
        "turn off file-level deduplication")
    ("min",
        po::value<std::string>(&dedup_min_str),
        "minimum CDC chunk size for multi-pass dedup (requires --dedup-global; "
        "default: same as --dedup-global value)")
    ("max",
        po::value<std::string>(&dedup_max_str),
        "maximum CDC chunk size for multi-pass dedup (requires --dedup-global; "
        "powers of two from --max down to --min are tried; "
        "e.g. --dedup-global --min 4k --max 128m)")
    ("max-index-memory",
        po::value<std::string>(&max_index_memory_str),
        "maximum RAM for the global dedup index (e.g. '4g', '8192m'); "
        "when exceeded, entries spill to disk; 0 = unlimited (default)")
    ("hash-batch-bytes",
        po::value<std::string>(&hash_batch_bytes_str),
        "maximum bytes of chunk data hashed in one parallel batch during "
        "global de-duplication (e.g. '256m', '1g'); bounds temporary memory "
        "while preserving multi-threaded hashing (default: 256m, or "
        "--max-index-memory when set)")
    ("dedup-pipeline",
        po::bool_switch(&dedup_pipeline),
        "enable pipelined global dedup (parallel hashing/probing with ordered commit; "
        "spills queue data to disk when needed; gated experimental mode)")
    ("dedup-pipeline-multipass",
        po::bool_switch(&dedup_pipeline_multipass),
        "enable experimental pipelined multi-pass CDC global dedup (requires "
        "--dedup-pipeline; preserves ordered commit)")
    ("dedup-staged-pipeline",
        po::bool_switch(&dedup_staged_pipeline),
        "enable experimental staged global dedup: complete CDC+hash, spill to disk, "
        "then parallel probe + ordered commit (requires --dedup-pipeline)")
    ("dedup-queue-bytes",
        po::value<std::string>(&dedup_queue_bytes_str),
        "maximum in-memory queue size for pipelined global dedup "
        "(e.g. '512m', '2g'; default: 512m)")
    ("checkpoint-dir",
        po::value<std::string>(&checkpoint_dir_str),
        "directory used to journal scan results and the global dedup index so "
        "an interrupted build can resume without re-reading file data")
    ("checkpoint-resume",
        po::value<bool>(&checkpoint_resume)->zero_tokens(),
        "resume a previous build using the journal in --checkpoint-dir "
        "(ignored if no matching journal exists)")
    ("checkpoint-keep",
        po::value<bool>(&checkpoint_keep)->zero_tokens(),
        "keep the phase 1 journal after a successful build (default: remove)")
    ("checkpoint-restart",
        po::value<bool>(&checkpoint_restart)->zero_tokens(),
        "discard any existing checkpoint state in --checkpoint-dir and start "
        "fresh (keeps checkpointing enabled for this run)")
    ("checkpoint-status",
        po::bool_switch(&checkpoint_status),
        "inspect and validate checkpoint state in --checkpoint-dir, then exit")
    ("checkpoint-interval",
        po::value<std::string>(&checkpoint_interval_str),
        "amount of input data to process between phase 2 (block building) "
        "checkpoints when --checkpoint-dir is used with global de-duplication "
        "(e.g. '512m', '1g'; default: 1g)")
    ;

  po::options_description compressor_opts("Compressor options");
  compressor_opts.add_options()
    ("compression,C",
        po::value<std::vector<std::string>>(&compression)
          ->value_name(lvl_cat_def_val(&level_defaults::data_compression))
          ->multitoken()->composing(),
        "block compression algorithm")
    ("schema-compression",
        po::value<std::string>(&schema_compression)
          ->value_name(lvl_def_val(&level_defaults::schema_history_compression)),
        "metadata schema compression algorithm")
    ("metadata-compression",
        po::value<std::string>(&metadata_compression)
          ->value_name(lvl_def_val(&level_defaults::metadata_compression)),
        "metadata compression algorithm")
    ("history-compression",
        po::value<std::string>(&history_compression)
          ->value_name(lvl_def_val(&level_defaults::schema_history_compression)),
        "history compression algorithm")
    ("estimate-compression-memory",
        po::value<bool>(&estimate_compression_memory)->zero_tokens(),
        "estimate compression algorithm per-thread memory usage")
    ;

  po::options_description filter_opts("Filter options");
  filter_opts.add_options()
    ("filter,F",
        po_sys_value<std::vector<sys_string>>(&filter)
          ->multitoken()->composing(),
        "add filter rule")
    ("debug-filter",
        po::value<std::string>(&debug_filter)->implicit_value("all"),
        debug_filter_desc.c_str())
    ("dereference",
        po::value<std::string>(&dereference_str)->implicit_value("symlinks"),
        "follow symlinks (symlinks or external-symlinks)")
    ("remove-empty-dirs",
        po::value<bool>(&options.remove_empty_dirs)->zero_tokens(),
        "remove empty directories in file system")
    ;

  po::options_description metadata_opts("Metadata options");
  metadata_opts.add_options()
    ("set-owner",
        po::value<uint16_t>(&uid),
        "set owner (uid) for whole file system")
    ("set-group",
        po::value<uint16_t>(&gid),
        "set group (gid) for whole file system")
    ("chmod",
        po::value<std::string>(&chmod_str),
        "recursively apply permission changes")
    ("no-create-timestamp",
        po::value<bool>(&options.metadata.no_create_timestamp)->zero_tokens(),
        "don't add create timestamp to file system")
    ("set-time",
        po::value<std::string>(&timestamp),
        "set timestamp for whole file system (unixtime or 'now')")
    ("keep-all-times",
        po::value<bool>(&options.metadata.keep_all_times)->zero_tokens(),
        "save atime and ctime in addition to mtime")
    ("time-resolution",
        po::value<std::string>(&time_resolution),
        "resolution of inode timestamps (default: 1s)")
    ("synthetic-time",
        po::value<std::string>(&synthetic_time_str),
        "default timestamp for synthetic input-list entries (unixtime or 'now')")
    ("root-mode",
        po::value<std::string>(&root_mode_str),
        "set root directory permissions (octal)")
    ("root-owner",
        po::value<file_stat::uid_type>(&root_uid),
        "set root directory owner (uid)")
    ("root-group",
        po::value<file_stat::gid_type>(&root_gid),
        "set root directory group (gid)")
    ("root-time",
        po::value<std::string>(&root_time_str),
        "set root directory timestamps (unixtime or 'now')")
    ("root-like",
        po_sys_value<sys_string>(&root_like_str),
        "take root directory metadata from an existing directory")
    ("no-category-names",
        po::value<bool>(&options.metadata.no_category_names)->zero_tokens(),
        "don't add category names to file system")
    ("no-category-metadata",
        po::value<bool>(&options.metadata.no_category_metadata)->zero_tokens(),
        "don't add category metadata to file system")
    ("no-hardlink-table",
        po::value<bool>(&options.metadata.no_hardlink_table)->zero_tokens(),
        "don't add hardlink count table to file system")
    ("pack-metadata,P",
        po::value<std::string>(&pack_metadata)->default_value("auto"),
        "pack certain metadata elements (auto, all, none, chunk_table, "
        "directories, shared_files, names, names_index, symlinks, "
        "symlinks_index, force, plain)")
    ;
  // clang-format on

  po::options_description opts;
  opts.add(basic_opts)
      .add(advanced_opts)
      .add(filter_opts)
      .add(segmenter_opts)
      .add(compressor_opts)
      .add(filesystem_opts)
      .add(metadata_opts);

  catreg.add_options(opts);

  po::options_description positional_opts;
  positional_opts.add_options()(
      "source-path",
      po_sys_value<std::vector<sys_string>>(&source_path_strs)->composing(),
      "positional source paths");
  po::options_description parse_opts;
  parse_opts.add(opts).add(positional_opts);
  po::positional_options_description positional;
  positional.add("source-path", -1);

  po::variables_map vm;

  std::vector<std::string> command_line;
  command_line.reserve(argc);

  for (int i = 0; i < argc; ++i) {
    command_line.emplace_back(sys_string_to_string(argv[i]));
  }

  try {
    auto parsed = po::basic_command_line_parser<sys_char>(argc, argv)
                      .options(parse_opts)
                      .positional(positional)
                      .run();

    po::store(parsed, vm);
    po::notify(vm);

    auto unrecognized =
        po::collect_unrecognized(parsed.options, po::exclude_positional);

    if (!unrecognized.empty()) {
      iol.err << "error: unrecognized argument(s) '"
              << sys_string_to_string(boost::join(unrecognized, " ")) << "'\n";
      return 1;
    }
  } catch (po::error const& e) {
    iol.err << "error: " << e.what() << "\n";
    return 1;
  }

  if (checkpoint_status) {
    if (checkpoint_dir_str.empty()) {
      iol.err << "error: --checkpoint-status requires --checkpoint-dir\n";
      return 1;
    }
    return checkpoint_status_report(iol, checkpoint_dir_str);
  }

#ifdef DWARFS_BUILTIN_MANPAGE
  if (vm.count("man")) {
    tool::show_manpage(tool::manpage::get_mkdwarfs_manpage(), iol);
    return 0;
  }
#endif

  constexpr auto usage = "Usage: mkdwarfs [OPTIONS...]\n";
  auto extra_deps = [](library_dependencies& deps) {
    compressor_registry::instance().add_library_dependencies(deps);
    decompressor_registry::instance().add_library_dependencies(deps);
  };

  if (vm.count("long-help")) {
    constexpr std::string_view block_data_hdr{"Block Data"};
    constexpr std::string_view schema_history_hdr{"Schema/History"};
    constexpr std::string_view metadata_hdr{"Metadata"};
    size_t l_dc{block_data_hdr.size()}, l_sc{schema_history_hdr.size()},
        l_mc{metadata_hdr.size()}, l_or{0};
    for (auto const& l : levels) {
      l_dc = std::max(l_dc, l.data_compression.size());
      l_sc = std::max(l_sc, l.schema_history_compression.size());
      l_mc = std::max(l_mc, l.metadata_compression.size());
      l_or = std::max(l_or, l.order.size());
    }

    std::string sep(30 + l_dc + l_sc + l_mc + l_or, '-');

    iol.out << tool::tool_header("mkdwarfs", extra_deps) << usage << opts
            << "\n"
            << "Compression level defaults:\n"
            << "  " << sep << "\n"
            << fmt::format("  Level  Block  {:{}s} {:s}     Inode\n",
                           "Compression Algorithm", 4 + l_dc + l_sc + l_mc,
                           "Window")
            << fmt::format("         Size   {:{}s}  {:{}s}  {:{}s} {:6s}\n",
                           block_data_hdr, l_dc, schema_history_hdr, l_sc,
                           metadata_hdr, l_mc, "Size/Step  Order")
            << "  " << sep << "\n";

    for (auto const& [i, l] : ranges::views::enumerate(levels)) {
      iol.out << fmt::format("  {:1d}      {:2d}     {:{}s}  {:{}s}  {:{}s}"
                             "  {:2d} / {:1d}    {:{}s}",
                             i, l.block_size_bits, l.data_compression, l_dc,
                             l.schema_history_compression, l_sc,
                             l.metadata_compression, l_mc, l.window_size,
                             l.window_step, l.order, l_or)
              << "\n";
    }

    iol.out << "  " << sep << "\n";

    iol.out << "\nCompression algorithms:\n";

    compressor_registry::instance().for_each_algorithm(
        [&iol](compression_type, compressor_info const& info) {
          iol.out << fmt::format("  {:9}{}\n", info.name(), info.description());
          for (auto const& opt : info.options()) {
            iol.out << fmt::format("               {}\n", opt);
          }
        });

    iol.out << "\nCategories:\n";

    for (auto const& name : catreg.categorizer_names()) {
      stream_logger lgr(iol.term, iol.err, *iol.os);
      auto categorizer = catreg.create(lgr, name, vm, iol.file);
      iol.out << "  [" << name << "]\n";
      for (auto cat : categorizer->categories()) {
        iol.out << "    " << cat << "\n";
      }
    }

    iol.out << "\n";

    return 0;
  }

  if (vm.count("help") or argc == 1) {
    if (!estimate_compression_memory) {
      iol.out << tool::tool_header("mkdwarfs", extra_deps) << usage << "\n"
              << basic_opts << "\n";
      return 0;
    }
  }

  if (!estimate_compression_memory and !(vm.count("input") or vm.count("input-list")) and
      source_path_strs.empty()) {
    iol.err << "error: no input specified\n";
    return 1;
  }

  if (!estimate_compression_memory and !vm.count("output") and !vm.count("debug-filter")) {
    iol.err << "error: no output specified\n";
    return 1;
  }

  if (estimate_compression_memory && vm.count("output")) {
    iol.err << "error: --estimate-compression-memory cannot be combined with --output\n";
    return 1;
  }

  if (!source_path_strs.empty() &&
      (vm.count("input") || vm.count("input-list"))) {
    iol.err << "error: positional sources cannot be combined with "
               "--input or --input-list\n";
    return 1;
  }

  bool const recompress_tmp =
      vm.count("recompress") || rebuild_metadata || change_block_size;
  if (recompress_tmp && !source_path_strs.empty()) {
    iol.err << "error: positional sources cannot be used when recompressing\n";
    return 1;
  }

  if (level >= levels.size()) {
    iol.err << "error: invalid compression level\n";
    return 1;
  }

  auto const& defaults = levels[level];

  categorizer_list.add_defaults(categorize_defaults_common());
  categorizer_list.add_defaults(categorize_defaults_level(level));

  if (!vm.count("block-size-bits")) {
    sf_config.block_size_bits = defaults.block_size_bits;
  }

  if (!vm.count("schema-compression")) {
    schema_compression = defaults.schema_history_compression;
  }

  if (!vm.count("history-compression")) {
    history_compression = defaults.schema_history_compression;
  }

  if (!vm.count("metadata-compression")) {
    metadata_compression = defaults.metadata_compression;
  }

  if (sf_config.block_size_bits < min_block_size_bits ||
      sf_config.block_size_bits > max_block_size_bits) {
    iol.err << "error: block size must be between " << min_block_size_bits
            << " and " << max_block_size_bits << "\n";
    return 1;
  }

  if (options.hollow_filesystem && no_sparse_files) {
    iol.err << "error: cannot use --hollow with --no-sparse-files\n";
    return 1;
  }

  if (reproducible) {
    if (vm.count("uuid") && uuid_str != superblock_editor::kUuidNil) {
      iol.err << "error: --reproducible cannot be combined with --uuid="
              << uuid_str << "; only --uuid=nil is allowed\n";
      return 1;
    }
    options.metadata.no_create_timestamp = true;
    no_history_timestamps = true;
  }

  std::filesystem::path path(path_str);
  std::unique_ptr<writer::input_entry_reader> input_list_reader;
  std::optional<std::vector<std::filesystem::path>> plain_input_list;
  std::unique_ptr<std::istringstream> plain_stream_holder;

  if (vm.count("input-list")) {
    if (vm.count("filter")) {
      iol.err << "error: cannot combine --input-list and --filter\n";
      return 1;
    }

    if (std::ranges::find(input_list_formats, input_list_format_str) ==
        input_list_formats.end()) {
      iol.err << "error: invalid --input-list-format: "
              << input_list_format_str << "\n";
      return 1;
    }

    // implicitly turn on
    options.with_devices = true;
    options.with_specials = true;

    if (!vm.count("input")) {
      path = iol.os->current_path();
    }

    path = iol.os->canonical(path);

    std::filesystem::path input_list_path(input_list_str);
    writer::entry_reader_stream stream;

    if (input_list_path == "-") {
      stream = &iol.in;
    } else {
      std::error_code ec;
      auto ifs = iol.file->open_input(input_list_path, ec);
      if (ec) {
        iol.err << "cannot open input list file '" << input_list_path
                << "': " << ec.message() << "\n";
        return 1;
      }
      stream = std::move(ifs);
    }

    stream_logger input_lgr(iol.term, iol.err, *iol.os);
    try {
      input_list_reader = writer::input_entry_reader_factory::create(
          input_list_format_str, input_lgr, *iol.os, std::move(stream), path);
    } catch (std::exception const& e) {
      iol.err << "error: cannot read input list: " << e.what() << "\n";
      return 1;
    }
  }

  path = iol.os->canonical(path);

  bool recompress =
      vm.count("recompress") || rebuild_metadata || change_block_size;
  std::optional<fs_source_os> source_os_hint;

  if ((rebuild_metadata || change_block_size) &&
      vm.count("rebuild-metadata-source-os-hint")) {
    auto os = parse_fs_source_os(rebuild_metadata_source_os_hint);
    if (!os) {
      iol.err << "error: invalid source OS hint: "
              << rebuild_metadata_source_os_hint << "\n";
      return 1;
    }
    source_os_hint = *os;
  }

  utility::rewrite_options rw_opts;
  if (recompress) {
    std::unordered_map<std::string, unsigned> const modes{
        {"all", 3},
        {"metadata", 2},
        {"block", 1},
        {"none", 0},
    };

    if (recompress_opts.empty()) {
      if (change_block_size) {
        recompress_opts = "all";
      } else if (rebuild_metadata) {
        recompress_opts = "metadata";
      }
    }

    if (auto it = modes.find(recompress_opts); it != modes.end()) {
      rw_opts.recompress_block = it->second & 1;
      rw_opts.recompress_metadata = it->second & 2;
    } else {
      iol.err << "invalid recompress mode: " << recompress_opts << "\n";
      return 1;
    }

    if (!recompress_categories.empty()) {
      if (change_block_size) {
        iol.err
            << "cannot use --recompress-categories with --change-block-size\n";
        return 1;
      }

      std::string_view input = recompress_categories;
      if (input.front() == '!') {
        rw_opts.recompress_categories_exclude = true;
        input.remove_prefix(1);
      }
      rw_opts.recompress_categories =
          split_to<std::unordered_set<std::string>>(input, ',');
    }

    rw_opts.no_check = no_check;
  }

  options.hash_files = !no_dedupe && !(dedup_global != "off" && !file_dedup);

  if (vm.count("max-similarity-size")) {
    auto size = parse_size_with_unit(max_similarity_size);
    if (size > 0) {
      options.inode.max_similarity_scan_size = size;
    }
  }

  if (!vm.count("num-scanner-workers")) {
    num_scanner_workers = num_workers;
  }

  if (!vm.count("num-segmenter-workers")) {
    num_segmenter_workers = num_workers;
  }

  options.num_segmenter_workers = num_segmenter_workers;
  options.num_walk_workers = num_walk_workers;

  if (options.num_file_prep_workers > 0 && options.file_prep_queue_size == 0) {
    iol.err << "error: --file-prep-queue-size must be positive when "
               "file preparation is enabled\n";
    return 1;
  }

  if (vm.count("dereference")) {
    if (dereference_str == "symlinks") {
      options.dereference = writer::dereference_mode::symlinks;
    } else if (dereference_str == "external-symlinks") {
      options.dereference = writer::dereference_mode::external_symlinks;
    } else {
      iol.err << "error: invalid --dereference mode '" << dereference_str
              << "' (expected symlinks or external-symlinks)\n";
      return 1;
    }
  }

  if (recompress && vm.count("dereference")) {
    iol.err << "error: --dereference cannot be used when recompressing\n";
    return 1;
  }

  writer::scan_root_attributes root_attributes;

  if (vm.count("root-mode")) {
    std::string_view mode{root_mode_str};
    if (mode.starts_with("0o") || mode.starts_with("0O")) {
      mode.remove_prefix(2);
    }
    unsigned parsed_mode{};
    auto const [end, ec] =
        std::from_chars(mode.data(), mode.data() + mode.size(), parsed_mode, 8);
    if (mode.empty() || ec != std::errc{} || end != mode.data() + mode.size() ||
        parsed_mode > 07777) {
      iol.err << "error: invalid --root-mode '" << root_mode_str << "'\n";
      return 1;
    }
    root_attributes.mode = static_cast<file_stat::mode_type>(parsed_mode);
  }

  if (vm.count("root-owner")) {
    root_attributes.uid = root_uid;
  }
  if (vm.count("root-group")) {
    root_attributes.gid = root_gid;
  }
  if (vm.count("root-time")) {
    try {
      auto const time = parse_timestamp(root_time_str);
      if (!std::in_range<file_stat::time_type>(time)) {
        iol.err << "error: --root-time is out of range\n";
        return 1;
      }
      root_attributes.time = static_cast<file_stat::time_type>(time);
    } catch (std::exception const& e) {
      iol.err << "error: invalid --root-time: " << e.what() << "\n";
      return 1;
    }
  }

  std::optional<file_stat::time_type> explicit_synthetic_time;
  if (vm.count("synthetic-time")) {
    if (!vm.count("input-list")) {
      iol.err << "error: --synthetic-time requires --input-list\n";
      return 1;
    }
    try {
      auto const time = parse_timestamp(synthetic_time_str);
      if (!std::in_range<file_stat::time_type>(time)) {
        iol.err << "error: --synthetic-time is out of range\n";
        return 1;
      }
      explicit_synthetic_time = static_cast<file_stat::time_type>(time);
    } catch (std::exception const& e) {
      iol.err << "error: invalid --synthetic-time: " << e.what() << "\n";
      return 1;
    }
  }

  if (recompress && (vm.count("root-mode") || vm.count("root-owner") ||
                     vm.count("root-group") || vm.count("root-time") ||
                     vm.count("root-like"))) {
    iol.err << "error: root directory options cannot be used when "
               "recompressing\n";
    return 1;
  }

  std::optional<file_stat> root_metadata;
  if (vm.count("root-like")) {
    auto const rpath = std::filesystem::path{root_like_str};
    try {
      auto const resolved = iol.os->canonical(rpath);
      auto st = iol.os->symlink_info(resolved);
      if (auto const ec = st.error()) {
        iol.err << "error: cannot stat --root-like directory '" << rpath
                << "': " << ec.message() << "\n";
        return 1;
      }
      if (!st.is_directory()) {
        iol.err << "error: --root-like path '" << rpath
                << "' is not a directory\n";
        return 1;
      }
      root_metadata.emplace(std::move(st));
    } catch (std::exception const& e) {
      iol.err << "error: cannot stat --root-like directory '" << rpath
              << "': " << e.what() << "\n";
      return 1;
    }
  }

  std::vector<writer::debug_filter_entry> debug_filter_entries;

  if (vm.count("debug-filter")) {
    if (auto it = debug_filter_modes.find(debug_filter);
        it != debug_filter_modes.end()) {
      options.debug_filter_function = [&](bool exclude,
                                          writer::entry_interface const& ei) {
        auto& ent = debug_filter_entries.emplace_back();
        ent.exclude = exclude;
        ent.is_directory = ei.is_directory();
        ent.path = ei.unix_dpath();
      };
      no_progress = true;
    } else {
      iol.err << "error: invalid filter debug mode '" << debug_filter << "'\n";
      return 1;
    }
  }

  if (!progress_modes.contains(progress_mode)) {
    iol.err << "error: invalid progress mode '" << progress_mode << "'\n";
    return 1;
  }

  if (no_progress) {
    progress_mode = kProgressModeNone;
  }

  writer::console_writer::options const cwopts{
      .progress = DWARFS_NOTHROW(progress_modes.at(progress_mode)),
      .display = recompress ? writer::console_writer::REWRITE
                            : writer::console_writer::NORMAL,
      .enable_sparse_files = !no_sparse_files,
  };

  writer::console_writer lgr(iol.term, iol.err, *iol.os, cwopts, logopts);

  if (auto usage = get_self_memory_usage(); usage.total.has_value()) {
    std::shared_ptr<time_value_tsv_logger> mem_logger;

    if (auto file = iol.os->getenv("DWARFS_LOG_MEMORY_USAGE")) {
      auto const header = std::initializer_list<std::string_view>{
          "total"sv, "anon"sv, "file"sv, "allocated"sv};
      mem_logger = std::make_shared<time_value_tsv_logger>(
          iol.file->open_output(*file), header);
    }

    auto const mem_usage_mode =
        getenv_is_enabled(*iol.os, "DWARFS_ACCURATE_MEMORY_USAGE")
            ? memory_usage_mode::accurate
            : memory_usage_mode::fast;

    lgr.set_memory_usage_function([mem_logger, mem_usage_mode] {
      auto const mem = get_self_memory_usage(mem_usage_mode);
      if (mem_logger) {
        mem_logger->log(mem.total.value_or(0), mem.anon.value_or(0),
                        mem.file.value_or(0),
                        get_allocated_memory().value_or(0));
      }
      return mem.total.value_or(0);
    });
  }

  std::unique_ptr<writer::rule_based_entry_filter> rule_filter;

  if (!filter.empty()) {
    rule_filter =
        std::make_unique<writer::rule_based_entry_filter>(lgr, iol.file);

    for (auto const& rule : filter) {
      auto srule = sys_string_to_string(rule);
      try {
        rule_filter->add_rule(srule);
      } catch (std::exception const& e) {
        iol.err << "error: could not parse filter rule '" << srule
                << "': " << e.what() << "\n";
        return 1;
      }
    }
  }

  if (vm.count("chmod")) {
    if (chmod_str == "norm") {
      chmod_str = "ug-st,=Xr";
    }

    options.metadata.chmod_specifiers = chmod_str;
    options.metadata.umask = get_current_umask();
  }

  if (vm.count("set-owner")) {
    options.metadata.uid = uid;
  }

  if (vm.count("set-group")) {
    options.metadata.gid = gid;
  }

  if (vm.count("set-time")) {
    if (timestamp == "now") {
      options.metadata.timestamp = std::time(nullptr);
    } else if (auto val = try_to<uint64_t>(timestamp)) {
      options.metadata.timestamp = val;
    } else {
      try {
        auto tp = parse_time_point(timestamp);
        options.metadata.timestamp =
            std::chrono::duration_cast<std::chrono::seconds>(
                tp.time_since_epoch())
                .count();
      } catch (std::exception const& e) {
        iol.err << "error: " << e.what() << "\n";
        return 1;
      }
    }
  }

  if (vm.count("time-resolution")) {
    try {
      auto const res = parse_time_with_unit(time_resolution);
      if (res.count() == 0) {
        iol.err
            << "error: the argument to '--time-resolution' must be nonzero\n";
        return 1;
      }
      options.metadata.time_resolution = res;
    } catch (std::exception const& e) {
      iol.err << "error: the argument ('" << time_resolution
              << "') to '--time-resolution' is invalid (" << e.what() << ")\n";
      return 1;
    }
  }

  if (!pack_metadata.empty() and pack_metadata != "none") {
    if (pack_metadata == "auto") {
      options.metadata.force_pack_string_tables = false;
      options.metadata.pack_chunk_table = false;
      options.metadata.pack_directories = false;
      options.metadata.pack_shared_files_table = false;
      options.metadata.pack_names = true;
      options.metadata.pack_names_index = false;
      options.metadata.pack_symlinks = true;
      options.metadata.pack_symlinks_index = false;
    } else {
      auto pack_opts =
          split_to<std::vector<std::string_view>>(pack_metadata, ',');
      for (auto const& opt : pack_opts) {
        if (opt == "chunk_table") {
          options.metadata.pack_chunk_table = true;
        } else if (opt == "directories") {
          options.metadata.pack_directories = true;
        } else if (opt == "shared_files") {
          options.metadata.pack_shared_files_table = true;
        } else if (opt == "names") {
          options.metadata.pack_names = true;
        } else if (opt == "names_index") {
          options.metadata.pack_names_index = true;
        } else if (opt == "symlinks") {
          options.metadata.pack_symlinks = true;
        } else if (opt == "symlinks_index") {
          options.metadata.pack_symlinks_index = true;
        } else if (opt == "force") {
          options.metadata.force_pack_string_tables = true;
        } else if (opt == "plain") {
          options.metadata.plain_names_table = true;
          options.metadata.plain_symlinks_table = true;
        } else if (opt == "all") {
          options.metadata.pack_chunk_table = true;
          options.metadata.pack_directories = true;
          options.metadata.pack_shared_files_table = true;
          options.metadata.pack_names = true;
          options.metadata.pack_names_index = true;
          options.metadata.pack_symlinks = true;
          options.metadata.pack_symlinks_index = true;
        } else {
          iol.err << "error: the argument ('" << opt
                  << "') to '--pack-metadata' is invalid\n";
          return 1;
        }
      }
    }
  }

#if DWARFS_SANITIZE_THREAD
  static constexpr auto kProgressRefreshIntervalSimple = 1ms;
  static constexpr auto kProgressRefreshInterval = 1ms;
#else
  static constexpr auto kProgressRefreshIntervalSimple = 2000ms;
  static constexpr auto kProgressRefreshInterval = 200ms;
#endif

  auto interval = cwopts.progress == writer::console_writer::NONE ||
                          cwopts.progress == writer::console_writer::SIMPLE
                      ? kProgressRefreshIntervalSimple
                      : kProgressRefreshInterval;

  std::unique_ptr<input_stream> header_ifs;
  std::optional<file_size_t> image_offset;

  if (!header_str.empty()) {
    std::filesystem::path header(header_str);
    std::error_code ec;
    header_ifs = iol.file->open_input_binary(header, ec);
    if (ec) {
      iol.err << "error: cannot open header file '" << header
              << "': " << ec.message() << "\n";
      return 1;
    }
    auto& is = header_ifs->is();
    is.seekg(0, std::ios::end);
    image_offset = static_cast<file_size_t>(is.tellg());
    is.seekg(0, std::ios::beg);
  }

  LOG_PROXY(debug_logger_policy, lgr);

  if (vm.count("file-hash") && !estimate_compression_memory) {
    LOG_WARN << "the '--file-hash' option is deprecated and will be removed in "
                "a future version";
    if (file_hash_algo == "none") {
      LOG_WARN << "use '--no-dedupe' instead of '--file-hash=none'";
      options.hash_files = false;
    }
  }

  if (options.hollow_filesystem) {
    LOG_WARN
        << "creating hollow filesystem, no actual file data will be stored";
  }

  std::optional<std::uint64_t> source_date_epoch;

  if (auto const value = iol.os->getenv("SOURCE_DATE_EPOCH")) {
    if (recompress) {
      LOG_WARN << "SOURCE_DATE_EPOCH is ignored when rewriting a filesystem";
    } else {
      std::uint64_t epoch{};
      auto const [end, ec] =
          std::from_chars(value->data(), value->data() + value->size(), epoch);

      if (ec != std::errc{} || end != value->data() + value->size() ||
          !std::in_range<std::time_t>(epoch) ||
          !std::in_range<file_stat::time_type>(epoch)) {
        LOG_ERROR << "invalid SOURCE_DATE_EPOCH: expected a non-negative Unix "
                     "timestamp";
        return 1;
      }

      source_date_epoch = epoch;
      options.metadata.create_timestamp = epoch;

      if (!vm.count("set-time")) {
        options.metadata.max_file_timestamp =
            static_cast<file_stat::time_type>(epoch);
      }
    }
  }

  std::optional<file_stat::time_type> synthetic_time;

  if (vm.count("input-list")) {
    if (explicit_synthetic_time) {
      synthetic_time = *explicit_synthetic_time;
    } else if (source_date_epoch) {
      synthetic_time = static_cast<file_stat::time_type>(*source_date_epoch);
    } else if (std::filesystem::path{input_list_str} != "-") {
      try {
        auto const list_path = iol.os->canonical(input_list_str);
        auto const st = iol.os->symlink_info(list_path);
        if (auto ec = st.error()) {
          throw std::system_error(ec, list_path.string());
        }
        synthetic_time = st.mtime();
      } catch (std::system_error const& e) {
        LOG_WARN << "cannot determine input-list file timestamp: "
                 << exception_str(e);
      }
    }

    if (!synthetic_time) {
      synthetic_time =
          reproducible ? file_stat::time_type{0}
                       : static_cast<file_stat::time_type>(std::time(nullptr));
    }
  }

  if (auto const res = options.metadata.time_resolution) {
    if (auto const native = iol.os->native_file_time_resolution();
        *res < native) {
      LOG_WARN << "requested time resolution of " << time_with_unit(*res)
               << " is finer than the native file timestamp resolution of "
               << time_with_unit(native);
    }
  }

  try {
    writer::metadata_options::validate(options.metadata);
  } catch (std::exception const& e) {
    LOG_ERROR << "invalid metadata option: " << e.what();
    return 1;
  }

  writer::writer_progress::update_function_type updater;

  if (options.debug_filter_function || estimate_compression_memory) {
    updater = [](writer::writer_progress&, bool) {};
  } else {
    updater = [&](writer::writer_progress& p, bool last) {
      lgr.update(p, last);
    };
  }

  writer::writer_progress prog(std::move(updater), interval);

  // No more streaming to iol.err after this point as this would
  // cause a race with the progress thread.

  uint64_t checkpoint_inputs_hash{0};
  uint64_t checkpoint_config_hash{0};

  if (checkpoint_dir_str.empty()) {
    std::vector<std::string> candidates;
    if (sys_string_to_string(output_str) != "-") {
      auto const out_path = std::filesystem::path(sys_string_to_string(output_str));
      if (out_path.has_parent_path()) {
        candidates.push_back(out_path.parent_path().string());
      }
      candidates.push_back(out_path.string() + ".checkpoint");
    }

    auto const in_path = std::filesystem::path(sys_string_to_string(path_str));
    candidates.push_back(in_path.string());
    if (in_path.has_parent_path()) {
      candidates.push_back(in_path.parent_path().string());
    }

    std::error_code cwd_ec;
    auto const cwd = std::filesystem::current_path(cwd_ec);
    if (!cwd_ec) {
      candidates.push_back(cwd.string());
    }

    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end()),
                    candidates.end());

    for (auto const& cand : candidates) {
      if (cand.empty()) {
        continue;
      }
      std::error_code exists_ec;
      auto const dir = std::filesystem::path(cand);
      if (std::filesystem::exists(dir / "phase1.journal", exists_ec) ||
          std::filesystem::exists(dir / "phase2.state", exists_ec)) {
        checkpoint_dir_str = cand;
        LOG_INFO << "found existing checkpoint in '" << cand << "'";
        break;
      }
    }
  }

  if (checkpoint_dir_str.empty() && !dedup_global.empty() &&
      dedup_global != "off" && !options.debug_filter_function &&
      !estimate_compression_memory && sys_string_to_string(output_str) != "-") {
    checkpoint_dir_str = sys_string_to_string(output_str) + ".checkpoint";
    LOG_INFO << "global de-duplication enabled: defaulting checkpoint directory to '"
             << checkpoint_dir_str << "'";
  }


  if (checkpoint_dir_str.empty()) {
    if (checkpoint_resume) {
      LOG_ERROR << "--checkpoint-resume requires --checkpoint-dir";
      return 1;
    }
  } else {
    namespace fs = std::filesystem;

    auto fnv1a = [](std::string_view s, uint64_t h) {
      for (unsigned char c : s) {
        h ^= c;
        h *= UINT64_C(1099511628211);
      }
      return h;
    };

    constexpr uint64_t kFnvOffset{UINT64_C(1469598103934665603)};

    auto compute_config_info = [&](size_t start_index) {
      uint64_t h = kFnvOffset;
      std::string summary;
      for (size_t i = start_index; i < command_line.size(); ++i) {
        auto const& tok = command_line[i];
        if (tok == "-o" || tok == "--output") {
          ++i; // skip the output path value
          continue;
        }
        if (tok.rfind("--output=", 0) == 0) {
          continue;
        }
        if (tok.rfind("--checkpoint", 0) == 0) {
          // These take a value that must not influence the job signature.
          if ((tok == "--checkpoint-dir" || tok == "--checkpoint-interval") &&
              i + 1 < command_line.size()) {
            ++i; // skip the value
          }
          continue;
        }
        h = fnv1a(tok, h);
        h = fnv1a("\n", h);
        if (!summary.empty()) summary += ' ';
        summary += tok;
      }
      return std::pair{h, summary};
    };

    auto [config_hash, config_summary] = compute_config_info(1);
    uint64_t legacy_config_hash = compute_config_info(0).first;

    uint64_t inputs_hash = kFnvOffset;
    inputs_hash = fnv1a(sys_string_to_string(path_str), inputs_hash);
    if (!input_list_str.empty()) {
      inputs_hash = fnv1a(sys_string_to_string(input_list_str), inputs_hash);
    }

    std::error_code stat_ec;
    fs::path const input_root{path_str};
    if (fs::is_regular_file(input_root, stat_ec)) {
      inputs_hash = fnv1a(std::to_string(fs::file_size(input_root, stat_ec)),
                          inputs_hash);
    }
    if (auto const t = fs::last_write_time(input_root, stat_ec); !stat_ec) {
      inputs_hash = fnv1a(std::to_string(t.time_since_epoch().count()),
                          inputs_hash);
    }

    options.checkpoint.dir = fs::path(checkpoint_dir_str);
    options.checkpoint.resume = checkpoint_resume;
    options.checkpoint.keep = checkpoint_keep;
    options.checkpoint.inputs_hash = inputs_hash;
    options.checkpoint.config_hash = config_hash;
    options.checkpoint.legacy_config_hash = legacy_config_hash;
    {
      std::string cmd;
      for (auto const& a : command_line) {
        if (!cmd.empty()) cmd += ' ';
        cmd += a;
      }
      options.checkpoint.command_line = std::move(cmd);
      options.checkpoint.config_summary = std::move(config_summary);
    }

    checkpoint_inputs_hash = inputs_hash;
    checkpoint_config_hash = config_hash;

    if (checkpoint_restart && !checkpoint_dir_str.empty()) {
      namespace fs = std::filesystem;
      for (auto const& name :
           {"phase1.journal", "phase1.journal.prev", "phase2.state",
            "phase2.state.prev", "checkpoint.manifest", "dedup_index.log",
            "dedup_index.meta"}) {
        std::error_code ec;
        fs::remove(options.checkpoint.dir / name, ec);
      }
      checkpoint_resume = false;
      LOG_INFO << "checkpoint restart requested: discarded existing checkpoint state in '"
               << checkpoint_dir_str << "'";
    }

    // When checkpointing is on by default (global de-duplication), resume
    // automatically if a matching journal from an interrupted build exists.
    if (!checkpoint_resume && !checkpoint_dir_str.empty()) {
      namespace fs = std::filesystem;
      auto const phase1_path = options.checkpoint.dir / "phase1.journal";
      auto const phase2_path = options.checkpoint.dir / "phase2.state";
      if (std::filesystem::exists(phase1_path) ||
          std::filesystem::exists(phase2_path)) {
        checkpoint_resume = true;
      }
    }

    options.checkpoint.resume = checkpoint_resume;

    if (!dedup_global.empty() && dedup_global != "off") {
      sf_config.global_dedup_persist_dir = options.checkpoint.dir;
      sf_config.global_dedup_resume = checkpoint_resume;

      // Periodically checkpoint the block-building phase as well, so an
      // interrupted build does not have to recompress already-written
      // blocks. Only meaningful with global de-duplication, which
      // serializes category streams.
      options.checkpoint.phase2 = true;
      if (!checkpoint_interval_str.empty()) {
        options.checkpoint.phase2_interval_bytes =
            parse_size_with_unit(checkpoint_interval_str);
      }
    }

    std::error_code dir_ec;
    fs::create_directories(options.checkpoint.dir, dir_ec);
    if (dir_ec) {
      LOG_ERROR << "cannot create checkpoint directory '" << checkpoint_dir_str
                << "': " << dir_ec.message();
      return 1;
    }

    LOG_INFO << "checkpointing enabled: " << checkpoint_dir_str
             << (checkpoint_resume ? " (resume)" : " (fresh)");
  }

  std::filesystem::path output(output_str);
  std::filesystem::path temp_output;

  std::variant<std::monostate, std::unique_ptr<output_stream>,
               std::ostringstream>
      os;

  // If a Phase 2 checkpoint exists for this job, resume by appending to the
  // already-written temporary image instead of starting over. The image is
  // truncated back to the last committed size so that anything written after
  // the checkpoint is discarded (it will be re-created during replay).
  bool resuming_output = false;
  uint64_t resume_image_size = 0;

  if (!checkpoint_dir_str.empty() && checkpoint_resume && output != "-" &&
      !options.debug_filter_function && !estimate_compression_memory) {
    auto const p2_path =
        std::filesystem::path(checkpoint_dir_str) / "phase2.state";
    auto tmp_path = output;
    tmp_path += ".tmp";
    std::error_code stat_ec;
    if (std::filesystem::exists(p2_path, stat_ec) &&
        std::filesystem::exists(tmp_path, stat_ec)) {
      try {
        auto st = writer::internal::read_phase2_state(p2_path);
        writer::internal::checkpoint_job_signature const expected{
            checkpoint_inputs_hash, checkpoint_config_hash};
        if ((st.signature == expected ||
             (st.signature.inputs_hash == expected.inputs_hash &&
              st.signature.config_hash ==
                  options.checkpoint.legacy_config_hash)) &&
            st.image_size > 0) {
          auto tmp_path = output;
          tmp_path += ".tmp";
          std::error_code sz_ec;
          auto const tmp_sz = std::filesystem::file_size(tmp_path, sz_ec);
          if (sz_ec) {
            LOG_ERROR << "cannot stat temporary output '" << tmp_path
                      << "': " << sz_ec.message()
                      << "; refusing to resume to avoid wasting work.";
            return 1;
          }
          if (tmp_sz < st.image_size) {
            LOG_ERROR << "temporary output '" << tmp_path << "' size ("
                      << tmp_sz << ") is smaller than checkpoint image size ("
                      << st.image_size
                      << "); refusing to resume to avoid wasting work. "
                         "Remove the checkpoint directory or use --checkpoint-restart.";
            return 1;
          }
          for (auto off : st.section_index) {
            if (off >= st.image_size) {
              LOG_ERROR << "checkpoint section index offset " << off
                        << " is outside checkpoint image size " << st.image_size
                        << "; checkpoint appears corrupt. Remove the checkpoint "
                           "directory or use --checkpoint-restart.";
              return 1;
            }
          }
          if (st.header_size > st.image_size) {
            LOG_ERROR << "checkpoint header_size " << st.header_size
                      << " exceeds image_size " << st.image_size
                      << "; checkpoint appears corrupt. Remove the checkpoint "
                         "directory or use --checkpoint-restart.";
            return 1;
          }
          resuming_output = true;
          resume_image_size = st.image_size;
        } else {
          std::string msg =
              "phase 2 checkpoint state does not match this job: " +
              p2_path.string();
          if (!st.command_line.empty()) {
            msg += "\n  checkpoint command: " + st.command_line;
          }
          if (!st.config_summary.empty()) {
            msg += "\n  checkpoint config:  " + st.config_summary;
          }
          if (!options.checkpoint.config_summary.empty()) {
            msg += "\n  current    config:  " + options.checkpoint.config_summary;
          }
          msg += "\n  checkpoint inputs_hash=" +
                 fmt::format("{:#x}", st.signature.inputs_hash) +
                 " config_hash=" +
                 fmt::format("{:#x}", st.signature.config_hash);
          msg += "\n  current    inputs_hash=" +
                 fmt::format("{:#x}", expected.inputs_hash) +
                 " config_hash=" +
                 fmt::format("{:#x}", expected.config_hash);
          msg +=
              "\nRefusing to resume to avoid wasting work. "
              "Fix the command/options to match, or remove the checkpoint "
              "directory / use --checkpoint-restart to start fresh.";
          LOG_ERROR << msg;
          return 1;
        }
      } catch (std::exception const& e) {
        std::string msg = "cannot read phase 2 checkpoint state '" +
                          p2_path.string() + "': " + e.what();
        msg +=
            "\nRefusing to resume to avoid wasting work. "
            "Remove the checkpoint directory or use --checkpoint-restart to "
            "start fresh if the checkpoint is corrupted.";
        LOG_ERROR << msg;
        return 1;
      }
    }
  }

  if (!resuming_output && !checkpoint_dir_str.empty() && checkpoint_resume &&
      output != "-" && !options.debug_filter_function &&
      !estimate_compression_memory) {
    auto const p2_path =
        std::filesystem::path(checkpoint_dir_str) / "phase2.state";
    auto tmp_path = output;
    tmp_path += ".tmp";
    std::error_code ec1, ec2;
    if (std::filesystem::exists(p2_path, ec1) &&
        !std::filesystem::exists(tmp_path, ec2)) {
      LOG_ERROR
          << "phase 2 checkpoint state exists but temporary output '"
          << tmp_path
          << "' is missing; refusing to resume to avoid wasting work. "
             "Remove the checkpoint directory or use --checkpoint-restart to "
             "start fresh.";
      return 1;
    }
  }

  if (!options.debug_filter_function && !estimate_compression_memory) {
    if (output != "-") {
      std::error_code ec_equiv;
      if (recompress && iol.file->equivalent(output, path, ec_equiv)) {
        LOG_ERROR << "refusing to overwrite input file system";
        return 1;
      }
      if (ec_equiv) {
        LOG_DEBUG << "file equivalence check failed: " << ec_equiv.message();
      }

      if (iol.file->exists(output) && !force_overwrite) {
        LOG_ERROR << "output file already exists, use --force to overwrite";
        return 1;
      }

      // Write to a temporary file and only replace the final output once the
      // image has been written and closed successfully. This guarantees that
      // the output path never contains a truncated image, even if the process
      // is killed or the machine crashes mid-run.
      temp_output = output;
      temp_output += ".tmp";

      std::error_code ec;

      if (resuming_output) {
        ec.clear();
        std::filesystem::resize_file(temp_output, resume_image_size, ec);
        if (ec) {
          LOG_ERROR << "cannot truncate '" << temp_output << "' to resume at "
                    << resume_image_size << " bytes: " << ec.message();
          return 1;
        }
        LOG_INFO << "resuming build: appending to existing image ("
                 << size_with_unit(resume_image_size) << ")";
      } else {
        std::error_code rec;
        std::filesystem::remove(temp_output, rec);
      }
    } else {
      no_superblock_init = true;
      ensure_binary_mode(iol.out);
    }
  } else {
    os.emplace<std::ostringstream>();
  }

  options.enable_history = !no_history;
  rw_opts.enable_history = !no_history;

  if (options.enable_history) {
    options.history.with_timestamps = !no_history_timestamps;
    rw_opts.history.with_timestamps = !no_history_timestamps;
    options.history.timestamp = source_date_epoch;

    if (!no_history_command_line) {
      options.command_line_arguments = command_line;
      rw_opts.command_line_arguments = command_line;
    }
  }

  if (!categorizer_list.empty()) {
    auto categorizers =
        split_to<std::vector<std::string>>(categorizer_list.value(), ',');

    options.inode.categorizer_mgr =
        std::make_shared<writer::categorizer_manager>(lgr, path);

    try {
      for (auto const& name : categorizers) {
        options.inode.categorizer_mgr->add(
            catreg.create(lgr, name, vm, iol.file));
      }
    } catch (std::exception const& e) {
      LOG_ERROR << "could not create categorizer: " << e.what();
      return 1;
    }
  }

  std::optional<reader::filesystem_v2> input_filesystem;
  std::shared_ptr<writer::category_resolver> cat_resolver;

  if (recompress) {
    try {
      input_filesystem.emplace(
          lgr, *iol.os, path,
          reader::filesystem_options{
              .image_offset = reader::filesystem_options::IMAGE_OFFSET_AUTO});
    } catch (std::exception const& e) {
      LOG_ERROR << "could not open input filesystem: " << e.what();
      return 1;
    }

    if (input_filesystem->version() > FS_VERSION_CURRENT) {
      if (!no_backwards_compat) {
        LOG_WARN
            << "disabling backwards compatibility for input filesystem version "
            << input_filesystem->version();
        no_backwards_compat = true;
      }
    }

    if (!remove_header) {
      if (auto const off = input_filesystem->image_offset(); off > 0) {
        image_offset = static_cast<file_size_t>(off);
      }
    }

    if (!no_check) {
      LOG_INFO << "checking input filesystem...";

      {
        auto tv = LOG_TIMED_VERBOSE;

        if (auto res = input_filesystem->check(
                reader::filesystem_check_level::CHECKSUM);
            !res.passed()) {
          LOG_ERROR << "input filesystem is corrupt: detected "
                    << res.error_count << " error(s)";
          return 1;
        }

        tv << "checked input filesystem";
      }
    }

    cat_resolver = std::make_shared<writer::filesystem_block_category_resolver>(
        input_filesystem->get_all_block_categories());

    for (auto const& cat : rw_opts.recompress_categories) {
      if (!cat_resolver->category_value(cat)) {
        LOG_ERROR << "no category '" << cat << "' in input filesystem";
        return 1;
      }
    }
  } else {
    cat_resolver = options.inode.categorizer_mgr;
  }

  size_t mem_limit = 0;

  if (!estimate_compression_memory) {
    {
      auto const output_block_size = recompress && !change_block_size
                                         ? input_filesystem->block_size()
                                         : UINT64_C(1)
                                               << sf_config.block_size_bits;

      if (memory_limit == "auto") {
        mem_limit = compute_memory_limit(output_block_size, num_workers);
        LOG_VERBOSE << "using memory limit of " << size_with_unit(mem_limit);
      } else {
        mem_limit = parse_size_with_unit(memory_limit);
      }

      // TODO:
      if (auto const min_memory_req = num_workers * output_block_size;
          mem_limit < min_memory_req /* && compression != "null" */) {
        LOG_WARN << "low memory limit (" << size_with_unit(mem_limit)
                 << "), need " << size_with_unit(min_memory_req)
                 << " to efficiently compress "
                 << size_with_unit(output_block_size) << " blocks with "
                 << num_workers << " threads";
      }
    }
  }

  std::unordered_set<std::string_view> accepted_categories;

  for (auto const& name : catreg.categorizer_names()) {
    stream_logger lgr(iol.term, iol.err, *iol.os);
    auto categorizer = catreg.create(lgr, name, vm, iol.file);
    for (auto cat : categorizer->categories()) {
      accepted_categories.insert(cat);
    }
  }

  writer::category_parser cp(cat_resolver, accepted_categories);

  writer::fragment_order_parser order_parser(lgr, iol.file);

  try {
    {
      writer::contextual_option_parser cop(
          "--order", options.inode.fragment_order, cp, order_parser);
      cop.parse(defaults.order);
      cop.parse(order);
      categorizer_list.add_implicit_defaults(cop);
      LOG_VERBOSE << cop.as_string();
    }

    {
      writer::contextual_option_parser cop("--max-lookback-blocks",
                                           sf_config.max_active_blocks, cp,
                                           max_lookback_parser);
      sf_config.max_active_blocks.set_default(kDefaultMaxActiveBlocks);
      cop.parse(max_lookback_blocks);
      categorizer_list.add_implicit_defaults(cop);
      LOG_VERBOSE << cop.as_string();
    }

    {
      writer::contextual_option_parser cop("--window-size",
                                           sf_config.blockhash_window_size, cp,
                                           window_size_parser);
      sf_config.blockhash_window_size.set_default(defaults.window_size);
      cop.parse(window_size);
      categorizer_list.add_implicit_defaults(cop);
      LOG_VERBOSE << cop.as_string();
    }

    {
      writer::contextual_option_parser cop("--window-step",
                                           sf_config.window_increment_shift, cp,
                                           window_step_parser);
      sf_config.window_increment_shift.set_default(defaults.window_step);
      cop.parse(window_step);
      categorizer_list.add_implicit_defaults(cop);
      LOG_VERBOSE << cop.as_string();
    }

    {
      writer::contextual_option_parser cop("--bloom-filter-size",
                                           sf_config.bloom_filter_size, cp,
                                           bloom_filter_size_parser);
      sf_config.bloom_filter_size.set_default(kDefaultBloomFilterSize);
      cop.parse(bloom_filter_size);
      categorizer_list.add_implicit_defaults(cop);
      LOG_VERBOSE << cop.as_string();
    }
  } catch (std::exception const& e) {
    LOG_ERROR << e.what();
    return 1;
  }

  sf_config.enable_sparse_files = !no_sparse_files;
  options.metadata.enable_sparse_files = !no_sparse_files;

  if (!dedup_global.empty() && dedup_global != "off") {
    try {
      auto const chunk_size = parse_size_with_unit(dedup_global);
      auto const block_size =
          file_size_t{1} << sf_config.block_size_bits;

      if (chunk_size == 0) {
        throw std::runtime_error(
            "invalid chunk size for --dedup-global: " + dedup_global);
      }
      if ((chunk_size & (chunk_size - 1)) != 0) {
        throw std::runtime_error(fmt::format(
            "chunk size for --dedup-global must be a power of two: {}",
            dedup_global));
      }
      if (chunk_size < 1) {
        throw std::runtime_error(
            fmt::format("chunk size for --dedup-global must be at least 1: "
                        "{}",
                        dedup_global));
      }
      if (chunk_size * 4 > block_size) {
        throw std::runtime_error(fmt::format(
            "chunk size for --dedup-global must be at most a quarter of the "
            "block size ({}): {}",
            size_with_unit(block_size), dedup_global));
      }

      sf_config.global_dedup_chunk_size = chunk_size;

      // Parse --min/--max for multi-pass hierarchical CDC.
      if (!dedup_min_str.empty() || !dedup_max_str.empty()) {
        size_t min_size = chunk_size;
        size_t max_size = chunk_size;

        if (!dedup_min_str.empty()) {
          min_size = parse_size_with_unit(dedup_min_str);
          if (min_size < 1 || (min_size & (min_size - 1)) != 0) {
            throw std::runtime_error(
                fmt::format("--min must be a power of two >= 1: {}",
                            dedup_min_str));
          }
        }
        if (!dedup_max_str.empty()) {
          max_size = parse_size_with_unit(dedup_max_str);
          if (max_size < 1 || (max_size & (max_size - 1)) != 0) {
            throw std::runtime_error(
                fmt::format("--max must be a power of two >= 1: {}",
                            dedup_max_str));
          }
        }

        if (max_size < min_size) {
          throw std::runtime_error(fmt::format(
              "--max ({}) must be >= --min ({})", size_with_unit(max_size),
              size_with_unit(min_size)));
        }
        if (max_size * 4 > static_cast<size_t>(block_size)) {
          throw std::runtime_error(fmt::format(
              "--max must be at most a quarter of the block size ({}): {}",
              size_with_unit(block_size), size_with_unit(max_size)));
        }

        sf_config.global_dedup_chunk_size = min_size;
        sf_config.global_dedup_max_chunk_size = max_size;

        if (max_size > min_size) {
          LOG_INFO << "global dedup multi-pass enabled: levels from "
                   << size_with_unit(max_size) << " down to "
                   << size_with_unit(min_size);

          if (min_size < 256) {
            auto const chunks_per_gib = (UINT64_C(1) << 30) / min_size;
            LOG_WARN << "WARNING: --min " << size_with_unit(min_size)
                     << " may produce ~" << chunks_per_gib
                     << " chunks per GiB; compression and extraction may be "
                        "very slow";
          }
        }
      }

      if (recompress) {
        LOG_ERROR
            << "cannot use --dedup-global with --recompress: recompression "
               "does not segment data";
        return 1;
      }

      for (auto const* opt :
           {"max-lookback-blocks", "window-size", "window-step",
            "bloom-filter-size"}) {
        if (vm.count(opt)) {
          LOG_WARN << "--" << opt
                   << " has no effect when --dedup-global is enabled";
        }
      }

      LOG_INFO << "global deduplication enabled (target chunk size "
               << size_with_unit(chunk_size)
               << (sf_config.global_dedup_max_chunk_size >
                           static_cast<size_t>(chunk_size)
                       ? ", multi-pass from " +
                             size_with_unit(sf_config.global_dedup_max_chunk_size)
                       : "")
               << "), categories will be "
               << "segmented sequentially for reproducibility";

      if (!file_dedup) {
        options.hash_files = false;
        LOG_INFO << "file-level deduplication disabled (use --file-dedup to "
                    "re-enable)";
      }
    } catch (std::exception const& e) {
      LOG_ERROR << e.what();
      return 1;
    }
  }

  if (!max_index_memory_str.empty()) {
    sf_config.max_index_memory = parse_size_with_unit(max_index_memory_str);
    if (sf_config.max_index_memory > 0) {
      LOG_INFO << "global dedup index memory limit: "
               << size_with_unit(sf_config.max_index_memory)
               << " (entries spill to disk when exceeded)";
    }
  }

  if (!hash_batch_bytes_str.empty()) {
    sf_config.hash_batch_bytes = parse_size_with_unit(hash_batch_bytes_str);
  } else if (sf_config.max_index_memory > 0 &&
             sf_config.max_index_memory < (size_t{256} * 1024 * 1024)) {
    sf_config.hash_batch_bytes = sf_config.max_index_memory;
  }
  if (sf_config.hash_batch_bytes == 0) {
    sf_config.hash_batch_bytes = size_t{256} * 1024 * 1024;
  }
  if (sf_config.hash_batch_bytes > 0 && !estimate_compression_memory) {
    LOG_INFO << "global dedup hash batch size: "
             << size_with_unit(sf_config.hash_batch_bytes);
  }

  sf_config.dedup_pipeline = dedup_pipeline && sf_config.global_dedup_chunk_size.has_value();
  if (!dedup_queue_bytes_str.empty()) {
    sf_config.dedup_queue_bytes = parse_size_with_unit(dedup_queue_bytes_str);
  }
  if (sf_config.dedup_queue_bytes == 0) {
    sf_config.dedup_queue_bytes = size_t{512} * 1024 * 1024;
  }
  if (sf_config.dedup_pipeline) {
    if (!checkpoint_dir_str.empty()) {
      sf_config.dedup_spill_dir = std::filesystem::path(checkpoint_dir_str) / "dedup-spill";
    } else if (!output_str.empty() && sys_string_to_string(output_str) != "-") {
      sf_config.dedup_spill_dir = std::filesystem::path(sys_string_to_string(output_str) + ".dedup-spill");
    } else {
      sf_config.dedup_spill_dir = std::filesystem::temp_directory_path() / "mkdwarfs-dedup-spill";
    }
    std::error_code spill_ec;
    std::filesystem::create_directories(sf_config.dedup_spill_dir, spill_ec);
    if (spill_ec) {
      LOG_WARN << "cannot create dedup spill dir '" << sf_config.dedup_spill_dir.string()
               << "': " << spill_ec.message() << "; falling back to legacy dedup";
      sf_config.dedup_pipeline = false;
    } else {
      LOG_INFO << "global dedup pipeline enabled: queue="
               << size_with_unit(sf_config.dedup_queue_bytes)
               << ", spill=" << sf_config.dedup_spill_dir.string();
    }
  }
  sf_config.dedup_pipeline_multipass =
      sf_config.dedup_pipeline && dedup_pipeline_multipass &&
      sf_config.global_dedup_max_chunk_size > 0;
  if (dedup_pipeline_multipass && !sf_config.dedup_pipeline_multipass) {
    LOG_WARN << "--dedup-pipeline-multipass requires --dedup-pipeline and multi-pass --dedup-global min/max; ignoring";
  } else if (sf_config.dedup_pipeline_multipass) {
    LOG_INFO << "global dedup pipeline multipass enabled (experimental)";
  }
  sf_config.dedup_staged_pipeline =
      sf_config.dedup_pipeline && dedup_staged_pipeline;
  if (dedup_staged_pipeline && !sf_config.dedup_staged_pipeline) {
    LOG_WARN << "--dedup-staged-pipeline requires --dedup-pipeline; ignoring";
  } else if (sf_config.dedup_staged_pipeline) {
    LOG_INFO << "global dedup staged pipeline enabled (experimental): CDC+hash will complete before probe+commit";
  }

  block_compressor schema_bc(schema_compression);
  block_compressor metadata_bc(metadata_compression);
  block_compressor history_bc(history_compression);

  thread_pool compress_pool(lgr, *iol.os, "compress", num_workers,
                            std::numeric_limits<size_t>::max(),
                            compress_niceness);

  uint64_t const image_size_alignment =
      vm.count("image-size-alignment")
          ? parse_size_with_unit(image_size_alignment_str)
          : 1;

  if (!std::has_single_bit(image_size_alignment)) {
    LOG_ERROR
        << "the argument to '--image-size-alignment' must be a power of 2";
    return 1;
  }

  if (vm.count("label") && clear_label) {
    LOG_ERROR << "'--label' and '--clear-label' are mutually exclusive";
    return 1;
  }

  bool const want_attr_digest = superblock_digests_str == "auto" ||
                                superblock_digests_str == "both" ||
                                superblock_digests_str == "attr";
  bool const want_tree_digest = superblock_digests_str == "auto" ||
                                superblock_digests_str == "both" ||
                                superblock_digests_str == "tree";
  if (superblock_digests_str != "auto" && superblock_digests_str != "both" &&
      superblock_digests_str != "none" && superblock_digests_str != "attr" &&
      superblock_digests_str != "tree") {
    LOG_ERROR << "invalid '--superblock-digests' mode: "
              << superblock_digests_str;
    return 1;
  }

  if (!no_backwards_compat) {
    if (vm.count("label")) {
      LOG_ERROR << "the '--label' option requires '--no-backwards-compat'";
      return 1;
    }
    if (vm.count("uuid")) {
      LOG_ERROR << "the '--uuid' option requires '--no-backwards-compat'";
      return 1;
    }
    if (clear_label) {
      LOG_ERROR << "'--clear-label' requires '--no-backwards-compat'";
      return 1;
    }
    if (superblock_digests_str != "auto" && superblock_digests_str != "none") {
      LOG_ERROR << "'--superblock-digests' requires a superblock";
      return 1;
    }
    no_superblock = true;
  }

  if (no_superblock) {
    if (clear_label) {
      LOG_ERROR << "'--clear-label' cannot be used with '--no-superblock'";
      return 1;
    }
    if (superblock_digests_str != "auto" &&
        (want_attr_digest || want_tree_digest)) {
      LOG_ERROR << "cannot request digests without a superblock";
      return 1;
    }
    if (vm.count("label")) {
      LOG_ERROR << "the '--label' option cannot be used with '--no-superblock'";
      return 1;
    }
    if (vm.count("uuid")) {
      LOG_ERROR << "the '--uuid' option cannot be used with '--no-superblock'";
      return 1;
    }
  } else {
    try {
      if (reproducible) {
        uuid_str = superblock_editor::kUuidNil;
      } else if (!vm.count("uuid")) {
        if (recompress && input_filesystem && input_filesystem->has_superblock()) {
          uuid_str = "keep";
        } else {
          uuid_str = superblock_editor::kUuidRandom;
        }
      }

      if (uuid_str == "keep") {
        if (!recompress) {
          LOG_ERROR << "'--uuid=keep' can only be used when recompressing an "
                       "existing filesystem";
          return 1;
        }
        if (!input_filesystem || !input_filesystem->has_superblock()) {
          LOG_ERROR << "'--uuid=keep' requires a source superblock";
          return 1;
        }
        if (auto existing_uuid = input_filesystem->filesystem_uuid()) {
          uuid_str = *existing_uuid;
        } else {
          uuid_str = superblock_editor::kUuidNil;
        }
      }
    } catch (std::exception const& e) {
      LOG_ERROR << "invalid UUID: " << e.what();
      return 1;
    }
  }

  writer::filesystem_writer_options fswopts;
  fswopts.max_queue_size = mem_limit;
  fswopts.worst_case_block_size = UINT64_C(1) << sf_config.block_size_bits;
  fswopts.remove_header = remove_header;
  fswopts.no_section_index = no_section_index;
  fswopts.no_superblock = no_superblock;
  fswopts.no_backwards_compat = no_backwards_compat;

  if (vm.count("image-size-alignment")) {
    fswopts.image_size_alignment = image_size_alignment;
  } else if (input_filesystem.has_value()) {
    fswopts.image_size_alignment = input_filesystem->image_size_alignment();
  }

  if (!no_superblock) {
    fswopts.uuid = uuid_str;
  }

  if (vm.count("label")) {
    fswopts.fs_label = sys_string_to_string(fs_label);
  } else if (!clear_label && input_filesystem.has_value()) {
    fswopts.fs_label = input_filesystem->filesystem_label();
  }

  if (!no_superblock) {
    try {
      superblock_editor::builder().set_fs_label(fswopts.fs_label);
    } catch (std::exception const& e) {
      LOG_ERROR << "invalid filesystem label: " << e.what();
      return 1;
    }
  }

  if (recompress && input_filesystem.has_value()) {
    auto digests = input_filesystem->digests();

    if (rebuild_metadata || change_block_size) {
      digests.attr_digest.reset();
    }

    if (!want_attr_digest) {
      digests.attr_digest.reset();
    }

    if (!want_tree_digest) {
      digests.tree_digest.reset();
    }

    if (digests.attr_digest || digests.tree_digest) {
      fswopts.digests = digests;
    }
  }

  if (!no_superblock && no_superblock_init &&
      (superblock_digests_str == "attr" || superblock_digests_str == "tree" ||
       superblock_digests_str == "both")) {
    bool const have_attr = fswopts.digests && fswopts.digests->attr_digest;
    bool const have_tree = fswopts.digests && fswopts.digests->tree_digest;

    if ((want_attr_digest && !have_attr) || (want_tree_digest && !have_tree)) {
      LOG_ERROR << "requested superblock digests cannot be produced without "
                   "post-write initialization";
      return 1;
    }
  }

  writer::categorized_option<block_compressor> compression_opt;
  writer::contextual_option_parser cop("--compression", compression_opt, cp,
                                       compressor_parser);
  compression_opt.set_default(
      block_compressor(std::string(defaults.data_compression)));

  try {
    cop.parse(compression);
    categorizer_list.add_implicit_defaults(cop);
    LOG_VERBOSE << cop.as_string();

    if (estimate_compression_memory) {
      auto bc = compression_opt.get();
      auto mem_req = bc.estimate_memory_usage(fswopts.worst_case_block_size);
      iol.out << bc.describe() << " will use up to " << size_with_unit(mem_req)
              << " per worker thread to compress "
              << size_with_unit(fswopts.worst_case_block_size) << " blocks\n";
      return 0;
    }

    {
      auto bc = compression_opt.get();
      if (!bc.metadata_requirements().empty()) {
        throw std::runtime_error(
            fmt::format("compression '{}' cannot be used without a category: "
                        "metadata requirements not met",
                        bc.describe()));
      }
    }

    if (!recompress) {
      compression_opt.visit_contextual([catmgr = options.inode.categorizer_mgr](
                                           auto cat,
                                           block_compressor const& bc) {
        try {
          catmgr->set_metadata_requirements(cat, bc.metadata_requirements());
        } catch (std::exception const& e) {
          throw std::runtime_error(
              fmt::format("compression '{}' cannot be used for category '{}': "
                          "metadata requirements not met ({})",
                          bc.describe(), catmgr->category_name(cat), e.what()));
        }
      });
    }
  } catch (std::exception const& e) {
    LOG_ERROR << e.what();
    return 1;
  }

  if (!options.debug_filter_function && !estimate_compression_memory &&
      output != "-") {
    std::error_code ec;
    auto stream = resuming_output
                      ? iol.file->open_output_binary_append(temp_output, ec)
                      : iol.file->open_output_binary(temp_output, ec);

    if (ec) {
      LOG_ERROR << "cannot open output file '" << temp_output
                << "': " << ec.message();
      return 1;
    }

    assert(stream);

    if (!resuming_output) {
      LOG_VERBOSE << "writing output to temporary file '" << temp_output
                  << "' (moved to '" << output << "' on success)";
    }

    os.emplace<std::unique_ptr<output_stream>>(std::move(stream));
  }

  std::optional<writer::filesystem_writer> fsw;

  try {
    std::ostream& fsw_os =
        os |
        match{[&](std::monostate) -> std::ostream& { return iol.out; },
              [&](std::unique_ptr<output_stream>& os) -> std::ostream& {
                return os->os();
              },
              [&](std::ostringstream& oss) -> std::ostream& { return oss; }};

    fsw.emplace(fsw_os, lgr, compress_pool, prog, fswopts,
                (resuming_output || !header_ifs) ? nullptr : &header_ifs->is());

    fsw->add_section_compressor(section_type::METADATA_V2_SCHEMA, schema_bc);
    fsw->add_section_compressor(section_type::METADATA_V2, metadata_bc);
    fsw->add_section_compressor(section_type::HISTORY, history_bc);

    {
      auto bc = compression_opt.get();
      fsw->add_default_compressor(std::move(bc));
    }

    if (recompress) {
      compression_opt.visit_contextual(
          [&fsw](auto cat, block_compressor const& bc) {
            fsw->add_category_compressor(cat, bc);
          });
    } else {
      compression_opt.visit_contextual([&fsw](auto cat,
                                              block_compressor const& bc) {
        fsw->add_category_compressor(cat, bc);
      });
    }
  } catch (std::exception const& e) {
    LOG_ERROR << e.what();
    return 1;
  }

  auto ti = LOG_TIMED_INFO;

  try {
    if (recompress) {
      if (rebuild_metadata || change_block_size) {
        rw_opts.rebuild_metadata = options.metadata;
        rw_opts.rebuild_metadata->source_os_hint = source_os_hint;
      }
      if (change_block_size) {
        rw_opts.change_block_size = UINT64_C(1) << sf_config.block_size_bits;
      }
      utility::rewrite_filesystem(lgr, *input_filesystem, *fsw, *cat_resolver,
                                  rw_opts, extra_deps);
    } else {
      writer::segmenter_factory sf(lgr, prog, options.inode.categorizer_mgr,
                                   sf_config);

      thread_pool scanner_pool(lgr, *iol.os, "scanner", num_scanner_workers);

      std::signal(SIGINT, [](int) {
        dwarfs::writer::internal::checkpoint_interrupt_requested.store(true);
      });
      std::signal(SIGTERM, [](int) {
        dwarfs::writer::internal::checkpoint_interrupt_requested.store(true);
      });

      writer::scanner s(lgr, scanner_pool, sf, *iol.os, options);

      if (rule_filter) {
        s.add_filter(std::move(rule_filter));
      }

      std::vector<writer::scan_source> sources;

      if (!source_path_strs.empty()) {
        sources.reserve(source_path_strs.size());

        for (auto const& source_str : source_path_strs) {
          if (source_str.empty()) {
            iol.err << "error: empty source path\n";
            return 1;
          }

          std::filesystem::path source_path(source_str);
          bool const contents = source_str.back() == static_cast<sys_char>('/') ||
#ifdef _WIN32
                                source_str.back() == static_cast<sys_char>('\\') ||
#endif
                                source_path.filename() == ".";

          if (source_path.is_relative()) {
            source_path = iol.os->current_path() / source_path;
          }

          if (contents) {
            source_path = iol.os->canonical(source_path);
            if (source_path.has_relative_path() && !source_path.has_filename()) {
              source_path = source_path.parent_path();
            }
          } else {
            source_path = source_path.lexically_normal();
          }

          sources.push_back({.path = std::move(source_path),
                             .mode = contents ? writer::scan_source_mode::contents
                                              : writer::scan_source_mode::entry});
        }
      } else if (input_list_reader) {
        sources.push_back({.path = path,
                           .input_entries = std::move(input_list_reader),
                           .mode = writer::scan_source_mode::contents});
        if (synthetic_time) {
          sources.back().synthetic_time = synthetic_time;
        }
      } else if (plain_input_list) {
        for (auto const& p : *plain_input_list) {
          sources.push_back({.path = p, .mode = writer::scan_source_mode::entry});
        }
      } else {
        sources.push_back({.path = path, .mode = writer::scan_source_mode::contents});
      }

      s.scan(*fsw,
             {.sources = std::move(sources),
              .fa = iol.file,
              .extra_deps = extra_deps,
              .root_metadata = std::move(root_metadata),
              .root_attributes = root_attributes},
             prog);

      options.inode.categorizer_mgr.reset();
    }
  } catch (dwarfs::error const& e) {
    LOG_ERROR << exception_str(e);
    return 1;
  } catch (std::exception const& e) {
    LOG_ERROR << exception_str(e);
    return 1;
  }

  if (!debug_filter_entries.empty()) {
    auto const mode = debug_filter_modes.at(debug_filter);
    std::ranges::sort(debug_filter_entries, std::less<>{},
                      &writer::debug_filter_entry::path);
    for (auto const& entry : debug_filter_entries) {
      debug_filter_output(iol.out, entry, mode);
    }
  }

  if (!options.debug_filter_function) {
    std::error_code ec;
    auto cpu_time = compress_pool.get_cpu_time(ec);
    if (ec) {
      LOG_WARN << "could not measure CPU time: " << ec.message();
    } else {
      LOG_INFO << "compression CPU time: " << time_with_unit(cpu_time);
    }
  }

  {
    auto ec = os | match{[](std::monostate) -> int { return 0; },
                         [&](std::unique_ptr<output_stream>& os) -> int {
                           std::error_code ec;
                           os->close(ec);
                           if (ec) {
                             LOG_ERROR << "failed to close output file '"
                                       << output << "': " << ec.message();
                             return 1;
                           }
                           os.reset();
                           return 0;
                         },
                         [](std::ostringstream& oss [[maybe_unused]]) -> int {
                           assert(oss.str().empty());
                           return 0;
                         }};

    if (ec != 0) {
      return ec;
    }
  }

  if (!no_superblock && !no_superblock_init) {
    try {
      auto& init_path = temp_output.empty() ? output : temp_output;
      superblock_editor ed;
      auto ios = iol.file->open(init_path, std::ios::in | std::ios::out |
                                               std::ios::binary);
      auto& stream = ios->ios();

      if (image_offset) {
        stream.seekg(static_cast<std::streamoff>(*image_offset), std::ios::beg);
      }

      ed.read(stream);

      stream.seekg(0, std::ios::end);
      ed.init_fs_size(stream.tellg() - ed.image_offset());

      bool const need_attr = want_attr_digest && !ed.attr_digest();
      bool const need_tree = want_tree_digest && !ed.tree_digest();

      if (need_attr || need_tree) {
        reader::filesystem_v2 fs(
            lgr, *iol.os, init_path,
            reader::filesystem_options{
                .image_offset = reader::filesystem_options::IMAGE_OFFSET_AUTO});

        reader::filesystem_digests_config const cfg{
            .compute_tree_digest = need_tree,
            .num_worker_threads = num_workers,
        };

        auto const digests =
            reader::compute_filesystem_digests(lgr, *iol.os, fs, cfg);

        if (ed.digest_algo() == digest_algorithm::UNINITIALIZED) {
          ed.set_digests(digests.algorithm, digests.scheme_version,
                         need_attr ? std::optional{digests.attr_digest.span()}
                                   : std::nullopt,
                         need_tree ? std::optional{digests.tree_digest.span()}
                                   : std::nullopt);
        } else {
          if (ed.digest_algo() != digests.algorithm ||
              ed.digest_scheme_version() != digests.scheme_version) {
            throw std::runtime_error(
                "unsupported digest algorithm or scheme version");
          }

          if (need_attr) {
            ed.set_attr_digest(digests.attr_digest.span());
          }

          if (need_tree) {
            ed.set_tree_digest(digests.tree_digest.span());
          }
        }
      }

      ed.update(stream);

      ios->close();
    } catch (std::exception const& e) {
      LOG_ERROR << "failed to update superblock: " << e.what();
      return 1;
    }
  }

  // The image was written and closed successfully, so it is safe to make it
  // visible under its final name now.
  if (!temp_output.empty()) {
    std::error_code ec;
    replace_file_atomically(iol, temp_output, output, ec);
    if (ec) {
      LOG_ERROR << "failed to move '" << temp_output << "' to '" << output
                << "': " << ec.message();
      return 1;
    }
  }

  if (!options.checkpoint.dir.empty() && !options.checkpoint.keep) {
    std::error_code ec;
    std::filesystem::remove(options.checkpoint.dir / "phase1.journal", ec);
    std::filesystem::remove(options.checkpoint.dir / "phase2.state", ec);
    std::filesystem::remove(options.checkpoint.dir / "dedup_index.log", ec);
    std::filesystem::remove(options.checkpoint.dir / "dedup_index.meta", ec);
    std::filesystem::remove_all(options.checkpoint.dir, ec);
  }

  auto errors = prog.errors();

  if (!options.debug_filter_function) {
    std::ostringstream err;

    if (errors) {
      err << "with " << errors << " error";
      if (errors > 1) {
        err << "s";
      }
    } else {
      err << "without errors";
    }

    ti << "filesystem " << (recompress ? "rewritten " : "created ")
       << err.str();
  }

  return errors > 0 ? 2 : 0;
}

} // namespace dwarfs::tool
