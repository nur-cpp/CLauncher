#pragma once
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include <curl/curl.h>
#include <openssl/evp.h>

#include "curl_tls.h"

namespace safety {

namespace fs = std::filesystem;

inline bool is_windows_reserved(const std::string& s) {
    std::string stem = s.substr(0, s.find('.'));
    std::transform(stem.begin(), stem.end(), stem.begin(),
                   [](unsigned char c) { return (char)std::toupper(c); });
    static const char* names[] = {"CON", "PRN", "AUX", "NUL"};
    for (auto n : names) if (stem == n) return true;
    if (stem.size() == 4 && (stem.rfind("COM", 0) == 0 || stem.rfind("LPT", 0) == 0) &&
        stem[3] >= '1' && stem[3] <= '9')
        return true;
    return false;
}

inline bool safe_segment(const std::string& s, size_t max_len = 128) {
    if (s.empty() || s.size() > max_len) return false;
    if (s == "." || s == "..") return false;
    if (s.back() == '.') return false;
    for (unsigned char c : s) {
        if (!(std::isalnum(c) || c == '.' || c == '_' || c == '-' || c == '+'))
            return false;
    }
    if (s.find("..") != std::string::npos) return false;
    return !is_windows_reserved(s);
}

inline bool safe_instance_name(const std::string& s) {
    if (s.empty() || s.size() > 64) return false;
    if (s.front() == ' ' || s.back() == ' ' || s.back() == '.') return false;
    if (s == "." || s == "..") return false;
    for (unsigned char c : s) {
        if (!(std::isalnum(c) || c == '.' || c == '_' || c == '-' || c == '+' || c == ' '))
            return false;
    }
    if (s.find("..") != std::string::npos) return false;
    return !is_windows_reserved(s);
}

inline bool safe_rel_path(const std::string& s, fs::path& out) {
    if (s.empty() || s.size() > 512) return false;
    if (s.find('\\') != std::string::npos || s.find(':') != std::string::npos) return false;
    if (s.find('\0') != std::string::npos) return false;
    fs::path p(s);
    if (p.has_root_name() || p.has_root_directory()) return false;
    for (const auto& c : p) {
        if (c == "." || c == ".." || c.empty()) return false;
    }
    out = p;
    return true;
}

inline fs::path normalized_base(const fs::path& base, std::error_code& ec) {
    fs::path b = fs::weakly_canonical(base, ec);
    if (!ec && !b.empty() && b.filename().empty()) b = b.parent_path();
    return b;
}

inline bool is_inside(const fs::path& base, const fs::path& p) {
    std::error_code ec;
    fs::path b = normalized_base(base, ec);
    if (ec) return false;
    fs::path r = fs::weakly_canonical(p, ec);
    if (ec) return false;
    auto [bi, ri] = std::mismatch(b.begin(), b.end(), r.begin(), r.end());
    return bi == b.end() && ri != r.end();
}

inline fs::path join_checked(const fs::path& base, const std::string& rel) {
    fs::path r;
    if (!safe_rel_path(rel, r)) return {};
    fs::path full = base / r;
    return is_inside(base, full) ? full : fs::path{};
}

inline bool is_hex_len(const std::string& h, size_t len) {
    return h.size() == len && std::all_of(h.begin(), h.end(),
        [](unsigned char c) { return std::isxdigit(c) != 0; });
}
inline bool is_sha1_hex(const std::string& h)   { return is_hex_len(h, 40); }
inline bool is_sha256_hex(const std::string& h) { return is_hex_len(h, 64); }

inline std::string to_lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

inline bool digest_file(const fs::path& path, const EVP_MD* md, std::string& out_hex) {
#ifdef _WIN32
    FILE* f = _wfopen(path.wstring().c_str(), L"rb");
#else
    FILE* f = std::fopen(path.c_str(), "rb");
#endif
    if (!f) return false;
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    if (!ctx || EVP_DigestInit_ex(ctx.get(), md, nullptr) != 1) { std::fclose(f); return false; }
    unsigned char buf[16384];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) {
        if (EVP_DigestUpdate(ctx.get(), buf, n) != 1) { std::fclose(f); return false; }
    }
    bool read_ok = !std::ferror(f);
    std::fclose(f);
    if (!read_ok) return false;
    unsigned char out[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (EVP_DigestFinal_ex(ctx.get(), out, &len) != 1) return false;
    static constexpr char hex[] = "0123456789abcdef";
    out_hex.resize(len * 2);
    for (unsigned i = 0; i < len; ++i) {
        out_hex[i * 2]     = hex[out[i] >> 4];
        out_hex[i * 2 + 1] = hex[out[i] & 0x0F];
    }
    return true;
}

inline bool verify_sha256(const fs::path& path, const std::string& expected) {
    if (!is_sha256_hex(expected)) return false;
    std::string actual;
    return digest_file(path, EVP_sha256(), actual) && actual == to_lower(expected);
}
inline bool verify_sha512(const fs::path& path, const std::string& expected) {
    if (!is_hex_len(expected, 128)) return false;
    std::string actual;
    return digest_file(path, EVP_sha512(), actual) && actual == to_lower(expected);
}

inline std::string https_host(const std::string& url) {
    static const std::string scheme = "https://";
    if (url.rfind(scheme, 0) != 0) return {};
    size_t start = scheme.size();
    size_t end = url.find_first_of("/?#", start);
    std::string authority = url.substr(start, end == std::string::npos ? end : end - start);
    if (authority.empty() || authority.find('@') != std::string::npos) return {};
    size_t colon = authority.find(':');
    std::string host = authority.substr(0, colon);
    return to_lower(host);
}

inline bool url_host_allowed(const std::string& url, const std::vector<std::string>& allow) {
    std::string h = https_host(url);
    if (h.empty()) return false;
    for (const auto& a : allow) {
        if (h == a) return true;
        if (h.size() > a.size() && h.compare(h.size() - a.size(), a.size(), a) == 0 &&
            h[h.size() - a.size() - 1] == '.')
            return true;
    }
    return false;
}

inline const std::vector<std::string>& default_hosts() {
    static const std::vector<std::string> h = {
        "piston-meta.mojang.com", "piston-data.mojang.com", "launchermeta.mojang.com",
        "libraries.minecraft.net", "resources.download.minecraft.net",
        "maven.fabricmc.net", "meta.fabricmc.net",
        "maven.quiltmc.org", "meta.quiltmc.org",
        "maven.minecraftforge.net", "files.minecraftforge.net",
        "maven.neoforged.net", "meta.prismlauncher.org",
        "api.modrinth.com", "cdn.modrinth.com",
        "api.adoptium.net", "github.com", "objects.githubusercontent.com"
    };
    return h;
}

inline bool harden_curl(CURL* c) {
    bool ok = curl_tls::apply(c);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_SSLVERSION, (long)CURL_SSLVERSION_TLSv1_2);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
#if LIBCURL_VERSION_NUM >= 0x075500  // 7.85.0
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "https");
#else
    curl_easy_setopt(c, CURLOPT_PROTOCOLS, (long)CURLPROTO_HTTPS);
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS, (long)CURLPROTO_HTTPS);
#endif
    return ok;
}

