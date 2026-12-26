#include "MinecraftInstaller.h"
#include "Downloader.h"
#include "logger.h"
#include "safety.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <exception>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

namespace downloader {
    bool library_allowed(const json& lib) {
        if (!lib.contains("rules") || !lib["rules"].is_array()) return true;
        bool allowed = false;
        for (const auto& rule : lib["rules"]) {
            if (!rule.is_object() || !rule.contains("action") || !rule["action"].is_string()) continue;
            bool os_match = true;
            if (rule.contains("os") && rule["os"].contains("name")) {
                if (!rule["os"]["name"].is_string()) continue;
#if defined(_WIN32)
                os_match = (rule["os"]["name"].get<std::string>() == "windows");
#elif defined(__APPLE__)
                os_match = (rule["os"]["name"].get<std::string>() == "osx");
#else
                os_match = (rule["os"]["name"].get<std::string>() == "linux");
#endif
            }
            if (os_match) allowed = (rule["action"].get<std::string>() == "allow");
        }
        return allowed;
    }

    bool ensure_libraries(const fs::path& version_dir, const json& metadata, int pct_from, int pct_to) {
        if (!metadata.contains("libraries") || !metadata["libraries"].is_array()) { set_install_error("Metadata has no libraries section"); return false; }
        const fs::path libraries_dir = version_dir / "libraries";
        std::vector<DownloadItem> items;
        for (const auto& library : metadata["libraries"]) {
            if (!library.is_object() || !library_allowed(library)) continue;
            if (!library.contains("downloads") || !library["downloads"].is_object() ||
                !library["downloads"].contains("artifact")) continue;
            const auto& artifact = library["downloads"]["artifact"];
            if (!artifact.is_object()) { set_install_error("Malformed library artifact in metadata"); return false; }
            std::string url = artifact.value("url", std::string());
            if (url.empty()) continue;
            const std::string rel = artifact.value("path", std::string());
            const fs::path dest = safety::join_checked(libraries_dir, rel);
            if (dest.empty()) {
                set_install_error("Unsafe library path in metadata");
                return false;
            }
            DownloadItem it;
            it.url = url;
            it.dest = dest;
            it.sha1 = artifact.value("sha1", std::string());
            it.label = rel;
            it.size = json_file_size(artifact);
            items.push_back(std::move(it));
        }
        return parallel_download(std::move(items), "Libraries", 16, pct_from, pct_to);
    }

    bool ensure_assets(const fs::path& minecraft, const json& metadata, int pct_from, int pct_to) {
        if (!metadata.contains("assetIndex")) return true;
        const auto& ai = metadata["assetIndex"];
        if (!ai.is_object()) { set_install_error("Malformed assetIndex in metadata"); return false; }
        std::string asset_index_url = ai.value("url", std::string());
        std::string asset_index_id = ai.value("id", std::string());
        std::string index_sha = ai.value("sha1", std::string());
        fs::path assets = minecraft / "assets";
        if (!safety::safe_segment(asset_index_id)) {
            set_install_error("Unsafe asset index id");
            return false;
        }
        fs::path index_file = safety::join_checked(assets / "indexes", asset_index_id + ".json");
        if (index_file.empty()) {
            set_install_error("Unsafe asset index path");
            return false;
        }
        bool index_ok = fs::exists(index_file) && (index_sha.empty() || verify_sha1(index_file, index_sha));
        if (!index_ok) {
            LOG_INFO("Downloading asset index...");
            if (!download(asset_index_url, index_file)) return false;
            if (!index_sha.empty() && !verify_sha1(index_file, index_sha)) { set_install_error("SHA1 mismatch: asset index " + asset_index_id); return false; }
        }
        json asset_index;
        try {
            std::ifstream file(index_file);
            if (!file) { set_install_error("Failed to open asset index"); return false; }
            file >> asset_index;
        } catch (const std::exception& e) { set_install_error(std::string("Failed to parse asset index: ") + e.what()); return false; }
        if (!asset_index.contains("objects")) return true;
        if (!asset_index["objects"].is_object()) { set_install_error("Invalid asset index objects"); return false; }

        std::vector<DownloadItem> items;
        items.reserve(asset_index["objects"].size());
        for (const auto& [name, object] : asset_index["objects"].items()) {
            if (!object.is_object()) { set_install_error("Invalid asset index entry"); return false; }
            const std::string hash = object.value("hash", std::string());
            if (!safety::is_sha1_hex(hash)) {
                set_install_error("Invalid asset hash");
                return false;
            }
            std::string prefix = hash.substr(0, 2);
            DownloadItem it;
            it.url = "https://resources.download.minecraft.net/" + prefix + "/" + hash;
            it.dest = safety::join_checked(assets / "objects", prefix + "/" + hash);
            if (it.dest.empty()) {
                set_install_error("Unsafe asset object path");
                return false;
            }
            it.sha1 = hash;
            it.label = name;
            it.size = json_file_size(object);
            items.push_back(std::move(it));
        }
        return parallel_download(std::move(items), "Assets", 16, pct_from, pct_to);
    }
}

