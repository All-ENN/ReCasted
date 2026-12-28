// SPDX-License-Identifier: MIT
#include "http_fetch.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#else
#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace rc::fetch {

namespace {

constexpr uint64_t kHardMaxBytes = 128ull * 1024ull * 1024ull;

#if defined(_WIN32)

std::wstring ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

bool DownloadWinHttp(const std::string& url, uint64_t max_bytes,
                     std::vector<uint8_t>& out_data,
                     const DownloadProgressFn& progress,
                     const std::atomic<bool>* cancel_flag,
                     std::string* out_error) {
    std::wstring wurl = ToWide(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{};
    wchar_t path[2048]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc)) {
        if (out_error) *out_error = "Invalid download URL";
        return false;
    }

    HINTERNET session = WinHttpOpen(L"ReCasted/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        if (out_error) *out_error = "WinHttpOpen failed";
        return false;
    }
    WinHttpSetTimeouts(session, 15000, 15000, 30000, 60000);

    HINTERNET connect = WinHttpConnect(session, host, uc.nPort, 0);
    if (!connect) {
        WinHttpCloseHandle(session);
        if (out_error) *out_error = "WinHttpConnect failed";
        return false;
    }

    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET request = WinHttpOpenRequest(connect, L"GET", path, nullptr, WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!request) {
        WinHttpCloseHandle(connect);
        WinHttpCloseHandle(session);
        if (out_error) *out_error = "WinHttpOpenRequest failed";
        return false;
    }

    bool ok = false;
    if (WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                           WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(request, nullptr)) {
        DWORD status = 0;
        DWORD status_sz = sizeof(status);
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_sz,
                            WINHTTP_NO_HEADER_INDEX);
        if (status != 200) {
            if (out_error) *out_error = "HTTP status " + std::to_string(status);
        } else {
            out_data.clear();
            if (max_bytes > 0) out_data.reserve(static_cast<size_t>(std::min<uint64_t>(max_bytes, kHardMaxBytes)));
            uint8_t buf[65536];
            DWORD read = 0;
            uint64_t total = 0;
            ok = true;
            while (true) {
                if (cancel_flag && cancel_flag->load()) {
                    if (out_error) *out_error = "Cancelled";
                    ok = false;
                    break;
                }
                if (!WinHttpReadData(request, buf, sizeof(buf), &read)) {
                    if (out_error) *out_error = "WinHttpReadData failed";
                    ok = false;
                    break;
                }
                if (read == 0) break;
                total += read;
                if (total > max_bytes) {
                    if (out_error) *out_error = "Download exceeded expected size";
                    ok = false;
                    break;
                }
                out_data.insert(out_data.end(), buf, buf + read);
                if (progress) progress(total, max_bytes);
            }
        }
    } else if (out_error) {
        *out_error = "HTTP request failed (code " + std::to_string(GetLastError()) + ")";
    }

    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return ok;
}

#else

// Dynamic libcurl loader (zero link-time dependency on libcurl).
using curl_global_init_fn = int (*)(long);
using curl_easy_init_fn = void* (*)();
using curl_easy_cleanup_fn = void (*)(void*);
using curl_easy_setopt_fn = int (*)(void*, int, ...);
using curl_easy_perform_fn = int (*)(void*);
using curl_easy_getinfo_fn = int (*)(void*, int, ...);
using curl_easy_strerror_fn = const char* (*)(int);

constexpr int kOptUrl = 10002;
constexpr int kOptWriteData = 10001;
constexpr int kOptWriteFunc = 20011;
constexpr int kOptFollowLocation = 52;
constexpr int kOptConnectTimeout = 78;
constexpr int kOptTimeout = 13;
constexpr int kOptUserAgent = 10018;
constexpr int kOptFailOnError = 45;
constexpr int kOptLowSpeedLimit = 19;
constexpr int kOptLowSpeedTime = 20;
constexpr int kInfoResponseCode = 0x200002;

