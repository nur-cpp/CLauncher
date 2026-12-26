#pragma once
#include "Downloader.h"

#include <atomic>
#include <cstddef>
#include <string>

namespace downloader {
    extern MinecraftInstaller::ProgressFn g_progress_fn;
    extern void* g_progress_user;
    extern std::atomic<size_t> g_bytes_done;
    extern std::atomic<int> g_verify_inflight;
    extern int g_stage_pct_from;
    extern int g_stage_pct_to;

    void ensure_curl_global();
    void update_speed_eta(size_t bytes_done, size_t bytes_total);
    bool download_item_once(const DownloadItem& it);
    std::string to_lower(std::string s);
}
