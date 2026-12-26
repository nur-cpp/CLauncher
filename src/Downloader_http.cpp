#include "MinecraftInstaller.h"
#include "Downloader.h"
#include "Downloader_internal.h"
#include "curl_tls.h"
#include "logger.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif

#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace downloader {
    static thread_local bool t_count_bytes = false;
    static thread_local size_t t_attempt_bytes = 0;
    static thread_local bool t_write_error = false;

    std::once_flag curl_global_once;
    void ensure_curl_global() { std::call_once(curl_global_once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); }); }
    bool apply_tls(CURL* curl) { ensure_curl_global(); return curl_tls::apply(curl); }

    std::string log_curl_failure(const std::string& url, CURLcode rc, int attempt = 0) {
        std::ostringstream ss;
        ss << "Download failed";
        if (attempt) ss << " (attempt " << attempt << ")";
        ss << " [" << (g_stage_label.empty() ? "down" : g_stage_label.c_str()) << "] "
           << curl_easy_strerror(rc) << ": " << url;
        std::string msg = ss.str();
        LOG_ERROR(msg);
        return msg;
    }

    size_t write_file(void* ptr, size_t size, size_t count, FILE* file) {
        size_t n = fwrite(ptr, size, count, file);
        if (n != count) t_write_error = true;
        size_t nbytes = n * size;
        if (t_count_bytes && nbytes > 0) {
            t_attempt_bytes += nbytes;
            g_bytes_done.fetch_add(nbytes, std::memory_order_relaxed);
        }
        return nbytes;
    }

    static FILE* open_write_binary(const fs::path& path) {
#ifdef _WIN32
        return _wfopen(path.c_str(), L"wb");
#else
        return fopen(path.c_str(), "wb");
#endif
    }

    bool download(const std::string& url, const fs::path& path) {
        ensure_curl_global();
        fs::create_directories(path.parent_path());
        std::string last_fail;
        for (int attempt = 1; attempt <= 2; ++attempt) {
            CURL* curl = curl_easy_init();
            if (!curl) { set_install_error("Failed to initialize curl"); return false; }
            apply_tls(curl);
            FILE* file = open_write_binary(path);
            if (!file) { curl_easy_cleanup(curl); set_install_error("Failed to open " + path.string()); return false; }
            curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
            curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
            curl_easy_setopt(curl, CURLOPT_USERAGENT, "CLauncher/1.0.4");
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_file);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, file);
            curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
            curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
            t_write_error = false;
            CURLcode result = curl_easy_perform(curl);
            if (t_write_error) result = CURLE_WRITE_ERROR;
            t_write_error = false;
            fclose(file);
            curl_easy_cleanup(curl);
            if (result == CURLE_OK) return true;
            fs::remove(path);
            last_fail = log_curl_failure(url, result, attempt);
        }
        if (last_fail.empty()) last_fail = "Download failed: " + url;
        g_last_error = last_fail;
        return false;
    }

    static size_t write_string_callback(void* ptr, size_t size, size_t nmemb, void* userdata) {
        std::string* str = static_cast<std::string*>(userdata);
        str->append(static_cast<char*>(ptr), size * nmemb);
        return size * nmemb;
    }

    json download_json(const std::string& url) {
        ensure_curl_global();
        CURL* curl = curl_easy_init();
        if (!curl) throw std::runtime_error("Failed to initialize curl");
        apply_tls(curl);
        std::string data;
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "CLauncher/1.0.4");
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_string_callback);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &data);
        CURLcode result = curl_easy_perform(curl);
        long http_code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        curl_easy_cleanup(curl);
        if (result != CURLE_OK) {
            LOG_ERROR("Failed to download JSON: " << curl_easy_strerror(result) << " (HTTP code: " << http_code << ") URL: " << url);
            throw std::runtime_error(std::string("Failed to download JSON: ") + curl_easy_strerror(result) + " (HTTP code: " + std::to_string(http_code) + ")");
        }
        if (data.empty()) throw std::runtime_error("Downloaded JSON is empty");
        return json::parse(data);
    }

    bool sha1_of_file(const fs::path& path, std::string& out_hex) {
#ifdef _WIN32
        FILE* file = _wfopen(path.c_str(), L"rb");
#else
        FILE* file = fopen(path.c_str(), "rb");
#endif
        if (!file) return false;
        std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
        if (!ctx || EVP_DigestInit_ex(ctx.get(), EVP_sha1(), nullptr) != 1) { fclose(file); return false; }
        unsigned char buf[8192];
        size_t nread = 0;
        while ((nread = fread(buf, 1, sizeof(buf), file)) > 0) {
            if (EVP_DigestUpdate(ctx.get(), buf, nread) != 1) { fclose(file); return false; }
        }
        if (ferror(file)) { fclose(file); return false; }
        fclose(file);
        unsigned char md[EVP_MAX_MD_SIZE];
        unsigned int md_len = 0;
        if (EVP_DigestFinal_ex(ctx.get(), md, &md_len) != 1) return false;
        static constexpr char hexdigits[] = "0123456789abcdef";
        out_hex.resize(static_cast<size_t>(md_len) * 2);
        for (unsigned int i = 0; i < md_len; ++i) {
            out_hex[i * 2] = hexdigits[(md[i] >> 4) & 0x0F];
            out_hex[i * 2 + 1] = hexdigits[md[i] & 0x0F];
        }
        return true;
    }

    std::string to_lower(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        return s;
    }

    bool verify_sha1(const fs::path& path, const std::string& expected) {
        if (expected.empty()) return true;
        std::string actual;
        if (!sha1_of_file(path, actual)) return false;
        return actual == to_lower(expected);
    }

    size_t json_file_size(const json& j) {
        if (!j.contains("size") || !j["size"].is_number_integer()) return 0;
        try {
            int64_t sz = j["size"].get<int64_t>();
            if (sz <= 0) return 0;
            return static_cast<size_t>(sz);
        } catch (...) { return 0; }
    }

    bool download_item(CURL* curl, const DownloadItem& it) {
        t_count_bytes = false;
        t_attempt_bytes = 0;
        try {
            fs::create_directories(it.dest.parent_path());
            fs::path tmp = it.dest; tmp += ".part";
            FILE* file = open_write_binary(tmp);
            if (!file) return false;
            curl_easy_reset(curl);
            apply_tls(curl);
            curl_easy_setopt(curl, CURLOPT_URL, it.url.c_str());
            curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
            curl_easy_setopt(curl, CURLOPT_USERAGENT, "CLauncher/1.0.3");
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_file);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, file);
            curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
            curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
            curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
            curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 45L);
            t_count_bytes = it.size > 0;
            t_write_error = false;
            CURLcode result = curl_easy_perform(curl);
            if (t_write_error) result = CURLE_WRITE_ERROR;
            t_write_error = false;
            t_count_bytes = false;
            fclose(file);
            bool ok = (result == CURLE_OK);
            if (!ok) log_curl_failure(it.url, result);
            if (ok && !it.sha1.empty()) {
                g_verify_inflight.fetch_add(1, std::memory_order_relaxed);
                ok = verify_sha1(tmp, it.sha1);
                g_verify_inflight.fetch_sub(1, std::memory_order_relaxed);
            }
            if (ok) {
#ifdef _WIN32
                ok = MoveFileExW(tmp.c_str(), it.dest.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
#else
                std::error_code ec; fs::rename(tmp, it.dest, ec); ok = !ec;
#endif
            }
            if (!ok) {
                std::error_code ec; fs::remove(tmp, ec);
                if (t_attempt_bytes != 0) { g_bytes_done.fetch_sub(t_attempt_bytes, std::memory_order_relaxed); t_attempt_bytes = 0; }
            }
            return ok;
        } catch (...) {
            t_count_bytes = false;
            if (t_attempt_bytes != 0) { g_bytes_done.fetch_sub(t_attempt_bytes, std::memory_order_relaxed); t_attempt_bytes = 0; }
            return false;
        }
    }

    bool download_item_once(const DownloadItem& it) {
        ensure_curl_global();
        CURL* curl = curl_easy_init();
        if (!curl) return false;
        bool ok = download_item(curl, it);
        curl_easy_cleanup(curl);
        return ok;
    }
}
