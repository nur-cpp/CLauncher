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

#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace downloader;
using namespace modloaders_detail;

std::string MinecraftInstaller::installFabric(const std::string& version)
{
    g_cancel_requested.store(false);
    if (!safety::safe_segment(version)) {
        set_install_error("Invalid Minecraft version for Fabric");
        return "";
    }
    fs::path fabric_temp_dir;
    try {
        fs::path minecraft_dir = launcher_paths::shared_dir();
        std::string existing_fabric_dir = findFabricDir(version);
        if (!existing_fabric_dir.empty()) return existing_fabric_dir;

        if (!install(version)) {
            if (g_last_error.empty())
                set_install_error("Failed to install Vanilla " + version);
            return "";
        }


        fs::path installer_path = launcher_paths::cache_dir() / "fabric-installer.jar";
        fs::path launcher_dir = launcher_paths::cache_dir();
        if (!fs::exists(installer_path)) {
            LOG_INFO("Downloading Fabric Installer...");
            fs::create_directories(launcher_dir);
            std::string url = "https://maven.fabricmc.net/net/fabricmc/fabric-installer/1.0.1/fabric-installer-1.0.1.jar";
            if (!download(url, installer_path)) {
                if (g_last_error.empty())
                    set_install_error("Failed to download Fabric Installer");
                return "";
            }
        }


        std::string loader_version = FabricVersionMap::getLoaderForVersion(version);
        if (!safety::safe_segment(loader_version)) {
            set_install_error("Invalid version/loader string");
            return "";
        }
        LOG_INFO("Using Fabric loader " << loader_version);


        std::string java_cmd = "java";
        try {
            JavaManager jm;
            fs::path jp = jm.ensureJava(jm.requiredMajor(version));
            if (!jp.empty()) {
                java_cmd = path_utf8(jp); 
            }
        } catch (...) {}

        fabric_temp_dir = minecraft_dir / ".fabric-staging";
        std::error_code staging_ec;
        fs::remove_all(fabric_temp_dir, staging_ec);
        if (staging_ec)
            throw std::runtime_error("Failed to clear Fabric staging directory: " + staging_ec.message());
        fs::create_directories(fabric_temp_dir, staging_ec);
        if (staging_ec)
            throw std::runtime_error("Failed to create Fabric staging directory: " + staging_ec.message());

        report_progress(35, "Installing Fabric...");
        LOG_INFO("Installing Fabric...");
        fs::path fabric_log = launcher_paths::cache_dir() / "fabric-installer.log";
        fs::create_directories(fabric_log.parent_path());

        ProcessResult pr = process::run(
            fs::path(java_cmd),
            {"-jar", installer_path.string(),
             "client", "-dir", fabric_temp_dir.string(),
             "-mcversion", version,
             "-loader", loader_version,
             "-noprofile"},
            fabric_log,
            300); // таймаут 5 минут

        std::string fabric_out;
        {
            std::ifstream in(fabric_log);
            std::ostringstream ss;
            ss << in.rdbuf();
            fabric_out = ss.str();
        }

        if (!pr.error.empty()) {
            log_output_lines("Fabric installer: ", fabric_out);
            set_install_error("Fabric install error: " + pr.error);
            std::error_code cleanup_ec;
            fs::remove_all(fabric_temp_dir, cleanup_ec);
            return "";
        }

        if (pr.exit_code != 0 || pr.timed_out) {
            log_output_lines("Fabric installer: ", fabric_out);
            std::string line = pick_error_line(fabric_out);
            if (line.empty()) {
                if (pr.timed_out)
                    line = "Fabric installation timed out";
                else
                    line = "Fabric installation failed (exit code " + std::to_string(pr.exit_code) + ")";
            }
            set_install_error(line);
            std::error_code cleanup_ec;
            fs::remove_all(fabric_temp_dir, cleanup_ec);
            return "";
        }

        fs::path staged_versions_dir = fabric_temp_dir / "versions";
        std::string found_folder = "fabric-loader-" + loader_version + "-" + version;
        fs::path fabric_dir = staged_versions_dir / found_folder;
        if (!fs::is_directory(fabric_dir)) {
            set_install_error("Fabric directory not found");
            std::error_code cleanup_ec;
            fs::remove_all(fabric_temp_dir, cleanup_ec);
            return "";
        }




        fs::path target_jar = fabric_dir / (found_folder + ".jar");
        if (fs::exists(target_jar)) {
            LOG_WARN("found phantom " << target_jar
                     << " (this file must NOT exist — it caused"
                     << " IllegalStateException: trying to load FabricLoaderImpl...)."
                     << " Removing.");
            std::error_code ec;
            fs::remove(target_jar, ec);
        }


        fs::path profile_json = fabric_dir / (found_folder + ".json");
        if (!fs::exists(profile_json)) {
            set_install_error("Fabric profile JSON not found: " + profile_json.string());
            std::error_code cleanup_ec;
            fs::remove_all(fabric_temp_dir, cleanup_ec);
            return "";
        }



        try {
            json fabric_profile;
            std::ifstream pf(profile_json);
            pf >> fabric_profile;
            if (fabric_profile.contains("libraries")) {
                for (const auto& lib : fabric_profile["libraries"]) {
                    if (!lib.contains("name")) continue;
                    std::string rel;
                    if (!maven_relative_path(lib["name"].get<std::string>(), rel)) continue;
                    fs::path dest = safety::join_checked(minecraft_dir / "libraries", rel);
                    if (dest.empty()) continue;
                    if (fs::exists(dest)) continue;
                    if (fs::exists(fabric_dir / "libraries" / rel)) continue;
                    if (fs::exists(minecraft_dir / "versions" / version / "libraries" / rel)) continue;
                    std::string base = lib.value("url", "https://maven.fabricmc.net/");
                    if (!base.empty() && base.back() != '/') base += '/';
                    LOG_INFO("Downloading Fabric library: " << rel);
                    if (!download(base + rel, dest)) {
                        if (g_last_error.empty())
                            set_install_error("Failed to download Fabric library: " + rel);
                        std::error_code cleanup_ec;
                        fs::remove_all(fabric_temp_dir, cleanup_ec);
                        return "";
                    }
                }
            }
        } catch (const std::exception& e) {
            set_install_error(std::string("Fabric profile verification failed: ") + e.what());
            std::error_code cleanup_ec;
            fs::remove_all(fabric_temp_dir, cleanup_ec);
            return "";
        }

        fs::path installed_fabric_dir = safety::join_checked(minecraft_dir / "versions", found_folder);
        if (installed_fabric_dir.empty()) {
            set_install_error("Unsafe Fabric version directory");
            std::error_code cleanup_ec;
            fs::remove_all(fabric_temp_dir, cleanup_ec);
            return "";
        }
        std::error_code pre_ec;
        fs::remove_all(installed_fabric_dir, pre_ec);
        std::error_code replace_ec;
        fs::rename(fabric_dir, installed_fabric_dir, replace_ec);
        if (replace_ec)
            throw std::runtime_error("Failed to install Fabric version: " + replace_ec.message());
        std::error_code cleanup_ec;
        fs::remove_all(fabric_temp_dir, cleanup_ec);

        mark_version_complete(installed_fabric_dir);
        report_progress(40, "Fabric installed");
        LOG_INFO("Fabric installed: " << found_folder);
        return found_folder;
    } catch (const std::exception& e) {
        if (!fabric_temp_dir.empty()) {
            std::error_code cleanup_ec;
            fs::remove_all(fabric_temp_dir, cleanup_ec);
        }
        set_install_error(std::string("Fabric install error: ") + e.what());
        return "";
    }
}

