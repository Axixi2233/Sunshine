/**
 * @file tests/unit/test_file_transfer.cpp
 * @brief Tests for the StarCore file transfer filesystem policy.
 */

#ifdef _WIN32
  #include "src/file_transfer.h"

  #include <filesystem>
  #include <fstream>
  #include <gtest/gtest.h>

namespace fs = std::filesystem;
using namespace std::literals;

/** @brief A peer cannot put a remote filename or control characters into diagnostics. */
TEST(FileTransferDiagnostics, LogsOnlyCanonicalTraceIdentifiers) {
  EXPECT_EQ(file_transfer::diagnostic_trace("65aec8fc-bff4-4418-a861-8db720918309"), "65aec8fc-bff4-4418-a861-8db720918309");
  EXPECT_EQ(file_transfer::diagnostic_trace("C:/Downloads/private-document.txt"), "-");
  EXPECT_EQ(file_transfer::diagnostic_trace("65aec8fc-bff4-4418-a861-8db72091830\n"), "-");
  EXPECT_EQ(file_transfer::diagnostic_trace("65aec8fcb-ff4-4418-a861-8db720918309"), "-");
}

/**
 * @brief Build an isolated host filesystem with a shared and a private folder.
 */
class FileTransferTest: public testing::Test {
protected:
  fs::path base;  ///< Temporary filesystem root.
  fs::path shared;  ///< Directory explicitly shared for downloads.
  fs::path inbox;  ///< Directory used for incoming files.

  void SetUp() override {
    base = fs::temp_directory_path() / ("starcore-files-" + std::to_string(
                                                              std::chrono::steady_clock::now().time_since_epoch().count()
                                                            ));
    shared = base / "shared";
    inbox = base / "inbox";
    fs::create_directories(shared / "folder");
    fs::create_directories(inbox);
    std::ofstream(shared / "folder" / "game.txt") << "stream";
    std::ofstream(base / "private.txt") << "private";
  }

  void TearDown() override {
    std::error_code error;
    fs::remove_all(base, error);
  }
};

TEST_F(FileTransferTest, OnlyResolvesChildrenWithinSharedDirectory) {
  EXPECT_EQ(file_transfer::resolve(shared, "folder/game.txt"), shared / "folder" / "game.txt");
  EXPECT_THROW(file_transfer::resolve(shared, "../private.txt"), std::invalid_argument);
  EXPECT_THROW(file_transfer::resolve(shared, "folder/../../private.txt"), std::invalid_argument);
  EXPECT_THROW(file_transfer::resolve(shared, "C:/Windows"), std::invalid_argument);
  EXPECT_THROW(file_transfer::resolve(shared, "folder\\game.txt"), std::invalid_argument);
  EXPECT_THROW(file_transfer::resolve(shared, "folder/game.txt:private"), std::invalid_argument);
}

/** @brief Disk entries remain available when shortcuts are added, using their existing IDs. */
TEST_F(FileTransferTest, LocalDisksRemainAfterAddingShortcuts) {
  const std::vector<file_transfer::download_root> drives {{0x40000002, L"C:\\"}, {0x40000003, L"D:\\"}};
  const auto defaults = file_transfer::download_roots({}, drives);
  ASSERT_EQ(defaults.size(), 2);
  const auto all = file_transfer::download_roots({"C:\\Receive", "D:\\Shortcut\\", "relative"}, drives);
  ASSERT_EQ(all.size(), 3);
  EXPECT_EQ(all[0].id, 1);
  EXPECT_EQ(all[0].path, std::filesystem::path(L"D:\\Shortcut"));
  for (std::size_t index = 0; index < defaults.size(); ++index) {
    EXPECT_EQ(all[index + 1].id, defaults[index].id);
    EXPECT_EQ(all[index + 1].path, defaults[index].path);
  }
  EXPECT_FALSE(file_transfer::local_drive(0));
}

/** @brief The configured receiving folder takes precedence over the Windows default. */
TEST_F(FileTransferTest, SelectsReceivingDirectory) {
  EXPECT_EQ(file_transfer::receiving_directory({"D:\\Receive"}), std::filesystem::path(L"D:\\Receive"));
  EXPECT_THROW(file_transfer::receiving_directory({"relative"}), std::invalid_argument);
  EXPECT_EQ(file_transfer::receiving_directory({}).filename(), "StarCore");
  EXPECT_EQ(file_transfer::receiving_directory({""}), file_transfer::receiving_directory({}));
}

TEST_F(FileTransferTest, DownloadsInBoundedChunksIncludingEndOfFile) {
  EXPECT_EQ(file_transfer::download(shared, "folder/game.txt", 2, 6), "ream");
  EXPECT_EQ(file_transfer::download(shared, "folder/game.txt", 6, 6), "");
  EXPECT_THROW(file_transfer::download(shared, "folder/game.txt", 0, 7), std::invalid_argument);
  EXPECT_THROW(file_transfer::download(shared, "folder", 0, 0), std::invalid_argument);
}

TEST_F(FileTransferTest, NeverReturnsMoreThanOneChunk) {
  const std::string payload(140000, 'a');
  std::ofstream(shared / "large.bin", std::ios::binary).write(payload.data(), payload.size());
  EXPECT_EQ(file_transfer::download(shared, "large.bin", 0, payload.size()).size(), 131072u);
  EXPECT_EQ(file_transfer::download(shared, "large.bin", 131072, payload.size()).size(), 8928u);
}

TEST_F(FileTransferTest, OnlyPublishesCompleteUploadsAndPreservesExistingFiles) {
  std::ofstream(inbox / "game.txt") << "existing";
  file_transfer::upload transfer(inbox, "game.txt", 6);
  transfer.append(0, "str");
  EXPECT_THROW(transfer.finish(), std::invalid_argument);
  EXPECT_FALSE(fs::exists(inbox / "game (1).txt"));
  EXPECT_THROW(transfer.append(2, "eam"), std::invalid_argument);
  transfer.append(3, "eam");
  EXPECT_EQ(transfer.finish(), "game (1).txt");
  EXPECT_EQ(file_transfer::download(inbox, "game (1).txt", 0, 6), "stream");
  EXPECT_EQ(file_transfer::download(inbox, "game.txt", 0, 8), "existing");
  EXPECT_THROW(file_transfer::upload(inbox, "NUL.txt", 0), std::invalid_argument);
  EXPECT_THROW(file_transfer::upload(inbox, "../game.txt", 0), std::invalid_argument);
}

TEST_F(FileTransferTest, AbandonedUploadRemovesPartialFile) {
  {
    file_transfer::upload transfer(inbox, "game.txt", 6);
    transfer.append(0, "str");
    EXPECT_FALSE(fs::is_empty(inbox));
  }
  EXPECT_TRUE(fs::is_empty(inbox));
}

TEST_F(FileTransferTest, PublishesAnEmptyFile) {
  file_transfer::upload transfer(inbox, "empty.bin", 0);
  EXPECT_EQ(transfer.finish(), "empty.bin");
  EXPECT_EQ(fs::file_size(inbox / "empty.bin"), 0u);
}
#endif
