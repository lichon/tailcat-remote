#include "HostConfig.h"
#include "SettingsStore.h"
#include "Json.h"
#include "WinFs.h"
#include <windows.h>
#include <shlobj.h>
#include <algorithm>
#include <cctype>
#include <cstdio>

namespace tv {
namespace {

std::wstring knownFolderPath(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    if (FAILED(SHGetKnownFolderPath(id, 0, nullptr, &p)) || !p) return {};
    std::wstring out(p);
    CoTaskMemFree(p);
    return out;
}

std::wstring envVar(const wchar_t* name) {
    DWORD n = GetEnvironmentVariableW(name, nullptr, 0);
    if (n == 0) return {};
    std::wstring out(n, L'\0');
    DWORD got = GetEnvironmentVariableW(name, out.data(), n);
    out.resize(got);
    return out;
}

std::wstring utf8ToWide(const std::string& value) {
    if (value.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, value.data(), int(value.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.data(), int(value.size()), out.data(), n);
    return out;
}

std::string trim(std::string s) {
    auto isSpace = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    size_t a = 0;
    while (a < s.size() && isSpace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && isSpace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string readTextFile(const std::wstring& path, size_t maxBytes = 1024 * 1024) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER sz{};
    std::string out;
    if (GetFileSizeEx(f, &sz) && sz.QuadPart >= 0 && static_cast<uint64_t>(sz.QuadPart) <= maxBytes) {
        out.resize(static_cast<size_t>(sz.QuadPart));
        DWORD got = 0;
        if (out.empty() || (ReadFile(f, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) && got == out.size())) {
            CloseHandle(f);
            return out;
        }
        out.clear();
    }
    CloseHandle(f);
    return out;
}

void addError(std::string& err, const std::string& msg) {
    if (!err.empty()) err += "; ";
    err += msg;
}

} // namespace

std::string wideToUtf8(const std::wstring& value) {
    if (value.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, value.data(), int(value.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), int(value.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring hostConfigPath() {
    if (auto overridePath = envVar(L"TAILREMOTE_SETTINGS_PATH"); !overridePath.empty()) {
        return fs::normalize(overridePath);
    }
    if (auto overridePath = envVar(L"TAILREMOTE_CONFIG_PATH"); !overridePath.empty()) {
        return fs::normalize(overridePath);
    }
    const std::wstring programData = knownFolderPath(FOLDERID_ProgramData);
    if (!programData.empty()) {
        auto candidate = fs::join(fs::join(programData, L"TailRemote"), L"settings.json");
        if (fs::isRegularFile(candidate)) return candidate;
    }
    const std::wstring local = knownFolderPath(FOLDERID_LocalAppData);
    if (!local.empty()) {
        auto candidate = fs::join(fs::join(local, L"TailRemote"), L"settings.json");
        if (fs::isRegularFile(candidate)) return candidate;
    }
    if (!programData.empty()) return fs::join(fs::join(programData, L"TailRemote"), L"settings.json");
    return fs::join(fs::join(local, L"TailRemote"), L"settings.json");
}

HostConfig loadHostConfig() {
    HostConfig cfg;
    cfg.path = hostConfigPath();
    std::string text = readTextFile(cfg.path);
    if (text.empty()) return cfg;
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF) {
        text.erase(0, 3);
    }
    cfg.loaded = true;
    auto doc = JsonDoc::parse(text);
    if (!doc || !doc.root().isObject()) {
        cfg.error = "Invalid config JSON in " + wideToUtf8(cfg.path);
        return cfg;
    }
    auto root = doc.root();
    if (auto allowLocal = root["allowLocal"]; !allowLocal.isNull()) {
        if (allowLocal.isBool()) {
            cfg.allowLocal = allowLocal.boolean();
        } else {
            addError(cfg.error, "allowLocal must be a boolean");
        }
    }
    if (auto tc = root["tailcat"]; tc.isObject()) {
        auto& out = cfg.tailcat;
        out.enabled = tc.boolean("enabled", false);
        int localPort = tc.i32("localPort", 0);
        if (localPort == 0) localPort = tc.i32("port", int(TailcatConfig::kDefaultLocalPort));
        if (isValidTailcatLocalPort(localPort)) {
            out.localPort = static_cast<uint16_t>(localPort);
        } else {
            addError(cfg.error, "tailcat.localPort must be between 1024 and 65535");
        }
        out.executable = trim(tc.str("executable"));
        if (out.executable.empty()) out.executable = trim(tc.str("path"));
        out.derpMapUrl = trim(tc.str("derpMapUrl"));
        if (out.derpMapUrl.empty()) out.derpMapUrl = trim(tc.str("derpMapURL"));
        if (!out.derpMapUrl.empty() &&
            !(out.derpMapUrl.rfind("http://", 0) == 0 || out.derpMapUrl.rfind("https://", 0) == 0)) {
            addError(cfg.error, "tailcat.derpMapUrl must be an http(s) URL");
            out.derpMapUrl.clear();
        }
        out.key = trim(tc.str("key"));
        if (auto allow = tc["allow"]; allow.isArray()) {
            allow.forEachArray([&](JsonVal item) {
                if (!item.isString()) {
                    addError(cfg.error, "tailcat.allow entries must be strings");
                    return;
                }
                auto value = trim(item.str());
                if (!value.empty()) out.allow.push_back(std::move(value));
            });
        }
    }
    return cfg;
}

bool isValidTailcatLocalPort(int port) {
    return port >= 1024 && port <= 65535;
}

bool saveTailcatConfig(const TailcatConfig& config, std::string* err) {
    return settings::update([&](MutJsonVal root) {
        auto tailcat = root.ensureObj("tailcat");
        tailcat.set("enabled", config.enabled);
        tailcat.set("localPort", config.localPort);
    }, err);
}

std::wstring findTailcatExecutable(const TailcatConfig& config, const std::wstring& configPath) {
    auto exists = [](const std::wstring& p) { return !p.empty() && fs::isRegularFile(p); };
    if (!config.executable.empty()) {
        std::wstring explicitPath = fs::normalize(utf8ToWide(config.executable));
        if (!fs::isAbsolute(explicitPath) && !configPath.empty()) {
            explicitPath = fs::join(fs::parentPath(configPath), explicitPath);
        }
        return exists(explicitPath) ? explicitPath : std::wstring{};
    }
    if (auto env = envVar(L"TAILCAT_PATH"); exists(env)) return fs::normalize(env);
    if (auto path = envVar(L"PATH"); !path.empty()) {
        size_t start = 0;
        while (start <= path.size()) {
            size_t end = path.find(L';', start);
            std::wstring dir = path.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
            if (!dir.empty()) {
                dir.erase(std::remove_if(dir.begin(), dir.end(), [](wchar_t c) {
                    return c == L'"' || c == L'\r' || c == L'\n';
                }), dir.end());
                auto candidate = fs::join(dir, L"tailcat.exe");
                if (exists(candidate)) return fs::normalize(candidate);
            }
            if (end == std::wstring::npos) break;
            start = end + 1;
        }
    }
    const std::wstring programFiles = knownFolderPath(FOLDERID_ProgramFiles);
    const std::wstring local = knownFolderPath(FOLDERID_LocalAppData);
    const std::wstring profile = envVar(L"USERPROFILE");
    const std::wstring programData = knownFolderPath(FOLDERID_ProgramData);
    const std::vector<std::wstring> candidates = {
        fs::join(fs::join(programFiles, L"Tailcat"), L"tailcat.exe"),
        fs::join(fs::join(fs::join(local, L"Microsoft"), L"WinGet"), L"Links\\tailcat.exe"),
        fs::join(fs::join(fs::join(profile, L"scoop"), L"shims"), L"tailcat.exe"),
        fs::join(fs::join(fs::join(fs::join(profile, L"scoop"), L"apps"), L"tailcat"), L"current\\tailcat.exe"),
        fs::join(fs::join(programData, L"chocolatey"), L"bin\\tailcat.exe"),
    };
    for (const auto& candidate : candidates) {
        if (exists(candidate)) return fs::normalize(candidate);
    }
    return {};
}

} // namespace tv
