// rincast-oculus-launch: starts an Oculus (LibOVR) game with the Oculus bridge loaded into it.
//
//   rincast-oculus-launch.exe [--cwd <folder>] <game.exe> [the game's arguments...]
//
// The bridge (RiftLiftOpenXR64.dll, next to this program) answers the game's Oculus PC SDK
// calls through OpenXR, so the game runs on whichever OpenXR runtime is active. This program
// stays until the game closes and returns its exit code. What it did is in
// %LOCALAPPDATA%\RinCast\logs\oculus-launch.log.
//
// Exit codes of its own: 90 wrong arguments, 91 bridge missing, 92 not a 64-bit game,
// 93 the game could not be started.

#include <windows.h>

#include <detours.h>
#include <shellapi.h>
#include <shlobj.h>

#include <cstdarg>
#include <cstdio>
#include <string>
#include <vector>

namespace {

FILE* g_log = nullptr;

void Log(const wchar_t* format, ...) {
    if (!g_log) return;
    va_list args;
    va_start(args, format);
    vfwprintf(g_log, format, args);
    va_end(args);
    fputwc(L'\n', g_log);
    fflush(g_log);
}

void OpenLog() {
    PWSTR local = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) return;
    std::wstring dir = std::wstring(local) + L"\\RinCast";
    CoTaskMemFree(local);
    CreateDirectoryW(dir.c_str(), nullptr);
    dir += L"\\logs";
    CreateDirectoryW(dir.c_str(), nullptr);
    _wfopen_s(&g_log, (dir + L"\\oculus-launch.log").c_str(), L"w, ccs=UTF-8");
}

std::wstring ModuleDir() {
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
        if (n < path.size()) {
            path.resize(n);
            break;
        }
        path.resize(path.size() * 2);
    }
    return path.substr(0, path.find_last_of(L"\\/"));
}

// One argument, quoted the way CommandLineToArgvW reads it back.
std::wstring Quote(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\"") == std::wstring::npos) return arg;
    std::wstring out = L"\"";
    size_t slashes = 0;
    for (const wchar_t c : arg) {
        if (c == L'\\') {
            slashes++;
            continue;
        }
        // Backslashes count double only in front of a quote.
        out.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        out += c;
    }
    out.append(slashes * 2, L'\\');
    return out + L"\"";
}

std::string Narrow(const std::wstring& s) {
    const int n = WideCharToMultiByte(CP_ACP, 0, s.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_ACP, 0, s.c_str(), -1, out.data(), n, nullptr, nullptr);
    return out;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    OpenLog();
    Log(L"%ls", GetCommandLineW());

    std::wstring cwd;
    int target = 1;
    if (argv && argc > 2 && wcscmp(argv[1], L"--cwd") == 0) {
        cwd = argv[2];
        target = 3;
    }
    if (!argv || target >= argc) {
        Log(L"Usage: rincast-oculus-launch [--cwd <folder>] <game.exe> [arguments...]");
        return 90;
    }
    const std::wstring game = argv[target];

    const std::wstring bridge = ModuleDir() + L"\\RiftLiftOpenXR64.dll";
    if (GetFileAttributesW(bridge.c_str()) == INVALID_FILE_ATTRIBUTES) {
        Log(L"The Oculus bridge is missing: %ls", bridge.c_str());
        return 91;
    }
    // Detours loads a DLL by its ANSI path, so a folder name outside the system code page
    // can't be passed on as it is; its short name can.
    std::string bridgeA = Narrow(bridge);
    if (GetFileAttributesA(bridgeA.c_str()) == INVALID_FILE_ATTRIBUTES) {
        wchar_t shortPath[MAX_PATH];
        if (GetShortPathNameW(bridge.c_str(), shortPath, MAX_PATH)) bridgeA = Narrow(shortPath);
    }

    DWORD type = 0;
    if (GetBinaryTypeW(game.c_str(), &type) && type != SCS_64BIT_BINARY) {
        Log(L"%ls is not a 64-bit program; the bridge only runs 64-bit games.", game.c_str());
        return 92;
    }

    std::wstring commandLine = Quote(game);
    for (int i = target + 1; i < argc; i++) commandLine += L" " + Quote(argv[i]);
    if (cwd.empty()) {
        const size_t slash = game.find_last_of(L"\\/");
        if (slash != std::wstring::npos) cwd = game.substr(0, slash);
    }

    // Games ask Windows for this event to learn whether a headset is connected. The bridge
    // answers the ones it can hook; this is for those it can't. Meta's own service may already
    // own the name, which is as good.
    HANDLE connected = CreateEventW(nullptr, TRUE, TRUE, L"OculusHMDConnected");

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const char* dll = bridgeA.c_str();
    if (!DetourCreateProcessWithDllsW(game.c_str(), commandLine.data(), nullptr, nullptr, FALSE, 0, nullptr,
                                      cwd.empty() ? nullptr : cwd.c_str(), &si, &pi, 1, &dll, nullptr)) {
        Log(L"Could not start %ls (error %lu)", game.c_str(), GetLastError());
        if (connected) CloseHandle(connected);
        return 93;
    }
    Log(L"Started %ls (process %lu) with the bridge", game.c_str(), pi.dwProcessId);

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 0;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    Log(L"The game closed with exit code %lu", exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (connected) CloseHandle(connected);
    return int(exitCode);
}
