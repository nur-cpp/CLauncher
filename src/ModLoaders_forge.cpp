#include "MinecraftInstaller.h"
#include "Downloader.h"
#include "ModLoaders.h"
#include "ModLoaders_internal.h"
#include "safety.h"
#include "logger.h"
#include "paths.h"
#include "JavaManager.h"
#include "ProcessRunner.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace downloader;
using namespace modloaders_detail;

namespace {
    bool is_neoforge_profile(const fs::path& profile_json)
    {
        std::ifstream in(profile_json);
        std::ostringstream ss;
        ss << in.rdbuf();
        return ss.str().find("net.neoforged") != std::string::npos;
    }
}

std::string MinecraftInstaller::installForge(const std::string& mc_version)
{
    g_cancel_requested.store(false);
    reset_speed_state();
    g_last_error.clear();

    try {
        if (!safety::safe_segment(mc_version)) {
            set_install_error("Invalid Minecraft version for Forge");
            return "";
        }

        const fs::path versions_dir = launcher_paths::shared_versions_dir();
        const std::string id_prefix = mc_version + "-forge-";

        // 1. Проверка кеша
        std::error_code ec;
        if (fs::exists(versions_dir, ec)) {
            for (const auto& entry : fs::directory_iterator(versions_dir, ec)) {
                if (ec || !entry.is_directory()) continue;
                const std::string id = entry.path().filename().string();
                if (id.rfind(id_prefix, 0) != 0) continue;
                if (!version_complete(entry.path())) continue;

                fs::path prof = entry.path() / (id + ".json");
                if (!fs::is_regular_file(prof)) continue;

                // Не отдаем NeoForge, который маскируется под Forge на 1.20.1
                if (is_neoforge_profile(prof)) continue;

                return id;
            }
        }

        // 2. Ставим ваниллу
        if (!install(mc_version)) {
            if (g_last_error.empty())
                set_install_error("Failed to install Vanilla " + mc_version);
            return "";
        }

        // 3. Ветвление: Legacy или Modern
        if (is_version_less(mc_version, 1, 13, 0)) {
            // =========================================================
            // ВЕТКА LEGACY (< 1.13) - Метаданные Prism
            // =========================================================
            const json prism_index = download_json(
                "https://meta.prismlauncher.org/v1/net.minecraftforge/index.json");

            std::string forge_version;
            std::string raw_prism_version;

            if (prism_index.contains("versions") && prism_index["versions"].is_array()) {
                for (const auto& v : prism_index["versions"]) {
                    if (!v.contains("requires") || !v["requires"].is_array()) continue;
                    if (!v.contains("version") || !v["version"].is_string()) continue;

                    bool match = false;
                    for (const auto& req : v["requires"]) {
                        if (!req.is_object()) continue;
                        std::string uid = req.value("uid", "");
                        std::string equals_val = req.value("equals", "");
                        if (uid == "net.minecraft" && equals_val == mc_version) {
                            match = true;
                            break;
                        }
                    }

                    if (match) {
                        raw_prism_version = v["version"].get<std::string>();
                        size_t dash_pos = raw_prism_version.find('-');
                        if (dash_pos != std::string::npos)
                            forge_version = raw_prism_version.substr(dash_pos + 1);
                        else
                            forge_version = raw_prism_version;
                        break;
                    }
                }
            }

            if (forge_version.empty()) {
                set_install_error("No Legacy Forge build found for Minecraft " + mc_version);
                return "";
            }
            if (!safety::safe_segment(raw_prism_version) || !safety::safe_segment(forge_version)) {
                set_install_error("Unsafe Forge version in Prism metadata");
                return "";
            }

            const std::string expected_id = id_prefix + forge_version;
            const fs::path installed_dir = safety::join_checked(versions_dir, expected_id);
            if (installed_dir.empty()) {
                set_install_error("Unsafe Forge version directory");
                return "";
            }
            std::error_code mk_ec;
            fs::create_directories(installed_dir, mk_ec);

            json forge_metadata = download_json(
                "https://meta.prismlauncher.org/v1/net.minecraftforge/" + raw_prism_version + ".json");

            // --- ПАТЧ БИБЛИОТЕК ДЛЯ 1.7.10 / 1.12.2 ---
            auto force_universal_suffix = [](std::string& s) {
                if (s.size() < 4) return;
                if (s.compare(s.size() - 4, 4, ".jar") != 0) return;
                if (s.find("-universal.jar") != std::string::npos) return;
                s = s.substr(0, s.size() - 4) + "-universal.jar";
            };

            for (auto& lib : forge_metadata["libraries"]) {
                if (!lib.contains("name") || !lib["name"].is_string()) continue;
                std::string name = lib["name"].get<std::string>();

                if (name.find("net.minecraftforge:forge:") != std::string::npos
                    && name.find(":universal") == std::string::npos) {
                    name += ":universal";
                    lib["name"] = name;
                }

                const bool is_forge_universal =
                    name.find("net.minecraftforge:forge:") != std::string::npos
                    && name.find(":universal") != std::string::npos;

                const bool has_artifact =
                    lib.contains("downloads") && lib["downloads"].is_object()
                    && lib["downloads"].contains("artifact")
                    && lib["downloads"]["artifact"].is_object();

                if (is_forge_universal && has_artifact) {
                    auto& art = lib["downloads"]["artifact"];
                    std::string art_path = art.value("path", "");
                    std::string art_url  = art.value("url", "");
                    fs::path art_rel;
                    if (!safety::safe_rel_path(art_path, art_rel)) {
                        set_install_error("Unsafe Forge artifact path in metadata");
                        return "";
                    }

                    std::string prism_version;
                    size_t forge_pos = art_path.find("/forge/");
                    if (forge_pos != std::string::npos) {
                        size_t ver_start = forge_pos + 7;
                        size_t ver_end = art_path.find('/', ver_start);
                        if (ver_end != std::string::npos)
                            prism_version = art_path.substr(ver_start, ver_end - ver_start);
                    }
                    if (!prism_version.empty())
                        lib["name"] = "net.minecraftforge:forge:" + prism_version + ":universal";

                    force_universal_suffix(art_path);

                    if (art_url.empty()
                        || art_url.rfind("https://minecraft.net", 0) == 0
                        || art_url.rfind("http://minecraft.net", 0) == 0) {
                        art_url = "https://maven.minecraftforge.net/" + art_path;
                    } else {
                        force_universal_suffix(art_url);
                    }

                    art["path"] = art_path;
                    art["url"]  = art_url;
                    art["sha1"] = "";
                    continue;
                }

                if (has_artifact) continue;

                std::string maven_path;
                if (!maven_relative_path(name, maven_path)) {
                    set_install_error("Invalid Maven coordinate in Forge metadata");
                    return "";
                }

                std::string base = lib.value("url", std::string());
                if (base.empty()
                    || base.rfind("https://minecraft.net", 0) == 0
                    || base.rfind("http://minecraft.net", 0) == 0) {
                    static const char* mojang[] = {
                        "net.minecraft:launchwrapper:", "lzma:lzma:", "org.ow2.asm:",
                        "com.google.guava:", "org.apache.commons:"
                    };
                    bool is_mojang = false;
                    for (auto p : mojang)
                        if (name.rfind(p, 0) == 0) { is_mojang = true; break; }
                    base = is_mojang ? "https://libraries.minecraft.net/" : "https://maven.minecraftforge.net/";
                }
                if (base.back() != '/') base += '/';

                if (!lib.contains("downloads") || !lib["downloads"].is_object())
                    lib["downloads"] = json::object();
                if (!lib["downloads"].contains("artifact") || !lib["downloads"]["artifact"].is_object())
                    lib["downloads"]["artifact"] = json::object();

                lib["downloads"]["artifact"]["path"] = maven_path;
                lib["downloads"]["artifact"]["url"]  = base + maven_path;
                lib["downloads"]["artifact"].erase("sha1");
            }

            if (!forge_metadata.contains("mainClass")) {
                forge_metadata["mainClass"] = "net.minecraft.launchwrapper.Launch";
            }

            const fs::path profile_json = installed_dir / (expected_id + ".json");
            {
                std::ofstream out(profile_json);
                if (!out) {
                    set_install_error("Failed to write Forge profile JSON: " + profile_json.string());
                    return "";
                }
                out << forge_metadata.dump(2);
            }

            report_progress(30, "Installing Forge...");
            LOG_INFO("Installing Legacy Forge " << forge_version << " for Minecraft " << mc_version);

            if (!ensure_libraries(installed_dir, forge_metadata, 30, 45)) {
                if (g_last_error.empty()) set_install_error("Failed to download Forge libraries");
                std::error_code cleanup_ec;
                fs::remove(profile_json, cleanup_ec);
                return "";
            }

            mark_version_complete(installed_dir);
            report_progress(45, "Forge installed");
            LOG_INFO("Forge installed: " << expected_id);
            return expected_id;

        } else {
            // =========================================================
            // ВЕТКА MODERN (>= 1.13) - Официальный инсталлятор
            // =========================================================
            const json promotions = download_json(
                "https://files.minecraftforge.net/net/minecraftforge/forge/promotions_slim.json");
            const json promo_map = promotions.value("promos", json::object());

            std::string forge_ver = promo_map.value(mc_version + "-recommended", std::string());
            if (forge_ver.empty())
                forge_ver = promo_map.value(mc_version + "-latest", std::string());

            if (forge_ver.empty()) {
                set_install_error("No Modern Forge build found for Minecraft " + mc_version);
                return "";
            }
            if (!safety::safe_segment(forge_ver)) {
                set_install_error("Unsafe Forge version in promotions metadata");
                return "";
            }

            // Защита от дублирования версии в URL (например, 1.20.1-1.20.1-47.1.0)
            std::string full_ver = forge_ver;
            if (full_ver.rfind(mc_version + "-", 0) != 0) {
                full_ver = mc_version + "-" + forge_ver;
            }

            const std::string expected_id = id_prefix + forge_ver;
            const fs::path installed_dir = safety::join_checked(versions_dir, expected_id);
            if (installed_dir.empty()) {
                set_install_error("Unsafe Forge version directory");
                return "";
            }
            fs::create_directories(installed_dir, ec);

            const std::string installer_name = "forge-" + full_ver + "-installer.jar";
            const fs::path installer_path =
                safety::join_checked(launcher_paths::cache_dir(), installer_name);
            if (installer_path.empty()) {
                set_install_error("Unsafe Forge installer path");
                return "";
            }

            if (!fs::exists(installer_path)) {
                LOG_INFO("Downloading Modern Forge Installer...");
                std::string url = "https://maven.minecraftforge.net/net/minecraftforge/forge/" + 
                                  full_ver + "/" + installer_name;

                LOG_INFO("Forge installer URL: " << url);
                if (!download(url, installer_path)) {
                    set_install_error("Failed to download Forge Installer");
                    return "";
                }
            }

            const fs::path minecraft_dir = launcher_paths::shared_dir();
            const fs::path profiles_json = minecraft_dir / "launcher_profiles.json";
            if (!fs::exists(profiles_json)) {
                std::ofstream out(profiles_json);
                out << "{\"profiles\":{}}";
            }

            std::string java_cmd = "java";
            try {
                JavaManager jm;
                fs::path jp = jm.ensureJava(jm.requiredMajor(mc_version));
                if (!jp.empty()) java_cmd = path_utf8(jp);
            } catch (...) {}

            report_progress(30, "Installing Forge...");
            LOG_INFO("Installing Modern Forge " << forge_ver << " for Minecraft " << mc_version);

            const fs::path log_path = launcher_paths::cache_dir() / "forge-installer-modern.log";
            
            // ИСПРАВЛЕНО: используем process::run вместо std::system
            ProcessResult pr = process::run(
                fs::path(java_cmd),
                {"-jar", installer_path.string(), "--installClient", minecraft_dir.string()},
                log_path,
                600); // таймаут 10 минут

            if (!pr.error.empty()) {
                std::ifstream in(log_path);
                std::ostringstream ss; ss << in.rdbuf();
                log_output_lines("Forge installer: ", ss.str());
                set_install_error("Forge install error: " + pr.error);
                return "";
            }

            if (pr.exit_code != 0 || pr.timed_out) {
                std::ifstream in(log_path);
                std::ostringstream ss; ss << in.rdbuf();
                log_output_lines("Forge installer: ", ss.str());
                if (pr.timed_out)
                    set_install_error("Forge installation timed out");
                else
                    set_install_error("Forge installation failed (exit code " + std::to_string(pr.exit_code) + ")");
                return "";
            }

            if (!fs::is_regular_file(installed_dir / (expected_id + ".json"))) {
                set_install_error("Forge version not found after install: " + expected_id);
                return "";
            }

            mark_version_complete(installed_dir);
            report_progress(45, "Forge installed");
            LOG_INFO("Forge installed: " << expected_id);
            return expected_id;
        }
    } catch (const std::exception& e) {
        set_install_error(std::string("Forge install error: ") + e.what());
        return "";
    }
}

