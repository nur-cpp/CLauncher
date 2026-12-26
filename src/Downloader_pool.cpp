#include "MinecraftInstaller.h"
#include "Downloader.h"
#include "Downloader_internal.h"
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

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace downloader {
    bool download_item(CURL* curl, const DownloadItem& it);

    bool parallel_download(std::vector<DownloadItem> items, const std::string& stage_label, unsigned max_workers, int pct_from, int pct_to) {
        if (MinecraftInstaller::is_cancelled()) { set_install_error("Cancelled by user"); return false; }
        if (items.empty()) return true;
        ensure_curl_global();
        std::vector<DownloadItem> todo;
        todo.reserve(items.size());
        for (auto& it : items) {
            if (MinecraftInstaller::is_cancelled()) { set_install_error("Cancelled by user"); return false; }
            bool cached = false;
            if (fs::exists(it.dest)) {
                if (it.size > 0) {
                    std::error_code ec;
                    cached = (fs::file_size(it.dest, ec) == it.size && !ec);
                } else {
                    cached = it.sha1.empty() ? true : verify_sha1(it.dest, it.sha1);
                }
            }
            if (!cached) todo.push_back(std::move(it));
        }
        if (todo.empty()) return true;

        const size_t total = todo.size();
        unsigned hw = std::thread::hardware_concurrency();
        if (hw == 0) hw = 4;
        unsigned by_cpu = hw * 4;
        unsigned by_files = 16;
        if (total <= 10) by_files = 4;
        else if (total <= 100) by_files = 8;
        unsigned workers = std::min(by_cpu, by_files);
        workers = std::min(workers, max_workers);
        if (const char* env = std::getenv("LAUNCHER_DL_THREADS")) {
            long n = std::strtol(env, nullptr, 10);
            if (n >= 1 && n <= 64) workers = static_cast<unsigned>(n);
        }
        if (workers > total) workers = static_cast<unsigned>(total);
        g_stage_label = stage_label;
        LOG_INFO(stage_label << ": " << total << " files to download, " << workers << " threads");

        size_t bytes_total = 0;
        for (const auto& it : todo) if (it.size > 0) bytes_total += it.size;
        reset_speed_state();
        g_stage_pct_from = pct_from;
        g_stage_pct_to = pct_to;

        std::atomic<size_t> next(0), done(0);
        std::atomic<int> workers_alive(workers);
        std::mutex fail_mtx;
        std::vector<DownloadItem> failed;

        auto worker = [&] {
            CURL* curl = curl_easy_init();
            if (!curl) { workers_alive.fetch_sub(1); return; }
            for (;;) {
                if (MinecraftInstaller::is_cancelled()) break;
                size_t i = next.fetch_add(1);
                if (i >= total) break;
                const DownloadItem& it = todo[i];
                bool ok = download_item(curl, it);
                if (!ok && !MinecraftInstaller::is_cancelled()) ok = download_item(curl, it);
                if (!ok && !MinecraftInstaller::is_cancelled()) {
                    std::lock_guard<std::mutex> lk(fail_mtx);
                    failed.push_back(it);
                }
                done.fetch_add(1);
            }
            curl_easy_cleanup(curl);
            workers_alive.fetch_sub(1);
        };

        std::vector<std::thread> pool;
        pool.reserve(workers);
        for (unsigned w = 0; w < workers; ++w) pool.emplace_back(worker);

        auto pct_now = [&](size_t files_done) -> int {
            double frac = 0.0;
            if (bytes_total > 0) {
                size_t bytes_done = g_bytes_done.load(std::memory_order_relaxed);
                if (bytes_done > bytes_total) bytes_done = bytes_total;
                frac = static_cast<double>(bytes_done) / static_cast<double>(bytes_total);
            } else if (total > 0) {
                frac = static_cast<double>(files_done) / static_cast<double>(total);
            }
            if (pct_from < 0 || pct_to <= pct_from) return static_cast<int>(100.0 * frac);
            return pct_from + static_cast<int>((pct_to - pct_from) * frac);
        };
        auto publish = [&](size_t d) {
            if (bytes_total == 0) { report_progress(pct_now(d), stage_label.c_str()); return; }
            size_t bytes_done = g_bytes_done.load(std::memory_order_relaxed);
            if (bytes_done > bytes_total) bytes_done = bytes_total;
            update_speed_eta(bytes_done, bytes_total);
            if (!g_progress_fn) return;
            g_progress_fn(bytes_done, bytes_total, stage_label.c_str(), g_progress_user);
        };
        bool ok = true;
        while (done.load(std::memory_order_relaxed) < total) {
            if (MinecraftInstaller::is_cancelled()) { set_install_error("Cancelled by user"); ok = false; break; }
            if (workers_alive.load() == 0 && done.load() < total) { set_install_error("Download failed: all workers exited"); ok = false; break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            size_t d = done.load(std::memory_order_relaxed);
            publish(d);
        }
        for (auto& t : pool) t.join();
        if (!MinecraftInstaller::is_cancelled()) publish(total);

        if (MinecraftInstaller::is_cancelled()) { set_install_error("Cancelled by user"); ok = false; }
        if (!MinecraftInstaller::is_cancelled() && !failed.empty()) {
            LOG_WARN(stage_label << ": " << failed.size() << " file(s) failed in pool, retrying one by one...");
            std::vector<DownloadItem> still_failed;
            for (const auto& it : failed) {
                if (MinecraftInstaller::is_cancelled()) { set_install_error("Cancelled by user"); ok = false; break; }
                if (!download_item_once(it)) still_failed.push_back(it);
                if (!MinecraftInstaller::is_cancelled()) publish(total);
            }
            if (!still_failed.empty()) {
                const auto& first = still_failed.front();
                std::string msg = "Failed to download: " + first.url;
                if (!first.label.empty()) msg += " (" + first.label + ")";
                if (still_failed.size() > 1) msg += " and " + std::to_string(still_failed.size() - 1) + " more";
                g_last_error = msg;
                for (const auto& it : still_failed) LOG_ERROR("Failed to download: " << it.url << (it.label.empty() ? "" : " (" + it.label + ")"));
                ok = false;
            }
        }
        if (MinecraftInstaller::is_cancelled()) { set_install_error("Cancelled by user"); ok = false; }
        reset_speed_state();
        return ok;
    }
}
