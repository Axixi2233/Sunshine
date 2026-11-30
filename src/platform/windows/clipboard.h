/**
 * @file src/platform/windows/clipboard.h
 * @brief Plain-text access to the interactive Windows clipboard.
 */
#pragma once

#include <expected>
#include <span>
#include <string>
#include <string_view>

namespace clipboard {
  inline constexpr std::size_t max_text_bytes = 64 * 1024;  ///< Maximum UTF-8 payload in either direction.

  /** @brief Clipboard operations can fail without disclosing any user content. */
  enum class error {
    empty,  ///< No plain text is available.
    too_large,  ///< The plain text exceeds the transfer limit.
    invalid_text,  ///< Text encoding or termination is invalid.
    busy,  ///< Another program has the clipboard open.
    unavailable,  ///< Windows could not access the interactive clipboard.
  };

  /**
   * @brief Validate and convert a UTF-8 clipboard payload for Windows.
   * @param text Plain text received from a client.
   * @return UTF-16 text with Windows line endings, or an error.
   */
  std::expected<std::wstring, error> native_text(std::string_view text);

  /**
   * @brief Convert a Windows clipboard allocation into a bounded UTF-8 payload.
   * @param buffer NUL-terminated UTF-16 text within the allocation.
   * @return UTF-8 text with LF line endings, or an error.
   */
  std::expected<std::string, error> wire_text(std::span<const wchar_t> buffer);

  /** @brief Read the current clipboard as UTF-8 plain text, or return an error. */
  std::expected<std::string, error> read_text();

  /**
   * @brief Publish plain text to the interactive clipboard without sending keystrokes.
   * @param text UTF-8 plain text.
   * @return Success or an error.
   */
  std::expected<void, error> write_text(std::string_view text);
}  // namespace clipboard
