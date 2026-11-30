/**
 * @file tests/unit/test_clipboard.cpp
 * @brief Tests for the Windows clipboard wire format without changing the desktop clipboard.
 */
#ifdef _WIN32

  #include "src/platform/windows/clipboard.h"
  #include "src/rtsp.h"
  #include "src/stream.h"
  #include "src/thread_safe.h"

  #include <gtest/gtest.h>

/** @brief Preserve Unicode, line breaks, and whitespace across the clipboard protocol. */
TEST(ClipboardText, RoundTripsUnicodeAndNewlines) {
  const std::string text = "  \xE4\xB8\xAD\r\n\xF0\x9F\x99\x82\n \rnext";
  const auto native = clipboard::native_text(text);
  ASSERT_TRUE(native);
  EXPECT_EQ(*native, L"  \x4E2D\r\n\U0001F642\r\n \r\nnext");
  const auto wire = clipboard::wire_text({native->c_str(), native->size() + 1});
  ASSERT_TRUE(wire);
  EXPECT_EQ(*wire, "  \xE4\xB8\xAD\n\xF0\x9F\x99\x82\n \nnext");
}

/** @brief Enforce the byte limit for both Windows and network text. */
TEST(ClipboardText, ChecksUtf8ByteLimitBothWays) {
  const std::string exact(clipboard::max_text_bytes, 'a');
  const std::wstring native_exact(exact.size(), L'a');
  EXPECT_EQ(clipboard::native_text(exact), native_exact);
  EXPECT_EQ(clipboard::wire_text({native_exact.c_str(), native_exact.size() + 1}), exact);
  EXPECT_EQ(clipboard::native_text(exact + 'a'), std::unexpected(clipboard::error::too_large));
  const std::wstring wide(clipboard::max_text_bytes / 2, L'\x4E2D');
  EXPECT_EQ(clipboard::wire_text({wide.c_str(), wide.size() + 1}), std::unexpected(clipboard::error::too_large));
  const std::wstring long_ascii(clipboard::max_text_bytes + 1, L'a');
  EXPECT_EQ(clipboard::wire_text({long_ascii.c_str(), long_ascii.size() + 1}), std::unexpected(clipboard::error::too_large));
  const std::string newlines(clipboard::max_text_bytes, '\n');
  const auto expanded = clipboard::native_text(newlines);
  ASSERT_TRUE(expanded);
  ASSERT_EQ(expanded->size(), 2 * newlines.size());
  EXPECT_EQ(clipboard::wire_text({expanded->c_str(), expanded->size() + 1}), newlines);
}

/** @brief Reject content incompatible with plain text while distinguishing an empty clipboard. */
TEST(ClipboardText, RejectsInvalidAndEmptyText) {
  EXPECT_EQ(clipboard::native_text(""), std::unexpected(clipboard::error::empty));
  EXPECT_EQ(clipboard::native_text(std::string_view("a\0b", 3)), std::unexpected(clipboard::error::invalid_text));
  EXPECT_EQ(clipboard::native_text("\xC0\x80"), std::unexpected(clipboard::error::invalid_text));
  EXPECT_EQ(clipboard::wire_text(L""), std::unexpected(clipboard::error::empty));
  EXPECT_EQ(clipboard::wire_text(std::span(L"x", 1)), std::unexpected(clipboard::error::invalid_text));
  EXPECT_EQ(clipboard::wire_text(L"\xD800"), std::unexpected(clipboard::error::invalid_text));
}

/** @brief A paired clipboard request cannot start the broadcast worker when the host is idle. */
TEST(ClipboardSession, RequiresAnExistingBroadcast) {
  EXPECT_FALSE(stream::owns_display_session("clipboard-qa", "client-certificate", false));
}

/** @brief Checking an active broadcast can hold it alive without creating a new one. */
TEST(ClipboardSession, HoldsOnlyAnExistingReference) {
  static int starts;
  static int stops;
  static auto active = safe::make_shared<int>(
    [](int &value) {
      value = ++starts;
      return 0;
    },
    [](int &) {
      ++stops;
    }
  );
  starts = 0;
  stops = 0;
  EXPECT_FALSE(active.ref_existing());
  EXPECT_EQ(starts, 0);
  {
    auto owner = active.ref();
    ASSERT_TRUE(owner);
    auto check = active.ref_existing();
    ASSERT_TRUE(check);
    owner.release();
    EXPECT_EQ(*check.get(), 1);
    EXPECT_EQ(stops, 0);
  }
  EXPECT_FALSE(active.ref_existing());
  EXPECT_EQ(stops, 1);
}

#endif
