#pragma once

#include "instance.h"
#include "instance_manager.h"
#include "mod_loader.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct GLFWwindow;

enum class UiLang {
    En = 0,
    Ru = 1,
};

struct L10n {
    std::string title;
    std::string language;
    std::string nickname;
    std::string version;
    std::string mod_loader;
    std::string perf_mods;
    std::string perf_mods_tip;
    std::string mods_need_fabric;
    std::string mods_need_fabric_tip;
    std::string my_mods;
    std::string my_mods_tip;
    std::string fabric_not_installed;
    std::string resource_packs;
    std::string rp_tip;
    std::string memory_alloc;
    std::string selected_mb_fmt;
    std::string play;
    std::string discord;
    std::string ready;
    std::string preparing;
    std::string installing_vanilla;
    std::string installing_fabric_for;
    std::string fabric_installed;
    std::string install_failed;
    std::string installing_perf_mods;
    std::string mods_failed;
    std::string launching;
    std::string game_launched;
    std::string launch_failed;
    std::string font_warning;
    std::string nick_sanitized;
    std::string versions_failed;
    std::string versions_failed_tip;
    std::string reload;
    std::string loading_versions;
    std::string dl_speed_fmt;
    std::string dl_eta_fmt;
    std::string dl_checking;
    std::string settings;
    std::string close;
};

class Launcher {
public:
    struct Config {
        std::string nickname = "Steve";
        std::string selected_version;
        ModLoader mod_loader = ModLoader::Vanilla;
        int memory_mb = 1024;
        std::string discord_url = "https://discord.gg";
    };

    Launcher();
    ~Launcher();

    Launcher(const Launcher&) = delete;
    Launcher& operator=(const Launcher&) = delete;

    void init();
    void render();
    bool should_close() const;

    UiLang ui_lang() const { return lang_.load(std::memory_order_acquire); }
    void set_status(const std::string& text, float new_progress);

    double download_speed_mbps() const;
    int download_eta_seconds() const;
    bool download_checking() const;

private:
    void setup_imgui();
    void draw_ui();

    bool load_settings();
    void save_settings() const;
    void reload_versions();

    void handle_play_button();
    void play_worker(Config cfg, bool install_mods, const L10n& L);

    const L10n& tr() const;

    GLFWwindow* window_ = nullptr;
    uint32_t clear_color_ = 0x181818u;

    Config config_;
    InstanceManager instance_manager_;

    std::atomic<UiLang> lang_{UiLang::En};
    char nickname_buf_[64] = "Steve";
    char instance_name_buf_[128] = "New Instance";
    int memory_index_ = 1;
    int invalid_nick_drops_ = 0;
    bool perf_mods_checked_ = false;
    ModLoader preferred_mod_loader_ = ModLoader::Fabric;

    std::vector<std::string> release_versions_;
    std::vector<std::string> versions_pending_;

    mutable std::mutex status_mutex_;
    std::string status_text;
    float progress = 0.0f;

    std::atomic<bool> is_working{false};
    std::atomic<bool> reload_requested_{false};
    std::atomic<bool> reload_ready_{false};
    std::atomic<bool> versions_reload_failed_{false};
    std::atomic<bool> hide_window_requested_{false};
    std::atomic<bool> show_window_requested_{false};
    std::atomic<bool> should_close_{false};

    std::thread reload_thread_;
    std::thread worker_;
};
