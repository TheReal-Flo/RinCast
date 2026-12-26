#include "oculus_games.h"

#include <algorithm>
#include <cctype>
#include <set>

#include "rc/platform.h"

namespace rcs::oculus {

namespace fs = std::filesystem;

static const wchar_t* kOculusKey = L"SOFTWARE\\WOW6432Node\\Oculus VR, LLC\\Oculus";
static const wchar_t* kLibrariesKey = L"Software\\Oculus VR, LLC\\Oculus\\Libraries";

static fs::path Launcher() {
    const fs::path installed = ExeDir() / "oculus" / "rincast-oculus-launch.exe";
    if (fs::exists(installed)) return installed;
    return fs::weakly_canonical(ExeDir() / ".." / "oculus" / "rincast-oculus-launch.exe");  // a build tree
}

bool IsAvailable() {
    const fs::path launcher = Launcher();
    return fs::exists(launcher) && fs::exists(launcher.parent_path() / "RiftLiftOpenXR64.dll");
}

// Where Meta's PC app is installed ("C:\Program Files\Oculus\"), empty without it.
static fs::path AppDir() {
    return RegReadString(HKEY_LOCAL_MACHINE, kOculusKey, L"Base").value_or(L"");
}

// The folders games are installed to: each holds Manifests\ and Software\.
static std::vector<fs::path> Libraries() {
    std::vector<fs::path> out;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kLibrariesKey, 0, KEY_READ, &key) == ERROR_SUCCESS) {
        wchar_t name[256];
        for (DWORD i = 0;; i++) {
            DWORD size = DWORD(std::size(name));
            if (RegEnumKeyExW(key, i, name, &size, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
            const std::wstring sub = std::wstring(kLibrariesKey) + L"\\" + name;
            // "Path" names the volume by its GUID, which also works for a drive without a letter;
            // "OriginalPath" is what the user chose.
            for (const wchar_t* value : {L"Path", L"OriginalPath"}) {
                const auto path = RegReadString(HKEY_CURRENT_USER, sub.c_str(), value);
                std::error_code ec;
                if (path && fs::is_directory(fs::path(*path) / "Manifests", ec)) {
                    out.emplace_back(*path);
                    break;
                }
            }
        }
        RegCloseKey(key);
    }
    // The first library is the app's own folder; it is there even when the list above is not.
    if (const fs::path app = AppDir(); !app.empty()) {
        std::error_code ec;
        const bool listed = std::any_of(out.begin(), out.end(), [&](const fs::path& p) { return fs::equivalent(p, app, ec); });
        if (!listed && fs::is_directory(app / "Manifests", ec)) out.push_back(app);
    }
    return out;
}

// Manifests carry no display name: "ready-at-dawn-lone-echo" becomes "Ready At Dawn Lone Echo".
static std::string DisplayName(const std::string& canonical) {
    std::string out;
    bool start = true;
    for (const char c : canonical) {
        if (c == '-' || c == '_') {
            out += ' ';
            start = true;
        } else {
            out += start ? char(std::toupper(static_cast<unsigned char>(c))) : c;
            start = false;
        }
    }
    return out;
}

static fs::path FindArt(const std::string& canonical) {
    const fs::path app = AppDir();
    if (app.empty()) return {};
    const fs::path dir = app / "CoreData" / "Software" / "StoreAssets" / (canonical + "_assets");
    std::error_code ec;
    for (const char* name : {"cover_square_image.jpg", "cover_landscape_image.jpg", "small_landscape_image.jpg"}) {
        if (fs::exists(dir / name, ec)) return dir / name;
    }
    return {};
}

std::vector<Game> Scan() {
    std::vector<Game> games;
    if (!IsAvailable()) return games;
    std::set<std::string> seen;
    for (const fs::path& library : Libraries()) {
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(library / "Manifests", ec)) {
            // "<name>.json.mini" is the manifest without its file list; "<name>_assets.json" is
            // the artwork's own manifest.
            const std::string file = entry.path().filename().string();
            if (file.size() < 10 || file.compare(file.size() - 10, 10, ".json.mini") != 0) continue;
            std::vector<uint8_t> bytes;
            if (!ReadFileBytes(entry.path(), bytes)) continue;
            const json j = json::parse(bytes.begin(), bytes.end(), nullptr, false);
            if (!j.is_object()) continue;
            const auto text = [&](const char* key) {
                const auto it = j.find(key);
                return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
            };
            const auto flag = [&](const char* key) {
                const auto it = j.find(key);
                return it != j.end() && it->is_boolean() && it->get<bool>();
            };
            const std::string canonical = text("canonicalName");
            const std::string launchFile = text("launchFile");
            // Core packages are Meta's own software; third-party entries are other stores' games
            // the user added to the app, which don't use the Oculus SDK.
            if (canonical.empty() || launchFile.empty() || flag("isCore") || flag("thirdParty")) continue;
            if (canonical.find("_assets") != std::string::npos || !seen.insert(canonical).second) continue;
            Game g;
            g.id = "oculus.app." + canonical;
            g.name = DisplayName(canonical);
            g.source = "oculus";
            g.exe = library / "Software" / canonical / fs::path(Widen(launchFile));
            g.args = text("launchParameters");
            if (!fs::exists(g.exe, ec)) continue;
            g.image = FindArt(canonical);
            games.push_back(std::move(g));
        }
    }
    return games;
}

bool Launch(const Game& game) {
    const fs::path launcher = Launcher();
    std::wstring commandLine = L"\"" + launcher.wstring() + L"\" \"" + game.exe.wstring() + L"\"";
    if (!game.args.empty()) commandLine += L" " + Widen(game.args);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(launcher.c_str(), commandLine.data(), nullptr, nullptr, FALSE, 0, nullptr,
                        game.exe.parent_path().c_str(), &si, &pi)) {
        RC_LOGW("Could not start the Oculus launcher for %s (error %lu)", game.name.c_str(), GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

}  // namespace rcs::oculus