struct CurlWriteCtx {
    std::vector<uint8_t>* data{};
    uint64_t max_bytes{};
    const DownloadProgressFn* progress{};
    const std::atomic<bool>* cancel{};
    bool overflow{false};
    bool cancelled{false};
};

size_t CurlWriteCallback(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* ctx = static_cast<CurlWriteCtx*>(userdata);
    if (ctx->cancel && ctx->cancel->load()) {
        ctx->cancelled = true;
        return 0;
    }
    const size_t bytes = size * nmemb;
    if (ctx->data->size() + bytes > ctx->max_bytes) {
        ctx->overflow = true;
        return 0;
    }
    ctx->data->insert(ctx->data->end(), reinterpret_cast<uint8_t*>(ptr),
                      reinterpret_cast<uint8_t*>(ptr) + bytes);
    if (ctx->progress && *ctx->progress) {
        (*ctx->progress)(ctx->data->size(), ctx->max_bytes);
    }
    return bytes;
}

bool DownloadLibcurl(const std::string& url, uint64_t max_bytes,
                     std::vector<uint8_t>& out_data,
                     const DownloadProgressFn& progress,
                     const std::atomic<bool>* cancel_flag,
                     std::string* out_error,
                     bool* libcurl_missing) {
    *libcurl_missing = false;
    static void* lib = []() -> void* {
        void* h = dlopen("libcurl.so.4", RTLD_LAZY | RTLD_NODELETE);
        if (!h) h = dlopen("libcurl.so", RTLD_LAZY | RTLD_NODELETE);
        if (h) {
            if (auto ginit = reinterpret_cast<curl_global_init_fn>(dlsym(h, "curl_global_init"))) {
                ginit(3L); // CURL_GLOBAL_DEFAULT
            }
        }
        return h;
    }();
    if (!lib) {
        *libcurl_missing = true;
        return false;
    }
    auto easy_init = reinterpret_cast<curl_easy_init_fn>(dlsym(lib, "curl_easy_init"));
    auto easy_cleanup = reinterpret_cast<curl_easy_cleanup_fn>(dlsym(lib, "curl_easy_cleanup"));
    auto easy_setopt = reinterpret_cast<curl_easy_setopt_fn>(dlsym(lib, "curl_easy_setopt"));
    auto easy_perform = reinterpret_cast<curl_easy_perform_fn>(dlsym(lib, "curl_easy_perform"));
    auto easy_getinfo = reinterpret_cast<curl_easy_getinfo_fn>(dlsym(lib, "curl_easy_getinfo"));
    auto easy_strerror = reinterpret_cast<curl_easy_strerror_fn>(dlsym(lib, "curl_easy_strerror"));
    if (!easy_init || !easy_cleanup || !easy_setopt || !easy_perform) {
        *libcurl_missing = true;
        return false;
    }

    void* handle = easy_init();
    if (!handle) {
        if (out_error) *out_error = "curl_easy_init failed";
        return false;
    }

    out_data.clear();
    out_data.reserve(static_cast<size_t>(std::min<uint64_t>(max_bytes, kHardMaxBytes)));
    CurlWriteCtx wctx{&out_data, max_bytes, &progress, cancel_flag};

    easy_setopt(handle, kOptUrl, url.c_str());
    easy_setopt(handle, kOptFollowLocation, 1L);
    easy_setopt(handle, kOptFailOnError, 1L);
    easy_setopt(handle, kOptConnectTimeout, 15L);
    easy_setopt(handle, kOptLowSpeedLimit, 1024L);
    easy_setopt(handle, kOptLowSpeedTime, 25L);
    easy_setopt(handle, kOptTimeout, 300L);
    easy_setopt(handle, kOptUserAgent, "ReCasted/1.0");
    easy_setopt(handle, kOptWriteFunc, &CurlWriteCallback);
    easy_setopt(handle, kOptWriteData, &wctx);

    const int res = easy_perform(handle);
    long http_code = 0;
    if (easy_getinfo) {
        easy_getinfo(handle, kInfoResponseCode, &http_code);
    }
    const char* err_str = (res != 0 && easy_strerror) ? easy_strerror(res) : nullptr;
    easy_cleanup(handle);

    if (res != 0) {
        if (out_error) {
            if (wctx.cancelled) *out_error = "Cancelled";
            else if (wctx.overflow) *out_error = "Download exceeded expected size";
            else if (http_code >= 400) *out_error = "HTTP status " + std::to_string(http_code);
            else *out_error = err_str ? err_str : ("curl error " + std::to_string(res));
        }
        return false;
    }
    return true;
}

