#include "common/types.h"
#include <filesystem>
#include <optional>
#include <string_view>
#include <vector>

namespace Libraries::Kernel {
struct Sigset {
    u32 bits[4]{};
};
struct Pthread {
    u32 id{};
};
thread_local Pthread* g_curthread = nullptr;

s32 posix_sigfillset(Sigset* s) {
    if (s) {
        s->bits[0] = s->bits[1] = s->bits[2] = s->bits[3] = ~0U;
    }
    return 0;
}

s32 posix_pthread_sigmask(s32, const Sigset*, Sigset*) {
    return 0;
}
} // namespace Libraries::Kernel

#include "core/file_sys/fs.h"

namespace Core::FileSys {
bool IsZArchiveFile(const std::filesystem::path&) {
    return false;
}
std::optional<std::vector<u8>> ReadGameFile(const std::filesystem::path&, std::string_view) {
    return std::nullopt;
}
std::filesystem::path MntPoints::GetHostPath(std::string_view guest_directory, bool* is_read_only, HostPathType) {
    if (is_read_only) *is_read_only = true;
    return std::filesystem::path(guest_directory);
}
std::unique_ptr<IFile> MntPoints::Open(std::string_view, bool) {
    return nullptr;
}
} // namespace Core::FileSys
