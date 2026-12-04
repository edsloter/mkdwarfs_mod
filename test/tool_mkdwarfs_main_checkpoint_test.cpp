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

#include <filesystem>
#include <fstream>
#include <random>
#include <string>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <fmt/format.h>

#include <dwarfs/reader/filesystem_v2.h>

#include "test_tool_main_tester.h"

using namespace dwarfs::test;
using namespace dwarfs;

namespace {

std::filesystem::path make_temp_ckpt_dir(std::string_view name) {
  static std::mt19937_64 rng{12345};
  auto base = std::filesystem::temp_directory_path() /
              fmt::format("dwarfs-ckpt-{}-{}", name, rng());
  std::filesystem::remove_all(base);
  std::filesystem::create_directories(base);
  return base;
}

std::string read_whole_file(reader::filesystem_v2 const& fs,
                            std::string const& path) {
  auto dev = fs.find(path);
  if (!dev) {
    return {};
  }
  auto iv = dev->inode();
  auto stat = fs.getattr(iv);
  std::error_code ec;
  auto data = fs.read_string(iv.inode_num(), stat.size(), 0, ec);
  EXPECT_FALSE(ec) << "error reading " << path << ": " << ec.message();
  return data;
}

} // namespace

TEST(mkdwarfs_test, checkpoint_status_missing_dir_reports_missing) {
  mkdwarfs_tester t;
  auto const dir =
      (std::filesystem::temp_directory_path() / "dwarfs-ckpt-nope-does-not-exist")
          .string();
  std::filesystem::remove_all(dir);
  EXPECT_EQ(0, t.run({"--checkpoint-status", "--checkpoint-dir", dir})) << t.err();
  EXPECT_THAT(t.out(), testing::HasSubstr("manifest: (missing or unreadable)"));
}

TEST(mkdwarfs_test, checkpoint_status_reads_manifest) {
  auto ckpt = make_temp_ckpt_dir("status");
  {
    std::ofstream ofs(ckpt / "checkpoint.manifest", std::ios::binary);
    ofs << "version=2\n";
    ofs << "phase=phase2\n";
    ofs << "inputs_hash=1\n";
    ofs << "config_hash=2\n";
    ofs << "image_size=1024\n";
    ofs << "num_blocks=3\n";
    ofs << "command=mkdwarfs -i in -o out\n";
    ofs << "config_summary=-i in --dedup-global 4k\n";
  }

  mkdwarfs_tester t;
  auto r = t.run({"--checkpoint-status", "--checkpoint-dir", ckpt.string()});
  EXPECT_EQ(0, r) << t.err();
  EXPECT_THAT(t.out(), testing::HasSubstr("manifest.phase: phase2"));
  EXPECT_THAT(t.out(), testing::HasSubstr("manifest.command: mkdwarfs -i in -o out"));

  std::filesystem::remove_all(ckpt);
}

TEST(mkdwarfs_test, dedup_pipeline_checkpoint_creates_image) {
  auto ckpt = make_temp_ckpt_dir("pipeline");
  auto t = mkdwarfs_tester::create_empty();
  t.add_root_dir();
  for (int i = 0; i < 20; ++i) {
    t.os->add_file(fmt::format("/file{}", i),
                   std::string(4096, static_cast<char>('a' + (i % 26))));
  }

  ASSERT_EQ(0, t.run({"-i", "/", "-o", "test.dwarfs", "-l1", "--no-history",
                      "--dedup-global", "1k", "--dedup-pipeline",
                      "--dedup-queue-bytes=64k", "--checkpoint-dir",
                      ckpt.string(), "--checkpoint-keep"}))
      << t.err();

  auto fs = t.fs_from_file("test.dwarfs");
  EXPECT_EQ(std::string(4096, 'a'), read_whole_file(fs, "/file0"));
  EXPECT_EQ(std::string(4096, 't'), read_whole_file(fs, "/file19"));

  mkdwarfs_tester t2;
  EXPECT_EQ(0, t2.run({"--checkpoint-status", "--checkpoint-dir", ckpt.string()})) << t2.err();
  EXPECT_THAT(t2.out(), testing::HasSubstr("checkpoint_dir:"));

  std::filesystem::remove_all(ckpt);
}
