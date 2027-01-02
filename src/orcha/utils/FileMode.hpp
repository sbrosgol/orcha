//
// FileMode.hpp - Permissions of the files the server keeps for itself.
//
// Set per file rather than with umask(): steps would inherit a strict umask,
// and every file they create would silently become private.
//

#pragma once

#include <filesystem>
#include <string>
#include <system_error>

#if !defined(_WIN32)
  #include <fcntl.h>
  #include <unistd.h>
#endif

namespace Orcha::Utils {

    inline constexpr auto kOwnerOnly = std::filesystem::perms::owner_read | std::filesystem::perms::owner_write;
    inline constexpr auto kOwnerAndGroupRead = kOwnerOnly | std::filesystem::perms::group_read;

    /// Create @p path empty with at most @p mode if nothing is there, so that
    /// whoever opens it next does not create it more open. Errors are left
    /// for that open to report.
    inline void create_with_mode(const std::filesystem::path& path, std::filesystem::perms mode) {
#if !defined(_WIN32)
        // O_EXCL: never open (and so never close) an existing file here.
        // Closing one drops this process's SQLite locks on it.
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, static_cast<mode_t>(mode));
        if (fd >= 0) ::close(fd);
#else
        (void)path;
        (void)mode;
#endif
    }

    /// Take away permissions of an existing regular file beyond @p mode;
    /// never adds any. Anything else (missing, /dev/stdout) is left alone.
    /// @return an error if the mode is too open and cannot be changed.
    [[nodiscard]] inline std::error_code limit_mode(const std::filesystem::path& path, std::filesystem::perms mode) {
        std::error_code ec;
#if !defined(_WIN32)
        namespace fs = std::filesystem;
        const auto status = fs::status(path, ec);
        if (ec || !fs::is_regular_file(status)) return {};
        const auto extra = status.permissions() & fs::perms::all & ~mode;
        if (extra != fs::perms::none) fs::permissions(path, extra, fs::perm_options::remove, ec);
#else
        (void)path;
        (void)mode;
#endif
        return ec;
    }

} // namespace Orcha::Utils
