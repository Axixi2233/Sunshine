/**
 * @file src/file_transfer.h
 * @brief Windows file transfer storage and path policy.
 */
#pragma once

#ifdef _WIN32
  #include <cstdint>
  #include <filesystem>
  #include <fstream>
  #include <optional>
  #include <string>
  #include <string_view>
  #include <vector>

namespace file_transfer {
  inline constexpr std::size_t chunk_size = 128 * 1024;  ///< Maximum bytes in a file request.
  inline constexpr std::string_view partial_prefix = ".starcore-transfer-";  ///< Reserved name prefix for unfinished uploads.

  /**
   * @brief Restrict transfer log identifiers to the client's random UUID.
   * @param value Untrusted trace query argument.
   * @return The UUID, or a placeholder for older clients and invalid inputs.
   */
  constexpr std::string_view diagnostic_trace(std::string_view value) {
    if (value.size() != 36) {
      return "-";
    }
    for (std::size_t i = 0; i < value.size(); ++i) {
      const auto ch = value[i];
      if (i == 8 || i == 13 || i == 18 || i == 23) {
        if (ch != '-') {
          return "-";
        }
      } else if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) {
        return "-";
      }
    }
    return value;
  }

  /**
   * @brief Resolve a UTF-8 path relative to a configured directory.
   * @param root Host administrator's absolute directory.
   * @param relative Slash-separated child names, or empty for the root.
   * @return The existing path without traversing child reparse points.
   */
  std::filesystem::path resolve(const std::filesystem::path &root, std::string_view relative);

  /**
   * @brief Read one bounded chunk of a regular file of the expected size.
   * @param root Configured download root.
   * @param relative Path returned by the directory browser.
   * @param offset Byte offset requested.
   * @param size Expected total byte length.
   * @return Chunk bytes, possibly empty at end of file.
   */
  std::string download(const std::filesystem::path &root, std::string_view relative, std::uint64_t offset, std::uint64_t size);

  /**
   * @brief The Windows Downloads folder for the effective user.
   * @return StarCore's default receiving directory.
   */
  std::filesystem::path default_inbox();

  /**
   * @brief Use the configured receiving path, or the user's default Downloads subfolder.
   * @param paths Receiving path followed by download shortcuts.
   * @return Absolute receiving directory.
   */
  std::filesystem::path receiving_directory(const std::vector<std::string> &paths);

  /** @brief A browsable root with a stable identifier sent to paired clients. */
  struct download_root {
    std::uint64_t id;  ///< Positive shortcut index or reserved drive identifier.
    std::filesystem::path path;  ///< Root supplied by settings or Windows drive enumeration.
  };

  /**
   * @brief Enumerate local disk roots available to the effective user.
   * @return Drive entries with identifiers independent of enumeration order.
   */
  std::vector<download_root> local_drives();

  /**
   * @brief Resolve a drive ID against the current local disks.
   * @param id Identifier returned to a client.
   * @return Current root, or no value if the drive is unavailable.
   */
  std::optional<download_root> local_drive(std::uint64_t id);

  /**
   * @brief List configured shortcuts followed by the local drives.
   * @param paths Receiving path followed by download shortcuts.
   * @param drives Platform drive entries.
   * @return Root entries with nonoverlapping identifiers.
   */
  std::vector<download_root> download_roots(const std::vector<std::string> &paths, std::vector<download_root> drives);

  /**
   * @brief An incoming file that only becomes visible under its final name after completion.
   */
  class upload {
  public:
    /**
     * @brief Open a temporary file in the receiving directory.
     * @param inbox Configured receiving directory.
     * @param name Client-provided UTF-8 basename.
     * @param size Expected byte length.
     */
    upload(const std::filesystem::path &inbox, std::string_view name, std::uint64_t size);

    /** @brief Close the stream and remove any incomplete file. */
    ~upload();

    upload(const upload &) = delete;
    upload &operator=(const upload &) = delete;

    /**
     * @brief Write the next chunk of an upload.
     * @param offset Total bytes already accepted by the host.
     * @param data Chunk bytes.
     */
    void append(std::uint64_t offset, std::string_view data);

    /**
     * @brief Publish a complete file and choose an unused name if needed.
     * @return UTF-8 name on disk.
     */
    std::string finish();

  private:
    std::filesystem::path directory_;  ///< Canonical receiving directory.
    std::filesystem::path temporary_;  ///< Temporary file removed on failure or cancellation.
    std::filesystem::path filename_;  ///< Requested basename.
    std::ofstream file_;  ///< Sequential output stream.
    std::uint64_t size_;  ///< Declared total bytes.
    std::uint64_t written_ {0};  ///< Bytes accepted and written.
  };
}  // namespace file_transfer
#endif