std::string MinecraftInstaller::installNeoForge(const std::string& mc_version)
{
    g_cancel_requested.store(false);
    reset_speed_state();
    g_last_error.clear();

    try {
        if (!is_safe_token(mc_version)) {
            set_install_error("Invalid Minecraft version for NeoForge");
            return "";
        }

        const bool legacy = (mc_version == "1.20.1");
        const std::string artifact = legacy ? "forge" : "neoforge";
        std::string version_prefix;
        if (legacy) {
            version_prefix = "1.20.1-47.1.";
        } else {
            version_prefix = mc_version.rfind("1.", 0) == 0 ? mc_version.substr(2) : mc_version;
            if (std::count(mc_version.begin(), mc_version.end(), '.') < 2)
                version_prefix += ".0";
            version_prefix += ".";
        }
        const std::string id_prefix =
            legacy ? "1.20.1-forge-47.1." : "neoforge-" + version_prefix;

        std::string existing = find_installed_version(id_prefix, "");
        if (!existing.empty()) return existing;

        const std::string maven = "https://maven.neoforged.net/";
        const json listing = download_json(
            maven + "api/maven/versions/releases/net/neoforged/" + artifact);

        std::vector<std::string> candidates;
        if (listing.contains("versions") && listing["versions"].is_array()) {
            for (const auto& v : listing["versions"]) {
                if (!v.is_string()) continue;
                std::string s = v.get<std::string>();
                if (s.rfind(version_prefix, 0) == 0 && is_safe_token(s))
                    candidates.push_back(std::move(s));
            }
        }
        const std::string neoforge_version = pick_latest_version(candidates);
        if (neoforge_version.empty()) {
            set_install_error("No NeoForge build found for Minecraft " + mc_version);
            return "";
        }
        const std::string expected_id =
            legacy ? "1.20.1-forge-" + neoforge_version.substr(std::string("1.20.1-").size())
                   : "neoforge-" + neoforge_version;
        LOG_INFO("Using NeoForge " << neoforge_version);

        if (!install(mc_version)) {
            if (g_last_error.empty())
                set_install_error("Failed to install Vanilla " + mc_version);
            return "";
        }

        if (!safety::safe_segment(expected_id)) {
            set_install_error("Unsafe NeoForge version id");
            return "";
        }
        const std::string installer_name =
            artifact + "-" + neoforge_version + "-installer.jar";
        const fs::path installer_path =
            safety::join_checked(launcher_paths::cache_dir(), installer_name);
        if (installer_path.empty()) {
            set_install_error("Unsafe NeoForge installer path");
            return "";
        }
        if (!fs::exists(installer_path)) {
            LOG_INFO("Downloading NeoForge Installer...");
            fs::create_directories(installer_path.parent_path());
            const std::string url = maven + "releases/net/neoforged/" + artifact + "/" +
                                    neoforge_version + "/" + installer_name;
            if (!download(url, installer_path)) {
                if (g_last_error.empty())
                    set_install_error("Failed to download NeoForge Installer");
                return "";
            }
        }

        const fs::path minecraft_dir = launcher_paths::shared_dir();
        const fs::path profiles_json = minecraft_dir / "launcher_profiles.json";
        if (!fs::exists(profiles_json)) {
            std::ofstream out(profiles_json);
            out << "{\"profiles\":{}}";
        }

        std::string java_cmd = "java";
        try {
            JavaManager jm;
            fs::path jp = jm.ensureJava(jm.requiredMajor(mc_version));
            if (!jp.empty()) java_cmd = path_utf8(jp);
        } catch (...) {}

        report_progress(35, "Installing NeoForge...");
        LOG_INFO("Installing NeoForge " << neoforge_version << " for Minecraft " << mc_version);
        const fs::path neoforge_log = launcher_paths::cache_dir() / "neoforge-installer.log";
        
        // ИСПРАВЛЕНО: используем process::run вместо std::system
        ProcessResult pr = process::run(
            fs::path(java_cmd),
            {"-jar", installer_path.string(), "--installClient", minecraft_dir.string()},
            neoforge_log,
            600); // таймаут 10 минут

        std::string neoforge_out;
        {
            std::ifstream in(neoforge_log);
            std::ostringstream ss;
            ss << in.rdbuf();
            neoforge_out = ss.str();
        }

        if (!pr.error.empty()) {
            log_output_lines("NeoForge installer: ", neoforge_out);
            set_install_error("NeoForge install error: " + pr.error);
            return "";
        }

        if (pr.exit_code != 0 || pr.timed_out) {
            log_output_lines("NeoForge installer: ", neoforge_out);
            std::string line = pick_error_line(neoforge_out);
            if (line.empty()) {
                if (pr.timed_out)
                    line = "NeoForge installation timed out";
                else
                    line = "NeoForge installation failed (exit code " + std::to_string(pr.exit_code) + ")";
            }
            set_install_error(line);
            return "";
        }

        const fs::path installed_dir = safety::join_checked(launcher_paths::shared_versions_dir(), expected_id);
        if (installed_dir.empty()) {
            set_install_error("Unsafe NeoForge version directory");
            return "";
        }
        if (!fs::is_regular_file(installed_dir / (expected_id + ".json"))) {
            log_output_lines("NeoForge installer: ", neoforge_out);
            set_install_error("NeoForge version not found after install: " + expected_id);
            return "";
        }

        mark_version_complete(installed_dir);
        report_progress(45, "NeoForge installed");
        LOG_INFO("NeoForge installed: " << expected_id);
        return expected_id;
    } catch (const std::exception& e) {
        set_install_error(std::string("NeoForge install error: ") + e.what());
        return "";
    }
}
