#include "curl_tls.h"
#include "logger.h"

#include <curl/curl.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <system_error>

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
std::string g_ca_blob;        // содержимое cacert.pem, живёт до конца программы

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
// Может ли активный TLS-бэкенд использовать системное хранилище Windows.
// Активный бэкенд стоит в начале ssl_version, неактивные - в скобках.
bool has_native_ca() {
    const curl_version_info_data* info = curl_version_info(CURLVERSION_NOW);
    if (!info || !info->ssl_version) return false;
    const std::string ssl = info->ssl_version;

    // Schannel использует хранилище Windows по умолчанию.
    if (ssl.rfind("Schannel", 0) == 0) return true;

#if LIBCURL_VERSION_NUM >= 0x074700  // 7.71.0
    // OpenSSL умеет это через CURLSSLOPT_NATIVE_CA.
    if (ssl.rfind("OpenSSL", 0) == 0) return info->version_num >= 0x074700;
#endif
    return false;
}
#endif

void load_bundle() {
    const fs::path dir = exe_dir();
    if (dir.empty()) return;

    const fs::path cert = dir / "cacert.pem";
    std::error_code ec;
    if (!fs::is_regular_file(cert, ec)) return;

    std::ifstream file(cert, std::ios::binary);
    if (!file) return;

    std::string data{std::istreambuf_iterator<char>(file),
                     std::istreambuf_iterator<char>()};
    if (data.empty()) return;

    g_ca_blob = std::move(data);
    g_ca_info_path = to_utf8(cert);
    g_result.ca_info_active = true;
    LOG_INFO("TLS: using CA bundle: " << g_ca_info_path);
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
        LOG_INFO("TLS: using Windows native CA store");
        return;
    }
    LOG_WARN("TLS: native CA store unavailable, trying cacert.pem");
#endif

    load_bundle();

    if (!g_result.ca_info_active) {
#ifdef _WIN32
        g_result.error =
            "No TLS CA source: native store unavailable and no readable "
            "cacert.pem next to the exe.";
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

    if (!g_ca_blob.empty()) {
#if LIBCURL_VERSION_NUM >= 0x074D00  // 7.77.0
        // Передаём содержимое, а не путь: нет проблем с кириллицей в пути.
        curl_blob blob{};
        blob.data = g_ca_blob.data();
        blob.len = g_ca_blob.size();
        blob.flags = CURL_BLOB_NOCOPY;
        if (curl_easy_setopt(curl, CURLOPT_CAINFO_BLOB, &blob) == CURLE_OK) {
            return true;
        }
#endif
        return curl_easy_setopt(curl, CURLOPT_CAINFO,
                                g_ca_info_path.c_str()) == CURLE_OK;
    }

    // Linux: системное хранилище. Windows без источника CA: false.
    return g_result.error.empty();
}

} // namespace curl_tls
