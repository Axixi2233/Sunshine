/**
 * @file src/file_transfer.cpp
 * @brief Windows implementation of file transfer storage.
 */
#include "file_transfer.h"

#ifdef _WIN32
  #include "platform/windows/misc.h"

  #include <algorithm>
  #include <array>
  #include <cwctype>
  #include <iterator>
  #include <limits>
  #include <memory>
  #include <shlobj.h>
  #include <stdexcept>
  #include <system_error>
  #include <windows.h>

namespace file_transfer {
  namespace fs = std::filesystem;
  using namespace std::literals;

  /**
   * @brief Validate a single Windows filename and decode it from UTF-8.
   * @param name UTF-8 filename without separators.
   * @return Validated native filename.
   */
  static fs::path component(std::string_view name) {
    if (name.empty() || name.size() > 1024 || name.back() == '.' || name.back() == ' ' ||
        std::ranges::any_of(name, [](unsigned char c) {
          return c < 32 || "/\\:<>\"|?*"sv.find(c) != std::string_view::npos;
        })) {
      throw std::invalid_argument("Invalid filename");
    }
    auto path = fs::path(std::u8string_view(reinterpret_cast<const char8_t *>(name.data()), name.size()));
    auto upper = path.native();
    std::ranges::transform(upper, upper.begin(), [](wchar_t c) {
      return std::towupper(c);
    });
    auto stem = upper.substr(0, upper.find(L'.'));
    while (!stem.empty() && stem.back() == L' ') {
      stem.pop_back();
    }
    const auto device = std::array {L"CON"sv, L"PRN"sv, L"AUX"sv, L"NUL"sv, L"CONIN$"sv, L"CONOUT$"sv};
    const bool serial_device = stem.size() == 4 && (stem.starts_with(L"COM") || stem.starts_with(L"LPT")) &&
                               L"0123456789\u00b9\u00b2\u00b3"sv.find(stem.back()) != std::wstring_view::npos;
    if (upper.starts_with(L".STARCORE-TRANSFER-") || serial_device || std::ranges::find(device, stem) != device.end()) {
      throw std::invalid_argument("Reserved filename");
    }
    return path;
  }

