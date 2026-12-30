/**
 * @file tests/unit/test_state_storage.cpp
 * @brief Loading and saving the JSON state files, including a damaged one.
 */
// standard includes
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

// lib includes
#include <boost/property_tree/ptree.hpp>
#include <gtest/gtest.h>

// local includes
#include "src/state_storage.h"

namespace fs = std::filesystem;
namespace pt = boost::property_tree;

class StateStorageTest: public ::testing::Test {
protected:
  void SetUp() override {
    dir = fs::temp_directory_path() / "caracal-state-tests";
    fs::remove_all(dir);
    fs::create_directories(dir);
    file = dir / "state.json";
  }

  void TearDown() override {
    fs::remove_all(dir);
  }

  void write(const std::string &contents) const {
    std::ofstream(file, std::ios::binary) << contents;
  }

  fs::path dir;
  fs::path file;
};

TEST_F(StateStorageTest, SavedTreeLoadsBack) {
  pt::ptree tree;
  tree.put("root.uniqueid", "example");
  ASSERT_TRUE(statefile::save_tree(file, tree));

  pt::ptree loaded;
  ASSERT_TRUE(statefile::load_tree(file, loaded));
  EXPECT_EQ(loaded.get<std::string>("root.uniqueid"), "example");
}

TEST_F(StateStorageTest, MissingAndBlankFilesLoadAsEmpty) {
  pt::ptree tree;
  EXPECT_TRUE(statefile::load_tree(file, tree));
  EXPECT_TRUE(tree.empty());

  write(" \r\n");
  EXPECT_TRUE(statefile::load_tree(file, tree));
  EXPECT_TRUE(tree.empty());
}

TEST_F(StateStorageTest, MalformedFileIsMovedAsideAndCanBeReplaced) {
  const std::string truncated = R"({"root": {"uniqueid": "exam)";
  write(truncated);

  pt::ptree tree;
  ASSERT_TRUE(statefile::load_tree(file, tree));
  EXPECT_TRUE(tree.empty());
  EXPECT_FALSE(fs::exists(file));

  const fs::directory_iterator entries(dir);
  ASSERT_NE(entries, fs::directory_iterator {});
  EXPECT_TRUE(entries->path().filename().string().starts_with("state.json.corrupt-"));
  std::ifstream kept(entries->path(), std::ios::binary);
  EXPECT_EQ(std::string(std::istreambuf_iterator<char> {kept}, {}), truncated);
  kept.close();

  tree.put("root.uniqueid", "example");
  EXPECT_TRUE(statefile::save_tree(file, tree));
  EXPECT_TRUE(fs::exists(file));
}

TEST_F(StateStorageTest, UnreadablePathIsRefused) {
  pt::ptree tree;
  EXPECT_FALSE(statefile::load_tree(dir, tree));
  EXPECT_FALSE(statefile::load_tree({}, tree));
}
