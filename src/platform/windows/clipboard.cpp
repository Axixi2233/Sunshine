/**
 * @file src/platform/windows/clipboard.cpp
 * @brief Win32 implementation of plain-text clipboard access.
 */
#include "clipboard.h"

#include "src/utility.h"

#include <algorithm>
#include <cstring>
#include <Windows.h>

namespace clipboard {
  /**
   * @brief Convert CRLF, LF, and CR to the receiving platform's line ending.
   * @param text Unicode text already decoded from the source.
   * @param newline Line ending to insert for each source line break.
   * @return Text with normalized line breaks.
   */
  static std::wstring normalize_newlines(std::wstring_view text, std::wstring_view newline) {
    std::wstring result;
    result.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
      if (text[i] == L'\r' || text[i] == L'\n') {
        if (text[i] == L'\r' && i + 1 < text.size() && text[i + 1] == L'\n') {
          ++i;
        }
        result.append(newline);
      } else {
        result.push_back(text[i]);
      }
    }
    return result;
  }

  std::expected<std::wstring, error> native_text(std::string_view text) {
    if (text.empty()) {
      return std::unexpected(error::empty);
    }
    if (text.size() > max_text_bytes) {
      return std::unexpected(error::too_large);
    }
    if (text.find('\0') != std::string_view::npos) {
      return std::unexpected(error::invalid_text);
    }
    std::wstring result(text.size(), L'\0');
    const auto count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), result.data(), static_cast<int>(result.size()));
    if (count == 0) {
      return std::unexpected(error::invalid_text);
    }
    result.resize(count);
    return normalize_newlines(result, L"\r\n");
  }

  std::expected<std::string, error> wire_text(std::span<const wchar_t> buffer) {
    // Windows can use two UTF-16 code units for each newline sent over the wire.
    constexpr auto max_native_units = max_text_bytes * 2;
    const auto bounded = buffer.first((std::min) (buffer.size(), max_native_units + 1));
    const auto end = std::ranges::find(bounded, L'\0');
    if (end == bounded.end()) {
      return std::unexpected(buffer.size() > max_native_units ? error::too_large : error::invalid_text);
    }
    if (end == bounded.begin()) {
      return std::unexpected(error::empty);
    }
    const auto normalized = normalize_newlines({buffer.data(), static_cast<std::size_t>(end - bounded.begin())}, L"\n");
    const auto length = static_cast<int>(normalized.size());
    const auto count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, normalized.data(), length, nullptr, 0, nullptr, nullptr);
    if (count == 0) {
      return std::unexpected(error::invalid_text);
    }
    if (static_cast<std::size_t>(count) > max_text_bytes) {
      return std::unexpected(error::too_large);
    }
    std::string result(count, '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, normalized.data(), length, result.data(), count, nullptr, nullptr) != count) {
      return std::unexpected(error::invalid_text);
    }
    return result;
  }

  /** @brief Require an interactive window station before accessing the clipboard. */
  static bool interactive() {
    USEROBJECTFLAGS flags {};
    return GetUserObjectInformationW(GetProcessWindowStation(), UOI_FLAGS, &flags, sizeof(flags), nullptr) && (flags.dwFlags & WSF_VISIBLE);
  }

  /** @brief Distinguish a clipboard held by another window from an unavailable desktop. */
  static error open_error() {
    return GetOpenClipboardWindow() ? error::busy : error::unavailable;
  }

  std::expected<std::string, error> read_text() {
    if (!interactive()) {
      return std::unexpected(error::unavailable);
    }
    if (!OpenClipboard(nullptr)) {
      return std::unexpected(open_error());
    }
    auto close = util::fail_guard([] {
      CloseClipboard();
    });
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) {
      return std::unexpected(error::empty);
    }
    const auto data = GetClipboardData(CF_UNICODETEXT);
    const auto *buffer = data ? static_cast<const wchar_t *>(GlobalLock(data)) : nullptr;
    if (!buffer) {
      return std::unexpected(error::unavailable);
    }
    auto unlock = util::fail_guard([data] {
      GlobalUnlock(data);
    });
    return wire_text({buffer, GlobalSize(data) / sizeof(wchar_t)});
  }

  std::expected<void, error> write_text(std::string_view text) {
    const auto native = native_text(text);
    if (!native) {
      return std::unexpected(native.error());
    }
    if (!interactive()) {
      return std::unexpected(error::unavailable);
    }

    const auto bytes = (native->size() + 1) * sizeof(wchar_t);
    const auto data = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!data) {
      return std::unexpected(error::unavailable);
    }
    auto free_data = util::fail_guard([data] {
      GlobalFree(data);
    });
    auto *buffer = GlobalLock(data);
    if (!buffer) {
      return std::unexpected(error::unavailable);
    }
    std::memcpy(buffer, native->c_str(), bytes);
    GlobalUnlock(data);

    // A window is required for ownership after EmptyClipboard. The text is rendered immediately.
    const auto window = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!window) {
      return std::unexpected(error::unavailable);
    }
    auto destroy = util::fail_guard([window] {
      DestroyWindow(window);
    });
    if (!OpenClipboard(window)) {
      return std::unexpected(open_error());
    }
    auto close = util::fail_guard([] {
      CloseClipboard();
    });
    if (!EmptyClipboard() || !SetClipboardData(CF_UNICODETEXT, data)) {
      return std::unexpected(error::unavailable);
    }
    free_data.disable();
    return {};
  }
}  // namespace clipboard
