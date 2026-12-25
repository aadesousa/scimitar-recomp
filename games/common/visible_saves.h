// Keeps a game's saves where the player can reach them on iOS: in
// Documents/Saves, which iTunes and the Files app show. The folder the game
// itself uses (under Library, which they do not show) becomes a symbolic link
// to it.
#pragma once
#include <filesystem>
#include <string>
#include <system_error>

namespace game {

// `game_dir`: the folder that holds the game's SAVES, relative to `home`.
// Saves already in SAVES are copied over (never replacing one in
// Documents/Saves) and the old folder is kept as SAVES.old. Returns whether
// the link is in place; on failure the game keeps using its own folder.
inline bool link_visible_saves(const std::string& home, const std::string& game_dir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path visible = fs::path(home) / "Documents" / "Saves";
    const fs::path parent = fs::path(home) / game_dir, link = parent / "SAVES";
    fs::create_directories(visible, ec);
    if (ec) return false;
    fs::create_directories(parent, ec);
    if (ec) return false;

    const fs::file_status st = fs::symlink_status(link, ec);
    if (fs::is_symlink(st)) return true;
    if (fs::exists(st)) {
        if (!fs::is_directory(st)) return false;
        fs::directory_iterator it(link, ec);
        if (ec) return false;
        while (it != fs::directory_iterator()) {
            fs::copy(it->path(), visible / it->path().filename(),
                     fs::copy_options::recursive | fs::copy_options::skip_existing, ec);
            if (ec) return false;
            it.increment(ec);
            if (ec) return false;
        }
        fs::rename(link, parent / "SAVES.old", ec);
        if (ec) return false;
    }
    // Relative, since iOS can move the app's container (an update does).
    fs::path target;
    for (const fs::path& part : fs::path(game_dir))
        if (!part.empty()) target /= "..";
    fs::create_directory_symlink(target / "Documents" / "Saves", link, ec);
    if (!ec) return true;
    std::error_code ignored;
    if (fs::is_directory(parent / "SAVES.old", ignored)) fs::rename(parent / "SAVES.old", link, ignored);
    return false;
}

}  // namespace game