bool MinecraftInstaller::installPerformanceMods(const fs::path& game_dir, const std::string& mc_version) {
    if (!safety::safe_segment(mc_version)) {
        LOG_ERROR("Unsafe Minecraft version for performance mods");
        return false;
    }
    if (!MinecraftInstaller::supportsPerformanceMods(mc_version)) { LOG_INFO("Performance mods skipped: Sodium/Lithium/FerriteCore are not available for Minecraft " << mc_version); return true; }
    MinecraftInstaller::g_cancel_requested.store(false);
    downloader::reset_speed_state();
    try {
        fs::path mods_dir = game_dir / "mods";
        fs::create_directories(mods_dir);
        fs::path manifest_path = mods_dir / ".launcher-mods.json";
        json manifest = json::object();
        if (fs::exists(manifest_path)) { try { std::ifstream mf(manifest_path); mf >> manifest; } catch (...) { manifest = json::object(); } }
        if (!manifest.is_object()) manifest = json::object();
        const std::pair<std::string, std::string> mods[] = { {"Fabric API", "fabric-api"}, {"Sodium", "sodium"}, {"Lithium", "lithium"}, {"FerriteCore", "ferrite-core"}, };
        std::vector<downloader::DownloadItem> items;
        json new_manifest = json::object();
        for (const auto& [title, slug] : mods) {
            std::string api_url = "https://api.modrinth.com/v2/project/" + slug + "/version?game_versions=%5B%22" + mc_version + "%22%5D&loaders=%5B%22fabric%22%5D";
            json versions = downloader::download_json(api_url);
            if (!versions.is_array() || versions.empty()) { LOG_ERROR("Modrinth: no build of " << title << " for Minecraft " << mc_version); return false; }
            const json* latest = &versions[0];
            std::string latest_date = versions[0].value("date_published", std::string());
            for (const auto& ver : versions) { std::string date = ver.value("date_published", std::string()); if (date > latest_date) { latest = &ver; latest_date = std::move(date); } }
            const json& v = *latest;
            const json* file = nullptr;
            if (v.contains("files") && v["files"].is_array()) {
                for (const auto& f : v["files"]) { if (f.value("primary", false)) { file = &f; break; } }
                if (!file && !v["files"].empty()) file = &v["files"][0];
            }
            if (!file || !file->contains("url")) { LOG_ERROR("Modrinth: malformed response for " << title); return false; }
            downloader::DownloadItem it;
            it.url = (*file)["url"].get<std::string>();
            if (!file->contains("filename") || !(*file)["filename"].is_string()) {
                LOG_ERROR("Modrinth: missing filename for " << title);
                return false;
            }
            const std::string filename = (*file)["filename"].get<std::string>();
            if (!safety::safe_segment(filename) || !filename.ends_with(".jar")) {
                LOG_ERROR("Modrinth: unsafe filename for " << title);
                return false;
            }
            it.dest = safety::join_checked(mods_dir, filename);
            if (it.dest.empty() || !safety::is_inside(mods_dir, it.dest)) {
                LOG_ERROR("Modrinth: unsafe destination for " << title);
                return false;
            }
            if (file->contains("hashes") && (*file)["hashes"].contains("sha1")) it.sha1 = (*file)["hashes"]["sha1"].get<std::string>();
            it.label = title + " " + v.value("version_number", std::string());
            std::string old_file = manifest.value(slug, std::string());
            if (!old_file.empty() && safety::safe_segment(old_file) && old_file.ends_with(".jar") &&
                old_file != filename) {
                const fs::path old_path = safety::join_checked(mods_dir, old_file);
                if (!old_path.empty() && safety::is_inside(mods_dir, old_path)) {
                    std::error_code ec;
                    fs::remove(old_path, ec);
                }
            }
            new_manifest[slug] = filename;
            items.push_back(std::move(it));
        }
        if (!downloader::parallel_download(std::move(items), "Mods", 16, 45, 95)) return false;
        std::ofstream mf(manifest_path); mf << new_manifest.dump(2);
        LOG_INFO("Performance mods installed: Fabric API, Sodium, Lithium, FerriteCore");
        return true;
    } catch (const std::exception& e) { LOG_ERROR("Mods install error: " << e.what()); return false; }
}