std::string MinecraftInstaller::installQuilt(const std::string& mc_version)
{
    g_cancel_requested.store(false);
    reset_speed_state();
    g_last_error.clear();

    try {
        if (!is_safe_token(mc_version)) {
            set_install_error("Invalid Minecraft version for Quilt");
            return "";
        }

        std::string existing = find_installed_version("quilt-loader-", "-" + mc_version);
        if (!existing.empty()) return existing;

        const std::string meta_url =
            "https://meta.quiltmc.org/v3/versions/loader/" + mc_version;

        std::vector<std::string> loaders;
        const json loader_list = download_json(meta_url);
        if (loader_list.is_array()) {
            for (const auto& entry : loader_list) {
                if (!entry.is_object() || !entry.contains("loader")) continue;
                std::string v = entry["loader"].value("version", "");
                if (is_safe_token(v)) loaders.push_back(std::move(v));
            }
        }
        const std::string loader_version = pick_latest_version(loaders);
        if (loader_version.empty()) {
            set_install_error("No Quilt loader found for Minecraft " + mc_version);
            return "";
        }
        LOG_INFO("Using Quilt loader " << loader_version);

        if (!install(mc_version)) {
            if (g_last_error.empty())
                set_install_error("Failed to install Vanilla " + mc_version);
            return "";
        }

        json profile = download_json(meta_url + "/" + loader_version + "/profile/json");
        if (!profile.is_object() || !profile.contains("libraries") ||
            !profile["libraries"].is_array()) {
            set_install_error("Invalid Quilt profile for " + mc_version);
            return "";
        }

        const std::string expected_id =
            profile.value("id", "quilt-loader-" + loader_version + "-" + mc_version);
        if (!is_safe_token(expected_id) || expected_id.rfind("quilt-loader-", 0) != 0) {
            set_install_error("Unexpected Quilt profile id: " + expected_id);
            return "";
        }

        for (auto& lib : profile["libraries"]) {
            if (!lib.is_object() || !lib.contains("name") || !lib["name"].is_string()) continue;
            if (lib.contains("downloads") && lib["downloads"].contains("artifact")) continue;
            std::string rel;
            if (!maven_relative_path(lib["name"].get<std::string>(), rel)) continue;
            std::string base = lib.value("url", "https://maven.quiltmc.org/repository/release/");
            if (!base.empty() && base.back() != '/') base += '/';
            lib["downloads"]["artifact"]["path"] = rel;
            lib["downloads"]["artifact"]["url"]  = base + rel;
        }

        const fs::path installed_dir = safety::join_checked(launcher_paths::shared_versions_dir(), expected_id);
        if (installed_dir.empty()) {
            set_install_error("Unsafe Quilt version directory");
            return "";
        }
        fs::create_directories(installed_dir);

        const fs::path profile_json = installed_dir / (expected_id + ".json");
        {
            std::ofstream out(profile_json);
            if (!out) {
                set_install_error("Failed to write Quilt profile JSON: " + profile_json.string());
                return "";
            }
            out << profile.dump(2);
        }

        report_progress(30, "Installing Quilt...");
        LOG_INFO("Installing Quilt " << loader_version << " for Minecraft " << mc_version);

        if (!ensure_libraries(installed_dir, profile, 30, 45)) {
            if (g_last_error.empty())
                set_install_error("Failed to download Quilt libraries");
            std::error_code cleanup_ec;
            fs::remove(profile_json, cleanup_ec);
            return "";
        }

        mark_version_complete(installed_dir);
        report_progress(45, "Quilt installed");
        LOG_INFO("Quilt installed: " << expected_id);
        return expected_id;
    } catch (const std::exception& e) {
        set_install_error(std::string("Quilt install error: ") + e.what());
        return "";
    }
}
