#include "instance.h"
#include "logger.h"
#include "safety.h"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <nlohmann/json.hpp>

using json = nlohmann::json;

static const char* modloader_to_str(ModLoader m) {
    switch (m) {
        case ModLoader::Fabric: return "fabric";
        case ModLoader::Forge: return "forge";
        case ModLoader::NeoForge: return "neoforge";
        case ModLoader::Quilt: return "quilt";
        case ModLoader::Vanilla: default: return "vanilla";
    }
}
static ModLoader modloader_from_str(const std::string& s) {
    if (s == "fabric") return ModLoader::Fabric;
    if (s == "forge") return ModLoader::Forge;
    if (s == "neoforge") return ModLoader::NeoForge;
    if (s == "quilt") return ModLoader::Quilt;
    return ModLoader::Vanilla;
}

bool Instance::load(const std::filesystem::path& path) {
    std::ifstream in(path);
    if (!in) { LOG_ERROR("instance: cannot open " + path.string()); return false; }
    json j;
    try { in >> j; } catch (const std::exception& e) {
        LOG_ERROR(std::string("instance: bad json: ") + e.what());
        return false;
    }
    if (!j.is_object()) {
        LOG_ERROR("instance: instance.json root must be an object");
        return false;
    }
    const auto root = path.parent_path();
    const std::string folder_name = root.filename().string();

    std::string mc_version_val, version_id_val, java_path_val, nickname_val;
    ModLoader loader_val;
    int memory_val = 2048;
    try {
        mc_version_val = j.value("mc_version", std::string());
        version_id_val = j.value("version_id", mc_version_val);
        loader_val = modloader_from_str(j.value("mod_loader", std::string("vanilla")));
        if (j.contains("memory_mb")) {
            const auto& m = j["memory_mb"];
            if (!m.is_number_integer()) throw std::runtime_error("memory_mb must be an integer");
            if (m.is_number_unsigned()) {
                memory_val = static_cast<int>(std::clamp<uint64_t>(m.get<uint64_t>(), 512, 4096));
            } else {
                memory_val = static_cast<int>(std::clamp<int64_t>(m.get<int64_t>(), 512, 4096));
            }
        }
        java_path_val = j.value("java_path", std::string());
        nickname_val = j.value("nickname", std::string());
    } catch (const std::exception& e) {
        LOG_ERROR(std::string("instance: field error: ") + e.what());
        return false;
    }
    if (version_id_val.empty()) version_id_val = mc_version_val;
    if (!safety::safe_segment(mc_version_val) || !safety::safe_segment(version_id_val)) {
        LOG_ERROR("instance: unsafe version id in instance.json");
        return false;
    }

    root_path  = root;
    name       = folder_name;
    mc_version = std::move(mc_version_val);
    version_id = std::move(version_id_val);
    mod_loader = loader_val;
    memory_mb  = memory_val;
    java_path  = std::move(java_path_val);
    nickname   = std::move(nickname_val);
    return true;
}

bool Instance::save() const {
    json j = {
        {"name",       name},
        {"mc_version", mc_version},
        {"version_id", version_id},
        {"mod_loader", modloader_to_str(mod_loader)},
        {"memory_mb",  memory_mb},
        {"java_path",  java_path},
        {"nickname",   nickname},
    };
    std::ofstream out(instance_json());
    if (!out) { LOG_ERROR("instance: cannot write " + instance_json().string()); return false; }
    out << j.dump(2) << '\n';
    return out.good();
}

bool Instance::ensure_layout() const {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(mods_dir(), ec);
    fs::create_directories(saves_dir(), ec);
    fs::create_directories(resource_packs_dir(), ec);
    fs::create_directories(config_dir(), ec);
    if (ec) { LOG_ERROR("instance: mkdir failed: " + ec.message()); return false; }
    return true;
}
