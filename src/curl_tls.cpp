#include "curl_tls.h"
#include "logger.h"
#include "paths.h"

#include <curl/curl.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace curl_tls {
namespace {

std::once_flag g_once;
Result g_result;              // заполняется один раз в init_impl()
bool g_ready = false;         // curl_global_init прошёл успешно
bool g_native_ca = false;
std::string g_ca_info_path;   // UTF-8

// Каталог исполняемого файла. Пустой путь, если определить не удалось:
// на текущий каталог не откатываемся, туда могут подложить чужой cacert.pem.
fs::path exe_dir() {
#ifdef _WIN32
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(),
                                           static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size()) {
            buf.resize(n);
            return fs::path(buf).parent_path();
        }
        if (buf.size() >= 32768) return {};
        buf.resize(buf.size() * 2);  // длинный путь
    }
#else
    std::error_code ec;
    const fs::path exe = fs::read_symlink("/proc/self/exe", ec);
    return ec ? fs::path{} : exe.parent_path();
#endif
}

std::string to_utf8(const fs::path& p) {
    const auto u8 = p.u8string();  // std::string в C++17, std::u8string в C++20
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

#ifdef _WIN32
// Системное хранилище Windows умеет только Schannel. OpenSSL-сборка libcurl
// не поддерживает CURLSSLOPT_NATIVE_CA и требует CAINFO с путём к бандлу.
bool has_native_ca() {
    const curl_version_info_data* info = curl_version_info(CURLVERSION_NOW);
    if (!info || !info->ssl_version) return false;
    const std::string ssl = info->ssl_version;
    return ssl.rfind("Schannel", 0) == 0;
}
#endif

// Проверяем, что это читаемый PEM-бандл, а не случайный файл.
// В бандлах из MSYS2/CI первая строка может быть комментарием (# ...),
// поэтому BEGIN CERTIFICATE ищем в первых 8 КБ, а не только в первой строке.
bool valid_bundle(const fs::path& cert, std::string& reason) {
    std::error_code ec;
    if (!fs::exists(cert, ec)) {
        reason = ec ? ("exists failed: " + ec.message()) : "does not exist";
        return false;
    }
    if (!fs::is_regular_file(cert, ec)) {
        reason = ec ? ("is_regular_file failed: " + ec.message())
                    : "not a regular file";
        return false;
    }
    const auto size = fs::file_size(cert, ec);
    if (ec) {
        reason = "file_size failed: " + ec.message();
        return false;
    }
    if (size <= 10 * 1024) {
        reason = "size <= 10 KB (" + std::to_string(size) + " bytes)";
        return false;
    }

    std::ifstream file(cert, std::ios::binary);
    if (!file) {
        reason = "failed to open";
        return false;
    }
    std::string head(8192, '\0');
    file.read(head.data(), static_cast<std::streamsize>(head.size()));
    head.resize(static_cast<size_t>(file.gcount()));
    if (head.find("-----BEGIN CERTIFICATE-----") == std::string::npos) {
        reason = "BEGIN CERTIFICATE not found in first 8 KB";
        return false;
    }
    reason = "ok";
    return true;
}

bool load_bundle() {
    std::error_code ec;
    std::vector<fs::path> candidates;
    if (const fs::path dir = exe_dir(); !dir.empty())
        candidates.push_back(dir / "cacert.pem");
    candidates.push_back(launcher_paths::launcher_dir() / "cacert.pem");
    candidates.push_back(fs::current_path(ec) / "cacert.pem");

    for (const fs::path& cert : candidates) {
        std::string reason;
        const bool ok = valid_bundle(cert, reason);
        LOG_INFO("TLS: CA candidate: " << to_utf8(cert) << " -> " << reason);
        if (!ok) continue;
        g_ca_info_path = to_utf8(cert);
        g_result.ca_info_active = true;
        LOG_INFO("TLS: using local CA bundle: " << g_ca_info_path);
        return true;
    }
    return false;
}

void init_impl() {
    const CURLcode rc = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (rc != CURLE_OK) {
        g_result.error =
            std::string("curl_global_init failed: ") + curl_easy_strerror(rc);
        LOG_ERROR(g_result.error);
        return;
    }
    g_ready = true;

#ifdef _WIN32
    if (has_native_ca()) {
        g_native_ca = true;
        g_result.native_ca_active = true;
        LOG_INFO("TLS: using Schannel native CA store.");
        return;
    }
    LOG_WARN("TLS: non-Schannel backend, trying local cacert.pem");
#endif

    load_bundle();

    if (!g_result.ca_info_active && !g_result.native_ca_active) {
#ifdef _WIN32
        g_result.error =
            "No TLS CA source: native store unavailable and no readable "
            "cacert.pem next to the exe, in launcher dir, or in cwd.";
        LOG_ERROR(g_result.error);
#else
        LOG_INFO("TLS: no local cacert.pem; relying on system CA store");
#endif
    }
}

} // namespace

Result initialize() {
    std::call_once(g_once, init_impl);
    return g_result;
}

std::string ca_bundle_path() {
    std::call_once(g_once, init_impl);
    return g_ca_info_path;
}

// Проверку сертификатов нигде не отключаем.
bool apply(void* curl_easy_handle) {
    CURL* curl = static_cast<CURL*>(curl_easy_handle);
    if (!curl) return false;

    std::call_once(g_once, init_impl);
    if (!g_ready) return false;

    if (g_native_ca) {
#if LIBCURL_VERSION_NUM >= 0x074700  // 7.71.0
        const CURLcode rc = curl_easy_setopt(
            curl, CURLOPT_SSL_OPTIONS,
            static_cast<long>(CURLSSLOPT_NATIVE_CA));
        // Старый libcurl со Schannel и так использует системное хранилище.
        return rc == CURLE_OK;
#else
        return true;
#endif
    }

    if (!g_ca_info_path.empty()) {
        if (curl_easy_setopt(curl, CURLOPT_CAINFO, g_ca_info_path.c_str()) != CURLE_OK)
            return false;
        if (curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L) != CURLE_OK)
            return false;
        if (curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L) != CURLE_OK)
            return false;
        return true;
    }

    // Linux без локального бандла: системное хранилище.
    return g_result.error.empty();
}

} // namespace curl_tls
