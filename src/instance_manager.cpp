#include "instance_manager.h"
#include "logger.h"
#include "safety.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>

namespace fs = std::filesystem;

bool InstanceManager::load_all(const fs::path& base_dir) {
    base_dir_ = base_dir;
    instances_.clear();
    selected_ = nullptr;

    std::error_code ec;
    if (!fs::exists(base_dir_, ec)) {
        fs::create_directories(base_dir_, ec);
        return true;
    }
    for (const auto& entry : fs::directory_iterator(base_dir_, ec)) {
        std::error_code entry_ec;
        if (!entry.is_directory(entry_ec) || entry.is_symlink(entry_ec) || entry_ec) continue;
        if (!safety::is_inside(base_dir_, entry.path())) continue;
        auto jpath = entry.path() / "instance.json";
        if (!fs::exists(jpath)) continue;
        auto inst = std::make_unique<Instance>();
        if (!inst->load(jpath)) {
            LOG_WARN("instance_manager: skip broken " + jpath.string());
            continue;
        }
        instances_.push_back(std::move(inst));
    }
    if (!instances_.empty()) selected_ = instances_.front().get();
    LOG_INFO("instance_manager: loaded " << instances_.size() << " instance(s)");
    return true;
}

Instance* InstanceManager::find(const std::string& name) const {
    for (const auto& i : instances_) if (i->name == name) return i.get();
    return nullptr;
}

Instance* InstanceManager::create(const std::string& name,
                                  const std::string& mc_version,
                                  const std::string& version_id,
                                  ModLoader loader) {
    if (!safety::safe_instance_name(name) || find(name)) return nullptr;
    if (!safety::safe_segment(mc_version)) return nullptr;
    const std::string resolved_version = version_id.empty() ? mc_version : version_id;
    if (!safety::safe_segment(resolved_version) || base_dir_.empty()) return nullptr;

    const fs::path root = safety::join_checked(base_dir_, name);
    if (root.empty() || !safety::is_inside(base_dir_, root)) return nullptr;

    auto inst = std::make_unique<Instance>();
    inst->name       = name;
    inst->root_path  = root;
    inst->mc_version = mc_version;
    inst->version_id = resolved_version;
    inst->mod_loader = loader;

    if (!inst->ensure_layout()) return nullptr;
    if (!inst->save())          return nullptr;

    if (!selected_) selected_ = inst.get();
    instances_.push_back(std::move(inst));
    return instances_.back().get();
}

bool InstanceManager::remove(const std::string& name, bool permanent) {
    auto it = std::find_if(instances_.begin(), instances_.end(),
        [&](const auto& p) { return p->name == name; });
    if (it == instances_.end()) return false;

    const fs::path target = (*it)->root_path;
    if (target.empty() || !safety::is_inside(base_dir_, target)) {
        LOG_ERROR("instance_manager: refusing to remove path outside base_dir");
        return false;
    }

    std::error_code ec;
    if (permanent) {
        // Полное удаление только проверенной папки внутри base_dir.
        fs::remove_all(target, ec);
        if (ec) {
            LOG_ERROR("instance_manager: failed to remove instance: " << ec.message());
            return false;
        }
    } else {
        // Перемещение в корзину; при ошибке rename НЕ удаляем насовсем.
        const fs::path trash_dir = base_dir_.parent_path() / "trash";
        fs::create_directories(trash_dir, ec);
        if (ec) {
            LOG_WARN("instance_manager: cannot create trash directory: " << ec.message());
            return false;
        }

        auto now = std::chrono::system_clock::now();
        auto in_time_t = std::chrono::system_clock::to_time_t(now);
        std::stringstream ss;
        ss << std::put_time(std::localtime(&in_time_t), "%Y%m%d_%H%M%S");

        const std::string stem = name + "_" + ss.str();
        fs::path trash_path = safety::join_checked(trash_dir, stem);
        for (unsigned i = 1; !trash_path.empty() && fs::exists(trash_path) && i < 1000; ++i) {
            trash_path = safety::join_checked(trash_dir, stem + "_" + std::to_string(i));
        }
        if (trash_path.empty() || !safety::is_inside(trash_dir, trash_path)) {
            LOG_ERROR("instance_manager: unsafe trash path");
            return false;
        }
        fs::rename(target, trash_path, ec);
        if (ec) {
            LOG_WARN("instance_manager: failed to move to trash: " << ec.message());
            return false;
        }
    }

    if (selected_ == it->get()) selected_ = nullptr;
    instances_.erase(it);
    if (!selected_ && !instances_.empty()) selected_ = instances_.front().get();
    return true;
}
