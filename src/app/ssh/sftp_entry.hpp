#pragma once

#include <cstdint>
#include <string>

namespace jtcli {

// One entry in an SFTP directory listing. Fields mirror the subset of
// libssh2_sftp_attributes that the FileBrowser actually renders.
struct SftpEntry {
    std::string name;
    bool is_directory {false};
    std::uint64_t size {0};
    std::uint64_t mtime {0};        // unix seconds
    std::uint32_t permissions {0};  // POSIX-style mode bits
    std::uint32_t uid {0};
    std::uint32_t gid {0};
};

}  // namespace jtcli
