#include <Core/Settings.h>
#include <Core/Log.h>
#include <CZ/XDG/XDGINI.h>
#include <cstdlib>
#include <fstream>
#include <algorithm>
#include <pwd.h>
#include <unistd.h>

namespace fs = std::filesystem;

fs::path Settings::FilePath() noexcept
{
    fs::path dir;

    if (const char *config { getenv("XDG_CONFIG_HOME") }; config && config[0] == '/')
        dir = config;
    else if (const char *home { getenv("HOME") }; home && home[0] == '/')
        dir = fs::path(home) / ".config";
    else if (const passwd *pw { getpwuid(getuid()) }; pw && pw->pw_dir)
        dir = fs::path(pw->pw_dir) / ".config";

    return dir / "cz-shelf" / "shelf.conf";
}

void Settings::load() noexcept
{
    pinnedApps.clear();
    autoHide = false; // Shown from the first launch on
    tileSize = DOCK_TILE_SIZE_DEFAULT;
    firstLaunch = false;

    const fs::path path { FilePath() };
    std::error_code ec;

    if (!fs::is_regular_file(path, ec))
    {
        Log(CZInfo, CZLN, "No settings file at {}, using defaults", path.string());
        firstLaunch = true;
        return;
    }

    auto ini { XDGINI::LoadFile(path) };
    auto dock { ini->find("Dock") };

    if (dock == ini->end())
        return;

    if (auto it { dock->second.find("PinnedApps") }; it != dock->second.end())
    {
        std::string id;

        for (const char c : it->second + ";")
        {
            if (c != ';') { id += c; continue; }
            if (!id.empty() && std::find(pinnedApps.begin(), pinnedApps.end(), id) == pinnedApps.end())
                pinnedApps.emplace_back(id);
            id.clear();
        }
    }

    if (auto it { dock->second.find("AutoHide") }; it != dock->second.end())
        autoHide = it->second == "true" || it->second == "1";

    if (auto it { dock->second.find("TileSize") }; it != dock->second.end())
    {
        char *end {};
        const long value { std::strtol(it->second.c_str(), &end, 10) };
        if (end != it->second.c_str())
            tileSize = DockMetrics::ClampTile(Int32(value)); // clamped to the valid range
    }

    Log(CZInfo, CZLN, "Loaded {} pinned app(s) from {}", pinnedApps.size(), path.string());
}

void Settings::save() noexcept
{
    const fs::path path { FilePath() };
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);

    // Write to a temporary file first so a crash can't leave a truncated settings file.
    const fs::path tmp { path.string() + ".tmp" };
    {
        std::ofstream out { tmp, std::ios::trunc };

        if (!out)
        {
            Log(CZError, CZLN, "Failed to write the settings file {}", tmp.string());
            return;
        }

        out << "[Dock]\nPinnedApps=";

        for (const auto &id : pinnedApps)
            out << id << ';';

        out << "\nAutoHide=" << (autoHide ? "true" : "false");
        out << "\nTileSize=" << tileSize << '\n';
    }

    fs::rename(tmp, path, ec);

    if (ec)
        Log(CZError, CZLN, "Failed to save the settings file {}: {}", path.string(), ec.message());
}
