#include "../include/tailcat.h"
#include <windows.h>
#include <shlobj.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <string>
#include <vector>

namespace tailcat {
namespace {

std::wstring utf8ToWide(const std::string& value) {
    if (value.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, value.data(), int(value.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.data(), int(value.size()), out.data(), n);
    return out;
}

std::string wideToUtf8(const std::wstring& value) {
    if (value.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, value.data(), int(value.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), int(value.size()), out.data(), n, nullptr, nullptr);
    return out;
}

bool isRegularFile(const std::wstring& path) {
    if (path.empty()) return false;
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring normalizePath(const std::wstring& path) {
    if (path.empty()) return {};
    DWORD n = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (n == 0) return path;
    std::wstring out(static_cast<size_t>(n), L'\0');
    DWORD got = GetFullPathNameW(path.c_str(), n, out.data(), nullptr);
    if (got == 0 || got >= n) return path;
    out.resize(got);
    return out;
}

bool isAbsolutePath(const std::wstring& path) {
    return (path.size() >= 3 && std::isalpha(static_cast<unsigned char>(path[0])) && path[1] == L':' &&
            (path[2] == L'\\' || path[2] == L'/')) ||
           (!path.empty() && (path[0] == L'\\' || path[0] == L'/'));
}

std::wstring pathJoin(std::wstring left, std::wstring right) {
    if (left.empty()) return right;
    if (right.empty()) return left;
    if (left.back() != L'\\' && left.back() != L'/') left.push_back(L'\\');
    while (!right.empty() && (right.front() == L'\\' || right.front() == L'/')) right.erase(right.begin());
    return left + right;
}

std::wstring parentPath(const std::wstring& path) {
    const size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return {};
    if (pos == 0) return path.substr(0, 1);
    return path.substr(0, pos);
}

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

std::wstring quoteArg(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) return arg;
    std::wstring out;
    out.push_back(L'"');
    for (auto it = arg.begin();; ++it) {
        size_t backslashes = 0;
        while (it != arg.end() && *it == L'\\') {
            ++it;
            ++backslashes;
        }
        if (it == arg.end()) {
            out.append(backslashes * 2, L'\\');
            break;
        }
        if (*it == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
        } else {
            out.append(backslashes, L'\\');
            out.push_back(*it);
        }
    }
    out.push_back(L'"');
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

bool isTokenChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-';
}

std::wstring tailcatKeysDir() {
    PWSTR p = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &p)) || !p) return {};
    std::wstring out(p);
    CoTaskMemFree(p);
    return pathJoin(pathJoin(out, L"tailcat"), L"keys");
}

bool hasPathSeparator(const std::string& value) {
    return value.find('/') != std::string::npos || value.find('\\') != std::string::npos;
}

std::wstring tailcatKeyPath(const std::string& key) {
    if (hasPathSeparator(key)) return normalizePath(utf8ToWide(key));
    auto dir = tailcatKeysDir();
    if (dir.empty()) return {};
    return pathJoin(dir, utf8ToWide(key) + L".private.json");
}

bool runTailcatGenkey(const std::wstring& exe, const std::string& key, std::string* err) {
    std::wstring commandLine = quoteArg(exe) + L" genkey --key=" + quoteArg(utf8ToWide(key));
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (nul == INVALID_HANDLE_VALUE) {
        if (err) *err = "Could not open NUL for tailcat genkey.";
        return false;
    }
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = nul;
    si.hStdError = nul;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = commandLine;
    const BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                   nullptr, nullptr, &si, &pi);
    CloseHandle(nul);
    if (!ok) {
        if (err) *err = "Could not run tailcat genkey (error " + std::to_string(GetLastError()) + ").";
        return false;
    }
    CloseHandle(pi.hThread);
    DWORD wait = WaitForSingleObject(pi.hProcess, 15000);
    DWORD code = 0;
    if (wait == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 0);
        WaitForSingleObject(pi.hProcess, 2000);
        CloseHandle(pi.hProcess);
        if (err) *err = "tailcat genkey timed out.";
        return false;
    }
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    if (code != 0) {
        if (err) *err = "tailcat genkey failed with exit code " + std::to_string(code) + ".";
        return false;
    }
    return true;
}

