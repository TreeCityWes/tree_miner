#include "../../src/ConfigManager.h"
#include <filesystem>
#include <random>
#include <stdexcept>

int main() {
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() /
        ("treeminer-save-" + std::to_string(std::random_device{}()));
    if (!fs::create_directory(dir)) return 1;
    const auto config = dir / "config.txt";
    std::ofstream(config) << "# keep\ndashboard_bind=127.0.0.1\r\njournal_path=/disk/a=b\n"
                          << "account_address=old\naccount_address=older\n";
    ConfigManager partial(config.string());
    partial.setConfigValue("account_address", "new");
    partial.setConfigValue("devfee_permillage", "0");
    partial.saveConfig();
    ConfigManager loaded(config.string());
    loaded.loadConfig();
    std::string comment;
    std::ifstream in(config);
    std::getline(in, comment);
    in.close();
    bool ok = comment == "# keep" && loaded.getConfigValue("account_address") == "new"
              && loaded.getConfigValue("devfee_permillage") == "0"
              && loaded.getConfigValue("dashboard_bind") == "127.0.0.1"
              && loaded.getConfigValue("journal_path") == "/disk/a=b";
    try {
        ConfigManager(dir.string()).saveConfig();
        ok = false;
    } catch (const std::runtime_error&) {}
    fs::remove(config);
    fs::remove(dir);
    return ok ? 0 : 1;
}
