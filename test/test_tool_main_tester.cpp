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
#include <cstdint>
#include <cstring>
#include <fstream>

#include <fmt/format.h>

#include <xxhash.h>

#include <dwarfs/reader/filesystem_v2.h>
#include <dwarfs/reader/fsinfo_options.h>
#include <dwarfs/string.h>
#include <dwarfs/util.h>

#include <dwarfs_tool_main.h>

#include "test_logger.h"
#include "test_tool_main_tester.h"

namespace dwarfs::test {

namespace fs = std::filesystem;

namespace {

struct locale_setup_helper {
  locale_setup_helper() { setup_default_locale(); }
};

inline void setup_locale() { static locale_setup_helper helper; }

void add_root_dir_to(test::os_access_mock& os) {
  os.add("", {1, 040755, 1, 0, 0, 10, kNoRdev, 0, 0, 0});
}

std::shared_ptr<test::os_access_mock>
make_image_os(std::string image, std::string const& image_file) {
  auto os = std::make_shared<test::os_access_mock>();
  add_root_dir_to(*os);
  os->add_file(image_file, std::move(image));
  return os;
}

template <typename Tester>
Tester
make_tester_with_image(std::string image, std::string const& image_file) {
  auto t = Tester{make_image_os(image, image_file)};
  t.fa->set_file(image_file, std::move(image));
  return t;
}

} // namespace

fs::path const test_dir = fs::path(TEST_DATA_DIR).make_preferred();
fs::path const audio_data_dir = test_dir / "pcmaudio";
fs::path const fits_data_dir = test_dir / "fits";
fs::path const binary_data_dir = test_dir / "binary";

std::ostream& operator<<(std::ostream& os, input_mode m) {
  switch (m) {
  case input_mode::from_file:
    os << "from_file";
    break;
  case input_mode::from_stdin:
    os << "from_stdin";
    break;
  }
  return os;
}

std::ostream& operator<<(std::ostream& os, path_type m) {
  switch (m) {
  case path_type::relative:
    os << "relative";
    break;
  case path_type::absolute:
    os << "absolute";
    break;
  case path_type::mixed:
    os << "mixed";
    break;
  }
  return os;
}

tester_common::tester_common(main_ptr_t mp, std::string toolname,
                             std::shared_ptr<test::os_access_mock> pos)
    : fa{std::make_shared<test::test_file_access>()}
    , os{std::move(pos)}
    , iol{std::make_unique<test::test_iolayer>(os, fa)}
    , main_{mp}
    , toolname_{std::move(toolname)} {
  setup_locale();
}

int tester_common::run(std::vector<std::string> args) {
  args.insert(args.begin(), toolname_);
  return tool::main_adapter(main_)(args, iol->get());
}

int tester_common::run(std::initializer_list<std::string> args) {
  return run(std::vector<std::string>(args));
}

int tester_common::run(std::string const& args) {
  return run(test::parse_args(args));
}

void tester_common::add_root_dir() { add_root_dir_to(*os); }

std::string tester_common::get_file(std::string const& path) const {
  auto contents = fa->get_file(path);
  if (!contents) {
    throw std::runtime_error("file not found: " + path);
  }
  return std::move(contents.value());
}

std::string
tester_common::set_input_list(input_mode mode, std::string const& list) {
  switch (mode) {
  case input_mode::from_file: {
    std::string const input_file{"input_list.txt"};
    fa->set_file(input_file, list);
    return input_file;
  }

  case input_mode::from_stdin:
    iol->set_in(list);
    return "-";
  }

  throw std::runtime_error("invalid input mode");
}

std::string tester_common::safe_log_level_opt(logger::level_type level) const {
  level = std::min(level, kMaxSupportedLogLevel);
  return "--log-level=" + std::string{logger::level_name(level)};
}

mkdwarfs_tester::mkdwarfs_tester(std::shared_ptr<test::os_access_mock> pos)
    : tester_common(tool::mkdwarfs_main, "mkdwarfs", std::move(pos)) {}

mkdwarfs_tester::mkdwarfs_tester()
    : mkdwarfs_tester(test::os_access_mock::create_test_instance()) {}

mkdwarfs_tester mkdwarfs_tester::create_empty() {
  return mkdwarfs_tester(std::make_shared<test::os_access_mock>());
}

mkdwarfs_tester
mkdwarfs_tester::create_with_image(std::string image,
                                   std::string const& image_file) {
  return make_tester_with_image<mkdwarfs_tester>(std::move(image), image_file);
}

void tester_common::add_stream_logger(std::ostream& st,
                                      logger::level_type level) {
  level = std::min(level, kMaxSupportedLogLevel);
  lgr = std::make_unique<stream_logger>(std::make_shared<test::test_terminal>(),
                                        st, *os,
                                        logger_options{.threshold = level});
}

void mkdwarfs_tester::add_special_files(bool with_regular_files) {
  if (with_regular_files) {
    static constexpr file_stat::off_type const size = 10;
    std::string data(size, 'x');
    os->add("suid", {1001, 0104755, 1, 0, 0, size, kNoRdev, 3333, 2222, 1111},
            data);
    os->add("sgid", {1002, 0102755, 1, 0, 0, size, kNoRdev, 0, 0, 0}, data);
    os->add("sticky", {1003, 0101755, 1, 0, 0, size, kNoRdev, 0, 0, 0}, data);
  }
  os->add("block", {1004, 060666, 1, 0, 0, 0, {0, 77}, 0, 0, 0}, std::string{});
  os->add("sock", {1005, 0140666, 1, 0, 0, 0, kNoRdev, 0, 0, 0}, std::string{});
}

std::vector<std::pair<fs::path, std::string>>
mkdwarfs_tester::add_random_file_tree(random_file_tree_options const& opt) {
  size_t max_size{128 * static_cast<size_t>(opt.avg_size)};
  std::mt19937_64 rng{42};
  std::exponential_distribution<> size_dist{1 / opt.avg_size};
  std::uniform_int_distribution<> path_comp_size_dist{0, opt.max_name_len};
  std::uniform_int_distribution<> invalid_dist{0, 1};
  std::vector<std::pair<fs::path, std::string>> paths;

  auto random_path_component = [&] {
    auto size = path_comp_size_dist(rng);
    if (opt.with_invalid_utf8 && invalid_dist(rng) == 0) {
      return test::create_random_string(size, 96, 255, rng);
    }
    return test::create_random_string(size, 'A', 'Z', rng);
  };

  test::lz_params text_lzp{};
  test::lz_params binary_lzp{};
  text_lzp.text_mode = true;
  binary_lzp.text_mode = false;
  text_lzp.seed = rng();
  binary_lzp.seed = rng();
  test::lz_synthetic_generator text_gen{text_lzp};
  test::lz_synthetic_generator binary_gen{binary_lzp};

  for (int x = 0; x < opt.dimension; ++x) {
    fs::path d1{random_path_component() + std::to_string(x)};
    os->add_dir(d1);

    for (int y = 0; y < opt.dimension; ++y) {
      fs::path d2{d1 / (random_path_component() + std::to_string(y))};
      os->add_dir(d2);

      for (int z = 0; z < opt.dimension; ++z) {
        fs::path f{d2 / (random_path_component() + std::to_string(z))};
        auto const size = std::clamp(static_cast<size_t>(size_dist(rng)),
                                     opt.min_size, max_size);
        std::string data;

        auto const choice = opt.only_random_contents ? 0 : rng() % 4;
        switch (choice) {
        case 0:
          data = test::create_random_string(size, rng);
          break;
        case 1:
          data = test::loremipsum(size);
          break;
        case 2:
          data = text_gen.generate(size);
          break;
        case 3:
          data = binary_gen.generate(size);
          break;
        }

        os->add_file(f, data);
        paths.emplace_back(f, data);

        if (opt.with_errors) {
          auto failpath = fs::path{"/"} / f;
          if (rng() % 4 == 0) {
            os->set_map_file_error(
                failpath,
                std::make_exception_ptr(std::runtime_error("map_file_error")),
                rng() % 4);
          }
        }
      }
    }
  }

  return paths;
}

void mkdwarfs_tester::add_test_file_tree(bool with_regular_files) {
  for (auto const& [stat, name] : test::test_dirtree()) {
    auto path = name.substr(name.size() == 5 ? 5 : 6);

    switch (stat.type()) {
    case posix_file_type::regular:
      if (with_regular_files) {
        os->add(path, stat,
                [size = stat.size] { return test::loremipsum(size); });
      }
      break;
    case posix_file_type::symlink:
      os->add(path, stat, test::loremipsum(stat.size));
      break;
    default:
      os->add(path, stat);
      break;
    }
  }
}

reader::filesystem_v2
tester_common::fs_from_data(std::string data,
                            reader::filesystem_options const& opt) {
  if (!lgr) {
    lgr = std::make_unique<test::test_logger>();
  }
  auto mm = test::make_mock_file_view(std::move(data));
  return reader::filesystem_v2(*lgr, *os, mm, opt);
}

reader::filesystem_v2
tester_common::fs_from_file(std::string path,
                            reader::filesystem_options const& opt) {
  auto fsimage = fa->get_file(path);
  if (!fsimage) {
    throw std::runtime_error("file not found: " + path);
  }
  return fs_from_data(std::move(fsimage.value()), opt);
}

reader::filesystem_v2
tester_common::fs_from_stdout(reader::filesystem_options const& opt) {
  return fs_from_data(out(), opt);
}

std::string
build_test_image(std::vector<std::string> extra_args,
                 std::map<std::string, std::string> const& extra_files) {
  mkdwarfs_tester t;
  for (auto const& [name, contents] : extra_files) {
    t.fa->set_file(name, contents);
  }
  std::vector<std::string> args = {"-i", "/", "-o", "-", "-l1"};
  args.insert(args.end(), extra_args.begin(), extra_args.end());
  if (t.run(args) != 0) {
    throw std::runtime_error("failed to build test image:\n" + t.err());
  }
  return t.out();
}

std::tuple<std::optional<reader::filesystem_v2>, mkdwarfs_tester>
build_with_args(std::vector<std::string> opt_args,
                bool const sync_output_image) {
  std::string const image_file = "test.dwarfs";
  mkdwarfs_tester t;
  if (sync_output_image) {
    t.fa->sync_files_to(*t.os);
  }
  std::vector<std::string> args = {"-i", "/", "-o", image_file};
  args.insert(args.end(), opt_args.begin(), opt_args.end());
  if (t.run(args) != 0) {
    return {std::nullopt, std::move(t)};
  }
  return {t.fs_from_file(image_file), std::move(t)};
}

std::set<fs::path> get_all_fs_paths(reader::filesystem_v2 const& fs) {
  std::set<fs::path> paths;
  fs.walk([&](auto const& e) { paths.insert(e.fs_path()); });
  return paths;
}

std::set<uint64_t> get_all_fs_times(reader::filesystem_v2 const& fs) {
  std::set<uint64_t> times;
  fs.walk([&](auto const& e) {
    auto st = fs.getattr(e.inode());
    times.insert(st.atime());
    times.insert(st.ctime());
    times.insert(st.mtime());
  });
  return times;
}

std::set<uint64_t> get_all_fs_uids(reader::filesystem_v2 const& fs) {
  std::set<uint64_t> uids;
  fs.walk([&](auto const& e) {
    auto st = fs.getattr(e.inode());
    uids.insert(st.uid());
  });
  return uids;
}

std::set<uint64_t> get_all_fs_gids(reader::filesystem_v2 const& fs) {
  std::set<uint64_t> gids;
  fs.walk([&](auto const& e) {
    auto st = fs.getattr(e.inode());
    gids.insert(st.gid());
  });
  return gids;
}

nlohmann::json fsinfo_json(reader::filesystem_v2 const& fs, int level) {
  return fs.info_as_json(
      {.features = reader::fsinfo_features::for_level(level)});
}

nlohmann::json fsinfo_json_features(reader::filesystem_v2 const& fs) {
  return fs.info_as_json(
      {.features = {reader::fsinfo_feature::metadata_summary}})["features"];
}

nlohmann::json fsinfo_json_metadata(reader::filesystem_v2 const& fs) {
  return fs.info_as_json(
      {.features = {
           reader::fsinfo_feature::metadata_full_dump}})["full_metadata"];
}

std::string fsinfo_dump(reader::filesystem_v2 const& fs, int level) {
  return fs.dump({.features = reader::fsinfo_features::for_level(level)});
}

namespace {

std::string md5_hex(std::string const& data) {
  static constexpr std::array<uint32_t, 64> k = {{
      0xd76aa478u,0xe8c7b756u,0x242070dbu,0xc1bdceeeu,0xf57c0fafu,0x4787c62au,0xa8304613u,0xfd469501u,
      0x698098d8u,0x8b44f7afu,0xffff5bb1u,0x895cd7beu,0x6b901122u,0xfd987193u,0xa679438eu,0x49b40821u,
      0xf61e2562u,0xc040b340u,0x265e5a51u,0xe9b6c7aau,0xd62f105du,0x02441453u,0xd8a1e681u,0xe7d3fbc8u,
      0x21e1cde6u,0xc33707d6u,0xf4d50d87u,0x455a14edu,0xa9e3e905u,0xfcefa3f8u,0x676f02d9u,0x8d2a4c8au,
      0xfffa3942u,0x8771f681u,0x6d9d6122u,0xfde5380cu,0xa4beea44u,0x4bdecfa9u,0xf6bb4b60u,0xbebfbc70u,
      0x289b7ec6u,0xeaa127fau,0xd4ef3085u,0x04881d05u,0xd9d4d039u,0xe6db99e5u,0x1fa27cf8u,0xc4ac5665u,
      0xf4292244u,0x432aff97u,0xab9423a7u,0xfc93a039u,0x655b59c3u,0x8f0ccc92u,0xffeff47du,0x85845dd1u,
      0x6fa87e4fu,0xfe2ce6e0u,0xa3014314u,0x4e0811a1u,0xf7537e82u,0xbd3af235u,0x2ad7d2bbu,0xeb86d391u}};
  static constexpr std::array<uint32_t, 64> s = {{
      7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
      5, 9,14,20,5, 9,14,20,5, 9,14,20,5, 9,14,20,
      4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
      6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21}};

  uint32_t a0 = 0x67452301u, b0 = 0xefcdab89u, c0 = 0x98badcfeu, d0 = 0x10325476u;
  auto const* msg = reinterpret_cast<unsigned char const*>(data.data());
  size_t const len = data.size();
  uint64_t const bitlen = static_cast<uint64_t>(len) * 8;

  size_t padded = ((len + 9 + 63) / 64) * 64;
  std::string buf(padded, '\0');
  std::memcpy(buf.data(), msg, len);
  buf[len] = static_cast<char>(0x80);
  for (int i = 0; i < 8; ++i) {
    buf[padded - 8 + i] = static_cast<char>((bitlen >> (8 * i)) & 0xff);
  }

  for (size_t off = 0; off < padded; off += 64) {
    uint32_t m[16];
    for (int i = 0; i < 16; ++i) {
      size_t j = off + i * 4;
      m[i] = static_cast<uint32_t>(static_cast<unsigned char>(buf[j])) |
             (static_cast<uint32_t>(static_cast<unsigned char>(buf[j + 1])) << 8) |
             (static_cast<uint32_t>(static_cast<unsigned char>(buf[j + 2])) << 16) |
             (static_cast<uint32_t>(static_cast<unsigned char>(buf[j + 3])) << 24);
    }
    uint32_t A = a0, B = b0, C = c0, D = d0;
    for (uint32_t i = 0; i < 64; ++i) {
      uint32_t f, g;
      if (i < 16) { f = (B & C) | (~B & D); g = i; }
      else if (i < 32) { f = (D & B) | (~D & C); g = (5 * i + 1) % 16; }
      else if (i < 48) { f = B ^ C ^ D; g = (3 * i + 5) % 16; }
      else { f = C ^ (B | ~D); g = (7 * i) % 16; }
      uint32_t tmp = D;
      D = C;
      C = B;
      uint32_t x = A + f + k[i] + m[g];
      B = B + ((x << s[i]) | (x >> (32 - s[i])));
      A = tmp;
    }
    a0 += A; b0 += B; c0 += C; d0 += D;
  }

  std::array<unsigned char, 16> d{};
  auto w = [&](uint32_t v, int o) {
    for (int i = 0; i < 4; ++i) d[o + i] = static_cast<unsigned char>((v >> (8 * i)) & 0xff);
  };
  w(a0, 0); w(b0, 4); w(c0, 8); w(d0, 12);
  return fmt::format("{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}",
                     d[0],d[1],d[2],d[3],d[4],d[5],d[6],d[7],d[8],d[9],d[10],d[11],d[12],d[13],d[14],d[15]);
}

} // namespace

std::unordered_map<std::string, std::string>
get_md5_checksums(std::string image) {
  auto tmp = std::filesystem::temp_directory_path() /
             fmt::format("dwarfs-md5-{}.dwarfs", reinterpret_cast<uintptr_t>(&image));
  {
    std::ofstream ofs(tmp, std::ios::binary);
    ofs.write(image.data(), static_cast<std::streamsize>(image.size()));
  }

  test::test_logger lgr;
  test::os_access_mock os;
  auto mm = test::make_real_file_view(tmp);
  reader::filesystem_v2 fs(lgr, os, mm);

  std::unordered_map<std::string, std::string> checksums;
  fs.walk([&](auto const& e) {
    auto ino = e.inode();
    if (ino.is_regular_file()) {
      auto data = fs.read_string(ino.inode_num());
      checksums.emplace(e.unix_path(), md5_hex(data));
    }
  });

  std::error_code ec;
  std::filesystem::remove(tmp, ec);
  return checksums;
}

} // namespace dwarfs::test
