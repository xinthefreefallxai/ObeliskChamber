// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os child processes on Windows: CreateProcessW with one quoted command line. The extra environment variables are set in this
// process around the call and restored afterwards (the child inherits the block), as the tests did with SetEnvironmentVariable. The
// child starts suspended, joins a kill-on-close job object when kill_with_parent is set and gets its affinity before its first
// instruction. capture_stdout: an anonymous pipe is the child's stdout and stderr.
#include <windows.h>

#include <string>

#include "nxrt/os/spawn.h"
#include "win_util.h"

namespace nxrt::os {

struct Process {
    HANDLE proc = nullptr;
    HANDLE job = nullptr;
    HANDLE out = nullptr;
};

namespace {
std::wstring quote(const std::wstring& a) {
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring q = L"\"";
    size_t bs = 0;
    for (wchar_t c : a) {
        if (c == L'\\') { bs++; continue; }
        if (c == L'"') q.append(bs * 2 + 1, L'\\');
        else q.append(bs, L'\\');
        bs = 0;
        q += c;
    }
    q.append(bs * 2, L'\\');
    q += L'"';
    return q;
}
}  // namespace

Process* process_spawn(const SpawnDesc& d) {
    std::wstring cmd = quote(win::widen(d.exe));
    for (const std::string& a : d.args) cmd += L" " + quote(win::widen(a));
    // environment: remember the old values, apply, restore after CreateProcess
    struct Saved { std::wstring name, value; bool had; };
    std::vector<Saved> saved;
    auto remember = [&](const std::string& n) {
        Saved s{win::widen(n), {}, false};
        DWORD len = GetEnvironmentVariableW(s.name.c_str(), nullptr, 0);
        if (len) {
            s.value.resize(len);
            s.value.resize(GetEnvironmentVariableW(s.name.c_str(), s.value.data(), len));
            s.had = true;
        }
        saved.push_back(std::move(s));
    };
    for (const auto& kv : d.env) { remember(kv.first); SetEnvironmentVariableW(win::widen(kv.first).c_str(), win::widen(kv.second).c_str()); }
    for (const std::string& n : d.env_unset) { remember(n); SetEnvironmentVariableW(win::widen(n).c_str(), nullptr); }

    STARTUPINFOW si{};
    si.cb = sizeof si;
    HANDLE rd = nullptr, wr = nullptr;
    if (d.capture_stdout) {
        SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
        if (CreatePipe(&rd, &wr, &sa, 0)) {
            SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
            si.dwFlags |= STARTF_USESTDHANDLES;
            si.hStdOutput = si.hStdError = wr;
            si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        }
    }
    PROCESS_INFORMATION pi{};
    const std::wstring cwd = win::widen(d.cwd);
    const BOOL ok = CreateProcessW(win::widen(d.exe).c_str(), cmd.data(), nullptr, nullptr, wr != nullptr, CREATE_SUSPENDED | CREATE_NO_WINDOW | NORMAL_PRIORITY_CLASS,
                                   nullptr, cwd.empty() ? nullptr : cwd.c_str(), &si, &pi);
    for (auto it = saved.rbegin(); it != saved.rend(); ++it) SetEnvironmentVariableW(it->name.c_str(), it->had ? it->value.c_str() : nullptr);
    if (wr) CloseHandle(wr);
    if (!ok) {
        if (rd) CloseHandle(rd);
        return nullptr;
    }
    Process* p = new Process;
    p->proc = pi.hProcess;
    p->out = rd;
    if (d.kill_with_parent) {
        p->job = CreateJobObjectW(nullptr, nullptr);
        if (p->job) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim{};
            lim.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(p->job, JobObjectExtendedLimitInformation, &lim, sizeof lim);
            AssignProcessToJobObject(p->job, pi.hProcess);
        }
    }
    if (d.affinity_mask) SetProcessAffinityMask(pi.hProcess, static_cast<DWORD_PTR>(d.affinity_mask));
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    return p;
}

bool process_wait(Process* p, uint32_t timeout_ms, int* exit_code) {
    if (WaitForSingleObject(p->proc, timeout_ms == UINT32_MAX ? INFINITE : timeout_ms) != WAIT_OBJECT_0) return false;
    DWORD code = 0;
    GetExitCodeProcess(p->proc, &code);
    if (exit_code) *exit_code = static_cast<int>(code);
    return true;
}

void process_kill(Process* p) {
    TerminateProcess(p->proc, 1);
    WaitForSingleObject(p->proc, INFINITE);
}

std::string process_read_output(Process* p, uint32_t timeout_ms) {
    std::string out;
    if (!p->out) return out;
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(p->out, nullptr, 0, nullptr, &avail, nullptr)) break;      // the write end is closed: the child is gone
        if (avail) {
            char buf[4096];
            DWORD n = 0;
            if (!ReadFile(p->out, buf, sizeof buf, &n, nullptr) || !n) break;
            out.append(buf, n);
        } else {
            if (GetTickCount64() >= deadline) break;
            Sleep(1);
        }
    }
    return out;
}

void process_close(Process* p) {
    if (!p) return;
    if (p->job) CloseHandle(p->job);       // KILL_ON_JOB_CLOSE ends a running child
    if (p->out) CloseHandle(p->out);
    CloseHandle(p->proc);
    delete p;
}

}  // namespace nxrt::os
