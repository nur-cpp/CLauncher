#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace modloaders_detail {
    bool maven_relative_path(const std::string& name, std::string& out);
    std::string path_utf8(const std::filesystem::path& p);
    std::string pick_error_line(const std::string& text);
    void log_output_lines(const char* prefix, const std::string& text);
    bool is_safe_token(const std::string& s);
    std::string pick_latest_version(const std::vector<std::string>& versions);
    std::string find_installed_version(const std::string& prefix, const std::string& suffix);
}
