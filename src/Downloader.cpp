#include "MinecraftInstaller.h"
#include "Downloader.h"
#include "Downloader_internal.h"
#include "logger.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace MinecraftInstaller {
    std::atomic<double> g_download_speed_mbps{0.0};
    std::atomic<int> g_download_eta_seconds{-1};
    std::atomic<bool> g_download_checking{false};
}

namespace downloader {
    std::string g_stage_label;
    MinecraftInstaller::ProgressFn g_progress_fn = nullptr;
    void* g_progress_user = nullptr;
    std::string g_last_error;

    void set_install_error(const std::string& msg) {
        g_last_error = msg;
        LOG_ERROR(msg);
    }

    std::atomic<size_t> g_bytes_done{0};
    std::atomic<int> g_verify_inflight{0};
    int g_stage_pct_from = -1;
    int g_stage_pct_to = -1;

    std::chrono::steady_clock::time_point g_stage_start_time = std::chrono::steady_clock::now();
    size_t g_stage_bytes_at_start = 0;

    constexpr double kSpeedWarmupSec = 3.0;
    constexpr double kMinEtaSpeedMbps = 0.02;
    constexpr int kMaxEtaSec = 86400;

    void report_progress(int pct, const char* stage) {
        if (!g_progress_fn) return;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        g_progress_fn(static_cast<size_t>(pct), 0, stage, g_progress_user);
    }

    void reset_speed_state() {
        g_stage_start_time = std::chrono::steady_clock::now();
        g_stage_bytes_at_start = 0;
        g_bytes_done.store(0, std::memory_order_relaxed);
        g_verify_inflight.store(0, std::memory_order_relaxed);
        g_stage_pct_from = -1;
        g_stage_pct_to = -1;
        MinecraftInstaller::g_download_speed_mbps.store(0.0, std::memory_order_relaxed);
        MinecraftInstaller::g_download_eta_seconds.store(-1, std::memory_order_relaxed);
        MinecraftInstaller::g_download_checking.store(false, std::memory_order_relaxed);
    }

    void update_speed_eta(size_t bytes_done, size_t bytes_total) {
        if (bytes_total == 0) return;
        if (bytes_done > bytes_total) bytes_done = bytes_total;
        bool hashing = g_verify_inflight.load(std::memory_order_relaxed) > 0;
        if (hashing) {
            MinecraftInstaller::g_download_checking.store(true, std::memory_order_relaxed);
            return;
        }
        MinecraftInstaller::g_download_checking.store(false, std::memory_order_relaxed);
        double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_stage_start_time).count();
        if (elapsed < kSpeedWarmupSec) {
            MinecraftInstaller::g_download_speed_mbps.store(0.0, std::memory_order_relaxed);
            MinecraftInstaller::g_download_eta_seconds.store(-1, std::memory_order_relaxed);
            return;
        }
        size_t transferred = (bytes_done >= g_stage_bytes_at_start) ? (bytes_done - g_stage_bytes_at_start) : 0;
        double speed_mbps = (static_cast<double>(transferred) / 1024.0 / 1024.0) / elapsed;
        MinecraftInstaller::g_download_speed_mbps.store(speed_mbps, std::memory_order_relaxed);
        size_t remaining = bytes_total - bytes_done;
        if (remaining < 1024 * 1024) {
            MinecraftInstaller::g_download_eta_seconds.store(1, std::memory_order_relaxed);
            return;
        }
        if (speed_mbps < kMinEtaSpeedMbps) {
            MinecraftInstaller::g_download_eta_seconds.store(-1, std::memory_order_relaxed);
            return;
        }
        double speed_bps = speed_mbps * 1024.0 * 1024.0;
        double eta_d = static_cast<double>(remaining) / speed_bps;
        int eta = -1;
        if (eta_d > 0.0 && eta_d <= static_cast<double>(kMaxEtaSec))
            eta = static_cast<int>(std::ceil(eta_d));
        MinecraftInstaller::g_download_eta_seconds.store(eta, std::memory_order_relaxed);
    }

    // === ВОЗВРАЩЕНЫ ПРОПАВШИЕ ФУНКЦИИ ===
    bool is_version_less(const std::string& version, int target_major, int target_minor, int target_patch) {
        int major = 0, minor = 0, patch = 0;
        std::sscanf(version.c_str(), "%d.%d.%d", &major, &minor, &patch);
        if (major != target_major) return major < target_major;
        if (minor != target_minor) return minor < target_minor;
        return patch < target_patch;
    }

    bool version_complete(const fs::path& dir) {
        std::error_code ec;
        return fs::is_regular_file(dir / ".complete", ec);
    }

    void mark_version_complete(const fs::path& dir) {
        std::ofstream(dir / ".complete", std::ios::binary).put('\n');
    }
}
