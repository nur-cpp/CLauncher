#include "MinecraftInstaller.h"
#include "Downloader.h"
#include "ModLoaders.h"
#include "ModLoaders_internal.h"
#include "safety.h"
#include "logger.h"
#include "paths.h"

#include <cctype>
#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

using namespace downloader;

namespace modloaders_detail {
    bool maven_relative_path(const std::string& name, std::string& out)
    {
        // Augmented Maven coordinate: <group>:<artifact>:<version>[:classifier][@ext].
        out.clear();
        std::string coord = name;
        const size_t at = coord.find('@');
        if (at != std::string::npos) {
            if (coord.find('@', at + 1) != std::string::npos) return false;
            if (!safety::safe_segment(coord.substr(at + 1))) return false;
            coord.resize(at);
        }

        std::vector<std::string> parts;
        size_t start = 0;
        for (;;) {
            const size_t end = coord.find(':', start);
            parts.push_back(coord.substr(start, end == std::string::npos ? end : end - start));
            if (end == std::string::npos) break;
            start = end + 1;
        }
        if (parts.size() < 3 || parts.size() > 4) return false;

        std::string group_path;
        start = 0;
        for (;;) {
            const size_t dot = parts[0].find('.', start);
            const std::string piece = parts[0].substr(
                start, dot == std::string::npos ? dot : dot - start);
            if (!safety::safe_segment(piece)) return false;
            if (!group_path.empty()) group_path += '/';
            group_path += piece;
            if (dot == std::string::npos) break;
            start = dot + 1;
        }
        if (!safety::safe_segment(parts[1]) || !safety::safe_segment(parts[2])) return false;
        const std::string classifier = (parts.size() == 4) ? parts[3] : "";
        if (!classifier.empty() && !safety::safe_segment(classifier)) return false;

        std::string rel = group_path + "/" + parts[1] + "/" + parts[2] + "/" +
                          parts[1] + "-" + parts[2] +
                          (classifier.empty() ? "" : "-" + classifier) + ".jar";
        fs::path checked_rel;
        if (!safety::safe_rel_path(rel, checked_rel)) return false;
        out = checked_rel.generic_string();
        return true;
    }

    std::string path_utf8(const fs::path& p)
    {
        const auto u8 = p.u8string();
        return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
    }

    std::string pick_error_line(const std::string& text)
    {
        std::string last, hit;
        std::istringstream in(text);
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            size_t a = line.find_first_not_of(" \t");
            if (a == std::string::npos) continue;
            line = line.substr(a);
            last = line;
            if (line.find("Exception") != std::string::npos ||
                line.find("Error") != std::string::npos ||
                line.find("error") != std::string::npos ||
                line.find("Failed") != std::string::npos ||
                line.find("failed") != std::string::npos ||
                line.find("No launcher") != std::string::npos)
                hit = line;
        }
        std::string chosen = !hit.empty() ? hit : last;
        for (char& c : chosen) {
            if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        }
        if (chosen.size() > 240) chosen = chosen.substr(0, 237) + "...";
        return chosen;
    }

    void log_output_lines(const char* prefix, const std::string& text)
    {
        std::istringstream in(text);
        std::vector<std::string> lines;
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.find_first_not_of(" \t") == std::string::npos) continue;
            lines.push_back(line);
        }
        size_t start = lines.size() > 40 ? lines.size() - 40 : 0;
        if (start > 0)
            LOG_INFO(prefix << " (" << (lines.size() - start)
                            << " last lines, earlier omitted)");
        for (size_t i = start; i < lines.size(); ++i)
            LOG_INFO(prefix << lines[i]);
    }

    bool is_safe_token(const std::string& s)
    {
        return safety::safe_segment(s);
    }


    std::string pick_latest_version(const std::vector<std::string>& versions)
    {
        auto key = [](const std::string& v) {
            std::vector<long> nums{ v.find('-') == std::string::npos ? 1L : 0L };
            for (size_t i = 0; i < v.size();) {
                if (!std::isdigit((unsigned char)v[i])) { ++i; continue; }
                long n = 0;
                for (; i < v.size() && std::isdigit((unsigned char)v[i]); ++i)
                    n = n * 10 + (v[i] - '0');
                nums.push_back(n);
            }
            return nums;
        };
        std::string best;
        std::vector<long> best_key;
        for (const auto& v : versions) {
            auto k = key(v);
            if (best.empty() || k > best_key) { best = v; best_key = std::move(k); }
        }
        return best;
    }

    std::string find_installed_version(const std::string& prefix, const std::string& suffix)
    {
        const fs::path versions_dir = launcher_paths::shared_versions_dir();
        std::error_code ec;
        if (!fs::exists(versions_dir, ec)) return "";
        for (const auto& entry : fs::directory_iterator(versions_dir, ec)) {
            if (ec || !entry.is_directory()) continue;
            const std::string id = entry.path().filename().string();
            if (id.rfind(prefix, 0) != 0) continue;
            if (id.size() < prefix.size() + suffix.size() ||
                id.compare(id.size() - suffix.size(), suffix.size(), suffix) != 0) continue;
            if (!version_complete(entry.path())) continue;
            if (!fs::is_regular_file(entry.path() / (id + ".json"))) continue;
            return id;
        }
        return "";
    }
}

std::string MinecraftInstaller::findFabricDir(const std::string& mc_version)
{
    fs::path versions_dir = launcher_paths::shared_versions_dir();
    std::error_code ec;
    if (!fs::exists(versions_dir)) return "";

    const std::string suffix = "-" + mc_version;
    std::string best;
    fs::file_time_type best_time{};

    for (const auto& entry : fs::directory_iterator(versions_dir)) {
        if (!entry.is_directory()) continue;
        if (!version_complete(entry.path())) continue;
        std::string name = entry.path().filename().string();
        if (name.find("fabric-loader-") != 0) continue;
        if (name.size() < suffix.size() ||
            name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) continue;
        auto t = entry.last_write_time(ec);
        if (ec) continue;
        if (best.empty() || t > best_time) { best = name; best_time = t; }
    }
    return best;
}

const std::unordered_map<std::string, std::string> FabricVersionMap::COMPATIBILITY = {

    {"1.19.4", "0.15.11"},
    {"1.20.1", "0.15.11"},
    {"1.20.4", "0.16.5"},
    {"1.20.6", "0.16.14"},
    {"1.21.1", "0.16.14"},
    {"26.1", "0.20.1"},
    {"26.2", "0.20.1"},
    {"26.3", "0.20.1"},
};

std::string FabricVersionMap::getLoaderForVersion(const std::string& mc_version)
{

    try {
        json arr = download_json(
            "https://meta.fabricmc.net/v2/versions/loader/" + mc_version + "?limit=1");
        if (arr.is_array() && !arr.empty() && arr[0].contains("loader"))
            return arr[0]["loader"]["version"].get<std::string>();
    } catch (...) {}


    auto it = COMPATIBILITY.find(mc_version);
    if (it != COMPATIBILITY.end()) return it->second;


    return getClosestVersion(mc_version);
}

std::string FabricVersionMap::getClosestVersion(const std::string& mc_version)
{
    if (mc_version.rfind("26.", 0) == 0) return "0.20.1";

    size_t p1 = mc_version.find('.');
    size_t p2 = (p1 == std::string::npos) ? std::string::npos : mc_version.find('.', p1 + 1);
    if (p1 != std::string::npos && p2 != std::string::npos) {
        std::string base = mc_version.substr(0, p2);
        for (const auto& [v, loader] : COMPATIBILITY) {
            if (v.rfind(base, 0) == 0) return loader;
        }
    }
    return "0.16.14";
}
