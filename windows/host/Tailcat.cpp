#include "Tailcat.h"
#include "WinFs.h"
#include <shlobj.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cwchar>
#include <vector>

namespace tv {
namespace {

std::wstring utf8ToWide(const std::string& value) {
    if (value.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, value.data(), int(value.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.data(), int(value.size()), out.data(), n);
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
    return fs::join(fs::join(out, L"tailcat"), L"keys");
}

bool hasPathSeparator(const std::string& value) {
    return value.find('/') != std::string::npos || value.find('\\') != std::string::npos;
}

std::wstring tailcatKeyPath(const std::string& key) {
    if (hasPathSeparator(key)) return fs::normalize(utf8ToWide(key));
    auto dir = tailcatKeysDir();
    if (dir.empty()) return {};
    return fs::join(dir, utf8ToWide(key) + L".private.json");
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
    if (!path.empty() && fs::isRegularFile(path)) return true;
    std::string genErr;
    if (!runTailcatGenkey(exe, key, &genErr)) {
        if (!path.empty() && fs::isRegularFile(path)) return true;
        if (err) *err = genErr;
        return false;
    }
    if (!path.empty() && !fs::isRegularFile(path)) {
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

TailcatRunner::~TailcatRunner() {
    stop();
}

void TailcatRunner::start(const TailcatConfig& cfg) {
    const int localPort = isValidTailcatLocalPort(cfg.localPort) ? int(cfg.localPort)
                                                                 : int(TailcatConfig::kDefaultLocalPort);
    constexpr const wchar_t* kLocalDerpMapUrl = L"http://127.0.0.1:17581/derpmap.json";
    const std::wstring exe = findTailcatExecutable(cfg, hostConfigPath());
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
        status_ = TailcatStatus{};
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

    std::wstring commandLine = quoteArg(exe) + L" serve";
    commandLine += L" --key " + quoteArg(utf8ToWide(keyName));
    commandLine += L" --derpmap-url " + quoteArg(kLocalDerpMapUrl);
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
                                   CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                                   envBlock.data(), nullptr, &si, &pi);
    CloseHandle(writePipe);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) {
        CloseHandle(readPipe);
        const DWORD err = GetLastError();
        std::lock_guard lock(mu_);
        status_.error = "Could not start tailcat (error " + std::to_string(err) + ").";
        spec_.clear();
        return;
    }
    CloseHandle(pi.hThread);

    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info))) {
            AssignProcessToJobObject(job, pi.hProcess);
        }
    }
    {
        std::lock_guard lock(mu_);
        process_ = pi.hProcess;
        job_ = job;
        status_.running = true;
        spec_ = spec;
    }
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

void TailcatRunner::stop(const std::string& error) {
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
        TerminateProcess(proc, 0);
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
}

TailcatStatus TailcatRunner::status() const {
    std::lock_guard lock(mu_);
    return status_;
}

} // namespace tv
