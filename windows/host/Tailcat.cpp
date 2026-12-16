#include "Tailcat.h"
#include "WinFs.h"
#include <algorithm>
#include <cctype>
#include <cstdio>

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
    constexpr int kServePort = 17581;
    const std::wstring exe = findTailcatExecutable(cfg, hostConfigPath());
    std::string spec = wideToUtf8(exe) + "|" + cfg.derpMapUrl + "|" + cfg.key;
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
        status_.executable = wideToUtf8(exe);
        status_.derpMapUrl = cfg.derpMapUrl;
    }
    if (exe.empty()) {
        std::lock_guard lock(mu_);
        status_.error = "tailcat executable not found. Install tailcat or set tailcat.executable in settings.json.";
        spec_.clear();
        return;
    }

    std::wstring commandLine = quoteArg(exe) + L" serve";
    if (!cfg.derpMapUrl.empty()) {
        commandLine += L" " + quoteArg(L"--derpmap-url=" + utf8ToWide(cfg.derpMapUrl));
    }
    if (!cfg.key.empty()) {
        commandLine += L" " + quoteArg(L"--key=" + utf8ToWide(cfg.key));
    }
    if (!cfg.allow.empty()) {
        std::string allowList;
        for (const auto& item : cfg.allow) {
            if (!allowList.empty()) allowList += ",";
            allowList += item;
        }
        commandLine += L" " + quoteArg(L"--allow=" + utf8ToWide(allowList));
    }
    std::wstring mapping = std::to_wstring(kServePort) + L":127.0.0.1:" + std::to_wstring(kServePort);
    commandLine += L" " + quoteArg(mapping);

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
    const BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                   nullptr, nullptr, &si, &pi);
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
    status_.running = false;
    status_.address.clear();
    if (!error.empty()) status_.error = error;
    spec_.clear();
}

TailcatStatus TailcatRunner::status() const {
    std::lock_guard lock(mu_);
    return status_;
}

} // namespace tv
