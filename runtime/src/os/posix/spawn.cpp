// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os child processes on Linux: fork + execve. Everything the child needs (argv, envp, cwd, the pipe) is prepared before the fork, so
// the child runs only async-signal-safe calls (dup2, chdir, sched_setaffinity, prctl, execve, _exit). A failed exec reports 127.
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>

#include "nxrt/os/spawn.h"
#include "nxrt/os/time.h"

extern char** environ;

namespace nxrt::os {

struct Process {
    pid_t pid = -1;
    int out_fd = -1;            // read end of the capture pipe, -1 without capture
    bool kill_on_close = false;
    bool reaped = false;
    int status = 0;
};

namespace {
bool env_name_is(const char* entry, const std::string& name) {
    return std::strncmp(entry, name.c_str(), name.size()) == 0 && entry[name.size()] == '=';
}
// waitpid with a deadline: WNOHANG polling, 1 ms apart (a child ends rarely enough that this costs nothing)
bool reap(Process* p, uint32_t timeout_ms) {
    if (p->reaped) return true;
    const uint64_t freq = time_frequency();
    const uint64_t deadline = time_ticks() + static_cast<uint64_t>(timeout_ms) * freq / 1000;
    for (;;) {
        int st = 0;
        pid_t r = waitpid(p->pid, &st, WNOHANG);
        if (r == p->pid) {
            p->reaped = true;
            p->status = st;
            return true;
        }
        if (r < 0 && errno != EINTR) {
            p->reaped = true;       // not our child any more: report a failed exit
            p->status = 127 << 8;
            return true;
        }
        if (timeout_ms != UINT32_MAX && time_ticks() >= deadline) return false;
        sleep_for_ms(1);
    }
}
}  // namespace

Process* process_spawn(const SpawnDesc& d) {
    std::vector<std::string> argv_s;
    argv_s.push_back(d.exe);
    argv_s.insert(argv_s.end(), d.args.begin(), d.args.end());
    std::vector<char*> argv;
    for (std::string& a : argv_s) argv.push_back(a.data());
    argv.push_back(nullptr);
    std::vector<std::string> env_s;
    for (char** e = environ; e && *e; e++) {
        bool drop = false;
        for (const std::string& n : d.env_unset) drop = drop || env_name_is(*e, n);
        for (const auto& kv : d.env) drop = drop || env_name_is(*e, kv.first);
        if (!drop) env_s.emplace_back(*e);
    }
    for (const auto& kv : d.env) env_s.push_back(kv.first + "=" + kv.second);
    std::vector<char*> envp;
    for (std::string& e : env_s) envp.push_back(e.data());
    envp.push_back(nullptr);

    int pipefd[2] = {-1, -1};
    if (d.capture_stdout && pipe2(pipefd, O_CLOEXEC) != 0) return nullptr;
    int errpipe[2];       // the child writes errno here when exec fails; closed by a successful exec
    if (pipe2(errpipe, O_CLOEXEC) != 0) {
        if (pipefd[0] >= 0) { close(pipefd[0]); close(pipefd[1]); }
        return nullptr;
    }
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int i = 0; i < 64; i++)
        if (d.affinity_mask >> i & 1) CPU_SET(i, &set);
    const pid_t parent = getpid();
    const pid_t pid = fork();
    if (pid < 0) {
        close(errpipe[0]); close(errpipe[1]);
        if (pipefd[0] >= 0) { close(pipefd[0]); close(pipefd[1]); }
        return nullptr;
    }
    if (pid == 0) {
        if (d.kill_with_parent) {
            prctl(PR_SET_PDEATHSIG, SIGKILL);
            if (getppid() != parent) _exit(127);       // the parent ended between fork and prctl
        }
        if (pipefd[1] >= 0) { dup2(pipefd[1], 1); dup2(pipefd[1], 2); }
        if (d.affinity_mask) sched_setaffinity(0, sizeof set, &set);
        if (!d.cwd.empty() && chdir(d.cwd.c_str()) != 0) { int e = errno; (void)!write(errpipe[1], &e, sizeof e); _exit(127); }
        execve(d.exe.c_str(), argv.data(), envp.data());
        int e = errno;
        (void)!write(errpipe[1], &e, sizeof e);
        _exit(127);
    }
    close(errpipe[1]);
    if (pipefd[1] >= 0) close(pipefd[1]);
    int e = 0;
    ssize_t n;
    do { n = read(errpipe[0], &e, sizeof e); } while (n < 0 && errno == EINTR);
    close(errpipe[0]);
    if (n > 0) {                                        // exec (or chdir) failed
        waitpid(pid, nullptr, 0);
        if (pipefd[0] >= 0) close(pipefd[0]);
        return nullptr;
    }
    Process* p = new Process;
    p->pid = pid;
    p->out_fd = pipefd[0];
    p->kill_on_close = d.kill_with_parent;
    return p;
}

bool process_wait(Process* p, uint32_t timeout_ms, int* exit_code) {
    if (!reap(p, timeout_ms)) return false;
    if (exit_code) *exit_code = WIFEXITED(p->status) ? WEXITSTATUS(p->status) : WIFSIGNALED(p->status) ? 128 + WTERMSIG(p->status) : 1;
    return true;
}

void process_kill(Process* p) {
    if (!p->reaped) kill(p->pid, SIGKILL);
    reap(p, UINT32_MAX);
}

std::string process_read_output(Process* p, uint32_t timeout_ms) {
    std::string out;
    if (p->out_fd < 0) return out;
    const uint64_t deadline = time_ticks() + static_cast<uint64_t>(timeout_ms) * time_frequency() / 1000;
    for (;;) {
        const uint64_t now = time_ticks();
        const int left = now >= deadline ? 0 : static_cast<int>((deadline - now) * 1000 / time_frequency());
        pollfd pf{p->out_fd, POLLIN, 0};
        const int r = poll(&pf, 1, left);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;                               // timeout
        char buf[4096];
        const ssize_t n = read(p->out_fd, buf, sizeof buf);
        if (n <= 0) break;                               // EOF: the child (and every holder of the pipe) is gone
        out.append(buf, static_cast<size_t>(n));
    }
    return out;
}

void process_close(Process* p) {
    if (!p) return;
    if (!p->reaped && p->kill_on_close) {
        kill(p->pid, SIGKILL);
        reap(p, UINT32_MAX);
    }
    if (p->out_fd >= 0) close(p->out_fd);
    delete p;
}

}  // namespace nxrt::os