std::vector<wchar_t> buildTailcatEnvironment() {
    std::vector<std::wstring> entries;
    if (LPWCH env = GetEnvironmentStringsW()) {
        for (LPWCH p = env; *p; p += wcslen(p) + 1) {
            std::wstring entry(p);
            if (entry.rfind(L"TS_DEBUG_USE_DERP_HTTP=", 0) != 0) entries.push_back(std::move(entry));
        }
        FreeEnvironmentStringsW(env);
    }
    entries.push_back(L"TS_DEBUG_USE_DERP_HTTP=1");
    std::sort(entries.begin(), entries.end(), [](const std::wstring& a, const std::wstring& b) {
        return _wcsicmp(a.c_str(), b.c_str()) < 0;
    });
    std::vector<wchar_t> block;
    for (const auto& entry : entries) {
        block.insert(block.end(), entry.begin(), entry.end());
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

bool ensureTailcatKey(const std::wstring& exe, const std::string& key, std::string* err) {
    const std::wstring path = tailcatKeyPath(key);
    if (!path.empty() && isRegularFile(path)) return true;
    std::string genErr;
    if (!runTailcatGenkey(exe, key, &genErr)) {
        if (!path.empty() && isRegularFile(path)) return true;
        if (err) *err = genErr;
        return false;
    }
    if (!path.empty() && !isRegularFile(path)) {
        if (err) *err = "tailcat genkey did not create key '" + key + "'.";
        return false;
    }
    return true;
}

std::string extractTailcatAddress(const std::string& line) {
    const std::string marker = "new address:";
    auto pos = line.find(marker);
    if (pos != std::string::npos) {
        size_t i = pos + marker.size();
        while (i < line.size() && std::isspace(static_cast<unsigned char>(line[i]))) ++i;
        size_t start = i;
        while (i < line.size() && isTokenChar(line[i])) ++i;
        auto token = line.substr(start, i - start);
        if (token.size() >= 8 && token.rfind("tc", 0) == 0) return token;
    }
    for (size_t i = 0; i + 8 < line.size(); ++i) {
        if (line[i] == 't' && line[i + 1] == 'c' &&
            (i == 0 || !isTokenChar(line[i - 1]))) {
            size_t end = i + 2;
            while (end < line.size() && isTokenChar(line[end])) ++end;
            if (end - i >= 20) return line.substr(i, end - i);
        }
    }
    return {};
}

} // namespace

bool isValidLocalPort(int port) {
    return port >= 1024 && port <= 65535;
}

std::wstring findExecutable(const Config& config, const std::wstring& configPath) {
    auto exists = [](const std::wstring& p) { return isRegularFile(p); };
    if (!config.executable.empty()) {
        std::wstring explicitPath = normalizePath(utf8ToWide(config.executable));
        if (!isAbsolutePath(explicitPath) && !configPath.empty()) {
            explicitPath = pathJoin(parentPath(configPath), explicitPath);
        }
        if (exists(explicitPath)) return explicitPath;
    }
    if (auto env = envVar(L"TAILCAT_PATH"); exists(env)) return normalizePath(env);
    if (auto path = envVar(L"PATH"); !path.empty()) {
        size_t start = 0;
        while (start <= path.size()) {
            size_t end = path.find(L';', start);
            std::wstring dir = path.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
            if (!dir.empty()) {
                dir.erase(std::remove_if(dir.begin(), dir.end(), [](wchar_t c) {
                    return c == L'"' || c == L'\r' || c == L'\n';
                }), dir.end());
                auto candidate = pathJoin(dir, L"tailcat.exe");
                if (exists(candidate)) {
                    std::wstring lower = dir;
                    std::transform(lower.begin(), lower.end(), lower.begin(),
                                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
                    const std::wstring shims = L"\\shims";
                    const std::wstring chocoBin = L"\\chocolatey\\bin";
                    if (lower.size() >= shims.size() &&
                        lower.compare(lower.size() - shims.size(), shims.size(), shims) == 0) {
                        const std::wstring scoopRoot = parentPath(dir);
                        auto real = pathJoin(pathJoin(pathJoin(pathJoin(scoopRoot, L"apps"), L"tailcat"),
                                                      L"current"), L"tailcat.exe");
                        if (exists(real)) return normalizePath(real);
                    } else if (lower.size() >= chocoBin.size() &&
                               lower.compare(lower.size() - chocoBin.size(), chocoBin.size(), chocoBin) == 0) {
                        const std::wstring chocoRoot = parentPath(dir);
                        auto real = pathJoin(pathJoin(pathJoin(chocoRoot, L"lib"), L"tailcat"),
                                             L"tools\\tailcat.exe");
                        if (exists(real)) return normalizePath(real);
                    } else {
                        return normalizePath(candidate);
                    }
                }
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
        pathJoin(pathJoin(programFiles, L"Tailcat"), L"tailcat.exe"),
        pathJoin(pathJoin(pathJoin(local, L"Microsoft"), L"WinGet"), L"Links\\tailcat.exe"),
        pathJoin(pathJoin(pathJoin(pathJoin(profile, L"scoop"), L"apps"), L"tailcat"), L"current\\tailcat.exe"),
        pathJoin(pathJoin(pathJoin(pathJoin(programData, L"chocolatey"), L"lib"), L"tailcat"), L"tools\\tailcat.exe"),
    };
    for (const auto& candidate : candidates) {
        if (exists(candidate)) return normalizePath(candidate);
    }
    return {};
}

std::string defaultDerpMapUrl(const std::wstring& executable) {
    if (auto env = envVar(L"TAILCAT_DERPMAP_URL"); !env.empty()) return wideToUtf8(env);
    if (executable.empty()) return {};
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE readPipe = nullptr, writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &sa, 0)) return {};
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = writePipe;
    si.hStdError = writePipe;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = quoteArg(executable) + L" serve --help";
    const BOOL ok = CreateProcessW(executable.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(writePipe);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) {
        CloseHandle(readPipe);
        return {};
    }
    CloseHandle(pi.hThread);
    std::string output;
    const ULONGLONG deadline = GetTickCount64() + 5000;
    for (;;) {
        DWORD avail = 0;
        if (PeekNamedPipe(readPipe, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            char buf[4096];
            DWORD got = 0;
            DWORD want = avail < sizeof(buf) ? avail : DWORD(sizeof(buf));
            if (ReadFile(readPipe, buf, want, &got, nullptr) && got > 0) {
                output.append(buf, got);
                if (output.size() < 256 * 1024) continue;
            }
            break;
        }
        const DWORD wait = WaitForSingleObject(pi.hProcess, 50);
        if (wait == WAIT_OBJECT_0) {
            while (PeekNamedPipe(readPipe, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
                char buf[4096];
                DWORD got = 0;
                DWORD want = avail < sizeof(buf) ? avail : DWORD(sizeof(buf));
                if (!ReadFile(readPipe, buf, want, &got, nullptr) || got == 0) break;
                output.append(buf, got);
            }
            break;
        }
        if (GetTickCount64() >= deadline) {
            TerminateProcess(pi.hProcess, 0);
            break;
        }
    }
    CloseHandle(readPipe);
    WaitForSingleObject(pi.hProcess, 1000);
    CloseHandle(pi.hProcess);
    const size_t flag = output.find("--derpmap-url");
    if (flag == std::string::npos) return {};
    const size_t marker = output.find("(default: ", flag);
    if (marker == std::string::npos) return {};
    const size_t start = marker + 10;
    const size_t end = output.find_first_of(")\r\n", start);
    if (end == std::string::npos || end <= start) return {};
    return trim(output.substr(start, end - start));
}

Runner::~Runner() {
    stop();
}

void Runner::setConfigLoader(ConfigLoader loader) {
    std::lock_guard opLock(opMu_);
    configLoader_ = std::move(loader);
}

void Runner::start(const Config& cfg, const std::wstring& configPath) {
    std::lock_guard opLock(opMu_);
    const int localPort = isValidLocalPort(cfg.localPort) ? int(cfg.localPort)
                                                      : int(Config::kDefaultLocalPort);
    constexpr const wchar_t* kLocalDerpMapUrl = L"http://127.0.0.1:17581/derpmap.json";
    const std::wstring exe = findExecutable(cfg, configPath);
    const std::string keyName = cfg.key.empty() ? "tailremote" : cfg.key;
    std::string spec = wideToUtf8(exe) + "|" + cfg.derpMapUrl + "|" + keyName + "|" + std::to_string(localPort);
    for (const auto& item : cfg.allow) spec += "|" + item;
    {
        std::lock_guard lock(mu_);
        if (status_.running && spec == spec_) return;
    }

    stop();

    {
        std::lock_guard lock(mu_);
        status_ = Status{};
        status_.enabled = true;
        status_.localPort = localPort;
        status_.executable = wideToUtf8(exe);
        status_.derpMapUrl = wideToUtf8(kLocalDerpMapUrl);
    }
    if (exe.empty()) {
        std::lock_guard lock(mu_);
        status_.error = "tailcat executable not found. Install tailcat or set tailcat.executable in settings.json.";
        spec_.clear();
        return;
    }

    std::string keyErr;
    if (!ensureTailcatKey(exe, keyName, &keyErr)) {
        std::lock_guard lock(mu_);
        status_.error = keyErr;
        spec_.clear();
        return;
    }

    // Tailcat caches DERP maps on disk by URL, so vary the URL to force a fresh fetch.
    static std::atomic<uint64_t> mapSeq{0};
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    const uint64_t stamp = (uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    const std::wstring mapUrl = std::wstring(kLocalDerpMapUrl) + L"?v=" + std::to_wstring(stamp) + L"-" +
                                std::to_wstring(mapSeq.fetch_add(1, std::memory_order_relaxed));

    std::wstring commandLine = quoteArg(exe) + L" serve";
    commandLine += L" --key " + quoteArg(utf8ToWide(keyName));
    commandLine += L" --derpmap-url " + quoteArg(mapUrl);
    if (!cfg.allow.empty()) {
        std::string allowList;
        for (const auto& item : cfg.allow) {
            if (!allowList.empty()) allowList += ",";
            allowList += item;
        }
        commandLine += L" --allow " + quoteArg(utf8ToWide(allowList));
    }
    commandLine += L" " + quoteArg(std::to_wstring(localPort));

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE readPipe = nullptr;
    HANDLE writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &sa, 0)) {
        std::lock_guard lock(mu_);
        status_.error = "Could not create tailcat output pipe.";
        spec_.clear();
        return;
    }
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info))) {
            CloseHandle(job);
            job = nullptr;
        }
    }
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = writePipe;
    si.hStdError = writePipe;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = commandLine;
    auto envBlock = buildTailcatEnvironment();
    const BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED,
                                   envBlock.data(), nullptr, &si, &pi);
    CloseHandle(writePipe);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) {
        CloseHandle(readPipe);
        if (job) CloseHandle(job);
        const DWORD err = GetLastError();
        std::lock_guard lock(mu_);
        status_.error = "Could not start tailcat (error " + std::to_string(err) + ").";
        spec_.clear();
        return;
    }
    // Assign before resuming so shim launchers and their child processes stay in the job.
    if (job && !AssignProcessToJobObject(job, pi.hProcess)) {
        CloseHandle(job);
        job = nullptr;
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    {
        std::lock_guard lock(mu_);
        process_ = pi.hProcess;
        job_ = job;
        status_.running = true;
        spec_ = spec;
        config_ = cfg;
        configPath_ = configPath;
    }
    disconnectedSinceMs_ = 0;
    stopping_.store(false, std::memory_order_release);
    reader_ = std::thread([this, readPipe, proc = pi.hProcess] {
        std::string pending;
        std::string tail;
        char buf[1024];
        bool sawAddress = false;
        auto handleLine = [&](const std::string& rawLine) {
            auto line = trim(rawLine);
            if (line.empty()) return;
            tail += line;
            tail += '\n';
            if (tail.size() > 1024) tail.erase(0, tail.size() - 1024);
            if (sawAddress) return;
            auto address = extractTailcatAddress(line);
            if (address.empty()) return;
            sawAddress = true;
            std::lock_guard lock(mu_);
            if (!stopping_.load(std::memory_order_acquire)) {
                status_.address = address;
                status_.error.clear();
            }
        };
        for (;;) {
            DWORD got = 0;
            if (!ReadFile(readPipe, buf, sizeof(buf), &got, nullptr) || got == 0) break;
            pending.append(buf, got);
            if (pending.size() > 8192) {
                pending.erase(0, pending.size() - 4096);
            }
            for (;;) {
                auto nl = pending.find('\n');
                if (nl == std::string::npos) break;
                handleLine(pending.substr(0, nl));
                pending.erase(0, nl + 1);
            }
        }
        if (!pending.empty()) handleLine(pending);
        CloseHandle(readPipe);
        if (stopping_.load(std::memory_order_acquire)) return;
        DWORD code = 0;
        GetExitCodeProcess(proc, &code);
        std::lock_guard lock(mu_);
        if (stopping_.load(std::memory_order_acquire)) return;
        status_.running = false;
        if (!sawAddress) {
            status_.error = tail.empty()
                ? "tailcat exited before reporting an address (exit code " + std::to_string(code) + ")."
                : tail;
            while (!status_.error.empty() &&
                   (status_.error.back() == '\n' || status_.error.back() == '\r')) {
                status_.error.pop_back();
            }
        } else {
            status_.error = "tailcat exited (exit code " + std::to_string(code) + ").";
        }
    });
}