  fs::path resolve(const fs::path &root, std::string_view relative) {
    if (!root.is_absolute() || relative.size() > 8192) {
      throw std::invalid_argument("Invalid directory path");
    }
    auto path = fs::canonical(root);
    if (!fs::is_directory(path)) {
      throw std::invalid_argument("Shared path is not a directory");
    }
    while (!relative.empty()) {
      const auto separator = relative.find('/');
      path /= component(relative.substr(0, separator));
      const auto attributes = GetFileAttributesW(path.c_str());
      if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        throw std::invalid_argument("File is unavailable in the shared directory");
      }
      if (separator == std::string_view::npos) {
        break;
      }
      relative.remove_prefix(separator + 1);
    }
    return path;
  }

  /** @brief Get a normalized path for an open file or directory handle. */
  static std::wstring final_path(HANDLE handle) {
    const auto size = GetFinalPathNameByHandleW(handle, nullptr, 0, FILE_NAME_NORMALIZED);
    std::wstring path(size, L'\0');
    const auto written = size == 0 ? 0 : GetFinalPathNameByHandleW(handle, path.data(), size, FILE_NAME_NORMALIZED);
    if (written == 0 || written >= size) {
      throw std::runtime_error("Unable to resolve opened file");
    }
    path.resize(written);
    return path;
  }

  std::string download(const fs::path &root, std::string_view relative, std::uint64_t offset, std::uint64_t size) {
    if (offset > size || size > static_cast<std::uint64_t>((std::numeric_limits<LONGLONG>::max)())) {
      throw std::invalid_argument("Invalid requested range");
    }
    // Validate the opened handles before reading, in case a local rename
    // changed a directory between resolving the path and opening the file.
    const auto directory = CreateFileW(root.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (directory == INVALID_HANDLE_VALUE) {
      throw std::runtime_error("Unable to open shared directory");
    }
    const std::unique_ptr<void, decltype(&CloseHandle)> root_handle(directory, CloseHandle);
    auto prefix = final_path(directory);
    if (prefix.back() != L'\\') {
      prefix += L'\\';
    }

    const auto path = resolve(root, relative);
    const auto handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
      throw std::invalid_argument("Unable to open shared file");
    }
    const std::unique_ptr<void, decltype(&CloseHandle)> file(handle, CloseHandle);
    const auto opened = final_path(handle);
    LARGE_INTEGER length {};
    BY_HANDLE_FILE_INFORMATION metadata {};
    if (opened.size() <= prefix.size() ||
        CompareStringOrdinal(opened.c_str(), static_cast<int>(prefix.size()), prefix.c_str(), static_cast<int>(prefix.size()), TRUE) != CSTR_EQUAL ||
        !GetFileInformationByHandle(handle, &metadata) || (metadata.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0 ||
        !GetFileSizeEx(handle, &length) || static_cast<std::uint64_t>(length.QuadPart) != size) {
      throw std::invalid_argument("File is outside the shared directory or has changed");
    }
    const auto count = (std::min) (size - offset, static_cast<std::uint64_t>(chunk_size));
    std::string bytes(count, '\0');
    LARGE_INTEGER position {};
    position.QuadPart = static_cast<LONGLONG>(offset);
    DWORD transferred = 0;
    if (!SetFilePointerEx(handle, position, nullptr, FILE_BEGIN) ||
        !ReadFile(handle, bytes.data(), static_cast<DWORD>(count), &transferred, nullptr) || transferred != count) {
      throw std::runtime_error("Unable to read file");
    }
    return bytes;
  }

  fs::path default_inbox() {
    HANDLE thread_token = nullptr;
    if (!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY | TOKEN_IMPERSONATE, TRUE, &thread_token) &&
        GetLastError() != ERROR_NO_TOKEN) {
      throw std::runtime_error("Unable to resolve the desktop user's Downloads folder");
    }
    const std::unique_ptr<void, decltype(&CloseHandle)> token(thread_token, CloseHandle);
    PWSTR downloads = nullptr;
    const auto status = SHGetKnownFolderPath(FOLDERID_Downloads, KF_FLAG_DONT_VERIFY, thread_token, &downloads);
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> path(downloads, CoTaskMemFree);
    if (FAILED(status)) {
      throw std::runtime_error("Set the computer receiving folder in StarCore");
    }
    return fs::path(downloads) / "StarCore";
  }

  fs::path receiving_directory(const std::vector<std::string> &paths) {
    if (paths.empty() || paths.front().empty()) {
      return default_inbox();
    }
    const fs::path inbox(std::u8string(paths.front().begin(), paths.front().end()));
    if (!inbox.is_absolute()) {
      throw std::invalid_argument("Receiving path must be absolute");
    }
    return inbox;
  }

  constexpr std::uint64_t first_drive_id = 0x40000000ULL;  ///< Drive IDs are distinct from shortcut indexes.

  std::optional<download_root> local_drive(std::uint64_t id) {
    if (id < first_drive_id || id >= first_drive_id + 26) {
      return std::nullopt;
    }
    const auto index = id - first_drive_id;
    const wchar_t path[] {static_cast<wchar_t>(L'A' + index), L':', L'\\', L'\0'};
    const auto type = GetDriveTypeW(path);
    if (type == DRIVE_FIXED || type == DRIVE_REMOVABLE || type == DRIVE_CDROM || type == DRIVE_RAMDISK) {
      return download_root {id, path};
    }
    return std::nullopt;
  }

  std::vector<download_root> local_drives() {
    std::vector<download_root> roots;
    const DWORD drives = GetLogicalDrives();
    for (unsigned int index = 0; index < 26; ++index) {
      if ((drives & (1UL << index)) != 0) {
        if (auto drive = local_drive(first_drive_id + index)) {
          roots.push_back(std::move(*drive));
        }
      }
    }
    return roots;
  }

  std::vector<download_root> download_roots(const std::vector<std::string> &paths, std::vector<download_root> drives) {
    std::vector<download_root> roots;
    for (std::size_t index = 1; index < paths.size(); ++index) {
      const auto &entry = paths[index];
      auto path = fs::path(std::u8string(entry.begin(), entry.end())).lexically_normal();
      if (path.is_absolute()) {
        if (!path.has_filename() && path.has_relative_path()) {
          path = path.parent_path();
        }
        roots.push_back({index, std::move(path)});
      }
    }
    roots.insert(roots.end(), std::make_move_iterator(drives.begin()), std::make_move_iterator(drives.end()));
    return roots;
  }

  upload::upload(const fs::path &inbox, std::string_view name, std::uint64_t size):
      filename_ {component(name)},
      size_ {size} {
    if (!inbox.is_absolute() || size > static_cast<std::uint64_t>((std::numeric_limits<std::streamoff>::max)())) {
      throw std::invalid_argument("Invalid receiving directory or file size");
    }
    fs::create_directories(inbox);
    directory_ = fs::canonical(inbox);
    // Reserving an exclusive directory also works on volumes without hard links.
    for (unsigned int suffix = 0; suffix < 32; ++suffix) {
      const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
      const auto staging = directory_ / (std::string(partial_prefix) + std::to_string(stamp) + "-" + std::to_string(suffix));
      if (!fs::create_directory(staging)) {
        continue;
      }
      temporary_ = staging / "payload";
      file_.open(temporary_, std::ios::binary);
      if (file_) {
        return;
      }
      std::error_code ignored;
      fs::remove(temporary_, ignored);
      fs::remove(staging, ignored);
      break;
    }
    throw std::runtime_error("Unable to create an incoming file");
  }

  upload::~upload() {
    if (!temporary_.empty()) {
      file_.close();
      try {
        platf::with_desktop_user([&] {
          std::error_code ignored;
          fs::remove(temporary_, ignored);
          fs::remove(temporary_.parent_path(), ignored);
        });
      } catch (const std::exception &) {
        // If the desktop user has logged out, leave the temporary file rather than deleting as SYSTEM.
      }
    }
  }

  void upload::append(std::uint64_t offset, std::string_view data) {
    if (offset != written_ || data.empty() || data.size() > chunk_size || data.size() > size_ - written_) {
      throw std::invalid_argument("Invalid upload range");
    }
    file_.write(data.data(), static_cast<std::streamsize>(data.size()));
    if (!file_) {
      throw std::runtime_error("Unable to write incoming file");
    }
    written_ += data.size();
  }

  std::string upload::finish() {
    if (temporary_.empty() || size_ != written_) {
      throw std::invalid_argument("Incoming file is incomplete");
    }
    file_.close();
    if (file_.fail()) {
      throw std::runtime_error("Unable to save incoming file");
    }
    for (unsigned int suffix = 0; suffix < 10000; ++suffix) {
      const auto name = suffix == 0 ? filename_ : fs::path {filename_.stem().native() + L" (" + std::to_wstring(suffix) + L")" + filename_.extension().native()};
      if (MoveFileW(temporary_.c_str(), (directory_ / name).c_str())) {
        std::error_code ignored;
        fs::remove(temporary_.parent_path(), ignored);
        temporary_.clear();
        const auto utf8 = name.u8string();
        return {utf8.begin(), utf8.end()};
      }
      const auto error = GetLastError();
      if (error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS) {
        throw std::system_error(error, std::system_category(), "Saving incoming file");
      }
    }
    throw std::runtime_error("Too many files with the same name");
  }
}  // namespace file_transfer
#endif
