// ConfigManager.cpp

#include "ConfigManager.h"
#include <filesystem>
#include <random>
#include <stdexcept>

ConfigManager::ConfigManager(const std::string& filename) : filename_(filename) {}

void ConfigManager::loadConfig() {
    std::ifstream file(filename_);
    std::string line;
    while (std::getline(file, line)) {
        auto delimiterPos = line.find('=');
        if (delimiterPos != std::string::npos) {
            auto key = trim(line.substr(0, delimiterPos));
            auto value = trim(line.substr(delimiterPos + 1));
            config_[key] = value;
        }
    }
    file.close();
}

std::string ConfigManager::getConfigValue(const std::string& key) {
    return config_.find(key) != config_.end() ? config_[key] : "";
}

void ConfigManager::setConfigValue(const std::string& key, const std::string& value) {
    config_[key] = value;
}

void ConfigManager::saveConfig() {
    namespace fs = std::filesystem;
    const fs::path target(filename_);
    const auto status = fs::symlink_status(target);
    if (fs::exists(status) && !fs::is_regular_file(status)) {
        throw std::runtime_error("Refusing to replace a non-regular configuration file");
    }
    // --saveConfig supplies only the account fields. Keep other settings and comments.
    auto pending = config_;
    std::string contents;
    if (fs::exists(status)) {
        std::ifstream input(target);
        if (!input) throw std::runtime_error("Cannot read existing configuration");
        std::string line;
        while (std::getline(input, line)) {
            const auto separator = line.find('=');
            if (separator != std::string::npos) {
                auto key = trim(line.substr(0, separator));
                if (config_.count(key)) {
                    if (!pending.erase(key)) continue;
                    line = key + "=" + config_.at(key);
                }
            }
            contents += line + "\n";
        }
        if (input.bad()) throw std::runtime_error("Failed reading configuration");
    }
    for (const auto& pair : pending) contents += pair.first + "=" + pair.second + "\n";

    // Exclusive staging directory on the same filesystem for atomic replacement.
    const fs::path stage = target.parent_path() /
        (".treeminer-config-" + std::to_string(std::random_device{}()));
    if (!fs::create_directory(stage)) throw std::runtime_error("Cannot stage configuration");
    const auto temp = stage / "config";
    try {
        fs::permissions(stage, fs::perms::owner_all);
        std::ofstream out;
        out.exceptions(std::ios::badbit | std::ios::failbit);
        out.open(temp);
        out << contents;
        out.close();
        fs::permissions(temp, fs::perms::owner_read | fs::perms::owner_write);
        fs::rename(temp, target);
    } catch (...) {
        std::error_code ignored;
        fs::remove(temp, ignored);
        fs::remove(stage, ignored);
        throw;
    }
    std::error_code ignored;
    fs::remove(stage, ignored);
}

std::string ConfigManager::trim(const std::string& str) {
    const auto strBegin = str.find_first_not_of(" \t\r");
    if (strBegin == std::string::npos)
        return "";
    
    const auto strEnd = str.find_last_not_of(" \t\r");
    const auto strRange = strEnd - strBegin + 1;

    return str.substr(strBegin, strRange);
}