void Runner::regenerate(const Config& cfg, const std::wstring& configPath) {
    std::lock_guard opLock(opMu_);
    Config target = cfg;
    std::wstring targetPath = configPath;
    if (configLoader_) {
        Config fresh;
        std::wstring freshPath = configPath;
        if (configLoader_(fresh, freshPath)) {
            target = std::move(fresh);
            if (!freshPath.empty()) targetPath = std::move(freshPath);
        }
    }
    stop();
    const std::string keyName = target.key.empty() ? "tailremote" : target.key;
    const std::wstring keyPath = tailcatKeyPath(keyName);
    if (!keyPath.empty()) {
        const DWORD attrs = GetFileAttributesW(keyPath.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && !DeleteFileW(keyPath.c_str())) {
            std::lock_guard lock(mu_);
            status_.enabled = true;
            status_.localPort = isValidLocalPort(target.localPort) ? int(target.localPort)
                                                                : int(Config::kDefaultLocalPort);
            status_.error = "Could not remove tailcat key for regeneration.";
            spec_.clear();
            return;
        }
    }
    start(target, targetPath);
}

void Runner::stop(const std::string& error) {
    std::lock_guard opLock(opMu_);
    stopping_.store(true, std::memory_order_release);
    HANDLE proc = nullptr;
    HANDLE job = nullptr;
    {
        std::lock_guard lock(mu_);
        proc = process_;
        process_ = nullptr;
        job = job_;
        job_ = nullptr;
    }
    if (proc) {
        if (job) TerminateJobObject(job, 0);
        else TerminateProcess(proc, 0);
        WaitForSingleObject(proc, 2000);
    }
    if (reader_.joinable()) reader_.join();
    if (proc) CloseHandle(proc);
    if (job) CloseHandle(job);
    std::lock_guard lock(mu_);
    status_.enabled = false;
    status_.running = false;
    status_.address.clear();
    status_.error = error;
    spec_.clear();
    disconnectedSinceMs_ = 0;
}

void Runner::tick() {
    std::lock_guard opLock(opMu_);
    Config cfg;
    std::wstring path;
    {
        std::lock_guard lock(mu_);
        if (spec_.empty()) {
            disconnectedSinceMs_ = 0;
            return;
        }
        cfg = config_;
        path = configPath_;
    }
    if (derpProxyConnected()) {
        disconnectedSinceMs_ = 0;
        return;
    }
    const uint64_t now = GetTickCount64();
    if (!disconnectedSinceMs_) {
        disconnectedSinceMs_ = now ? now : 1;
        return;
    }
    if (now - disconnectedSinceMs_ < Config::kConnectionLostRestartMs) return;
    if (configLoader_) {
        Config fresh;
        std::wstring freshPath = path;
        if (configLoader_(fresh, freshPath)) {
            cfg = std::move(fresh);
            if (!freshPath.empty()) path = std::move(freshPath);
        }
    }
    stop();
    if (!cfg.enabled) return;
    start(cfg, path);
}

Status Runner::status() const {
    std::lock_guard lock(mu_);
    return status_;
}

} // namespace tailcat