struct HttpResult {
    bool ok = false;
    long code = 0;
    std::string body;
    std::string error;
};

namespace detail {
struct Sink { std::string* buf; size_t max; };
inline size_t sink_cb(void* p, size_t sz, size_t n, void* ud) {
    auto* s = static_cast<Sink*>(ud);
    size_t add = sz * n;
    if (s->buf->size() + add > s->max) return 0;   // abort: слишком большой ответ
    s->buf->append(static_cast<char*>(p), add);
    return add;
}

inline std::string unique_tmp_suffix() {
    static std::atomic<unsigned long long> counter{0};
    const auto seq = counter.fetch_add(1, std::memory_order_relaxed);
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
#ifdef _WIN32
    const long pid = static_cast<long>(_getpid());
#else
    const long pid = static_cast<long>(::getpid());
#endif
    return ".tmp." + std::to_string(pid) + "." + std::to_string(ticks) + "." + std::to_string(seq);
}
}  // namespace detail

inline HttpResult http_get(const std::string& url,
                           const std::vector<std::string>& allow_hosts,
                           size_t max_bytes = 32u * 1024 * 1024,
                           long timeout_sec = 30) {
    HttpResult r;
    if (!url_host_allowed(url, allow_hosts)) { r.error = "URL not allowed: " + url; return r; }
    CURL* c = curl_easy_init();
    if (!c) { r.error = "curl_easy_init failed"; return r; }
    if (!harden_curl(c)) { curl_easy_cleanup(c); r.error = "TLS not configured"; return r; }
    detail::Sink sink{&r.body, max_bytes};
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_USERAGENT, "CLauncher");
    curl_easy_setopt(c, CURLOPT_TIMEOUT, timeout_sec);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, detail::sink_cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &sink);
    CURLcode rc = curl_easy_perform(c);
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &r.code);
    curl_easy_cleanup(c);
    if (rc != CURLE_OK) { r.error = curl_easy_strerror(rc); return r; }
    r.ok = true;
    return r;
}

// ---------------------------------------------------------------------------
// 4. Запуск Java
// ---------------------------------------------------------------------------

// JVM-опции из внешних профилей, которые дают выполнение кода или обход защит.
inline bool blocked_jvm_arg(const std::string& a) {
    static const char* bad[] = {
        "-javaagent", "-agentlib", "-agentpath", "-Xrun", "-Xbootclasspath",
        "-XX:OnError", "-XX:OnOutOfMemoryError", "-XX:Flags", "-XX:VMOptionsFile",
        "-XX:+UnlockDiagnosticVMOptions"
    };
    for (auto b : bad) if (a.rfind(b, 0) == 0) return true;
    return false;
}

// Вызвать один раз в начале main(): игра и установщики не должны
// наследовать переменные, подмешивающие опции JVM.
inline void scrub_java_env() {
    static const char* vars[] = {"JAVA_TOOL_OPTIONS", "_JAVA_OPTIONS", "JDK_JAVA_OPTIONS"};
    for (auto v : vars) {
#ifdef _WIN32
        _putenv_s(v, "");
#else
        unsetenv(v);
#endif
    }
}

// ---------------------------------------------------------------------------
// 5. Файлы
// ---------------------------------------------------------------------------

// Атомарная запись: уникальный .tmp + rename.
inline bool atomic_write(const fs::path& path, const std::string& content) {
    fs::path tmp = path;
    tmp += detail::unique_tmp_suffix();
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.flush();
        if (!out) {
            std::error_code ec;
            fs::remove(tmp, ec);
            return false;
        }
    }
    std::error_code ec;
    fs::rename(tmp, path, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

}  // namespace safety