bool DownloadCurlCli(const std::string& url, uint64_t max_bytes,
                     std::vector<uint8_t>& out_data,
                     const DownloadProgressFn& progress,
                     const std::atomic<bool>* cancel_flag,
                     std::string* out_error) {
    int pipefd[2]{-1, -1};
    if (pipe(pipefd) != 0) {
        if (out_error) *out_error = "Failed to create pipe for curl";
        return false;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        if (out_error) *out_error = "fork() failed";
        return false;
    }
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[1]);
        execlp("curl", "curl", "-fsSL", "--connect-timeout", "15", "--max-time", "300",
               "-A", "ReCasted/1.0", url.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    close(pipefd[1]);
    out_data.clear();
    out_data.reserve(static_cast<size_t>(std::min<uint64_t>(max_bytes, kHardMaxBytes)));
    uint8_t buf[65536];
    bool ok = true;
    while (true) {
        if (cancel_flag && cancel_flag->load()) {
            kill(pid, SIGTERM);
            if (out_error) *out_error = "Cancelled";
            ok = false;
            break;
        }
        struct pollfd pfd{};
        pfd.fd = pipefd[0];
        pfd.events = POLLIN;
        const int pr = poll(&pfd, 1, 200);
        if (pr == 0) {
            continue;
        }
        if (pr < 0) {
            if (errno == EINTR) continue;
            if (out_error) *out_error = "poll() error reading from curl";
            ok = false;
            break;
        }
        ssize_t n = read(pipefd[0], buf, sizeof(buf));
        if (n == 0) break;
        if (n < 0) {
            if (errno == EINTR) continue;
            if (out_error) *out_error = "Read error from curl";
            ok = false;
            break;
        }
        if (out_data.size() + static_cast<size_t>(n) > max_bytes) {
            kill(pid, SIGTERM);
            if (out_error) *out_error = "Download exceeded expected size";
            ok = false;
            break;
        }
        out_data.insert(out_data.end(), buf, buf + n);
        if (progress) progress(out_data.size(), max_bytes);
    }
    close(pipefd[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    if (ok && (!WIFEXITED(status) || WEXITSTATUS(status) != 0)) {
        if (out_error) *out_error = "curl exited with error";
        return false;
    }
    return ok;
}

#endif

} // namespace

bool DownloadToMemory(const std::string& url, uint64_t expected_size,
                      std::vector<uint8_t>& out_data,
                      const DownloadProgressFn& progress,
                      const std::atomic<bool>* cancel_flag,
                      std::string* out_error) {
    if (expected_size == 0 || expected_size > kHardMaxBytes) {
        if (out_error) *out_error = "Invalid expected download size";
        return false;
    }
#if defined(_WIN32)
    return DownloadWinHttp(url, expected_size, out_data, progress, cancel_flag, out_error);
#else
    bool missing = false;
    if (DownloadLibcurl(url, expected_size, out_data, progress, cancel_flag, out_error, &missing)) {
        return true;
    }
    if (!missing) {
        return false;
    }
    return DownloadCurlCli(url, expected_size, out_data, progress, cancel_flag, out_error);
#endif
}

} // namespace rc::fetch
