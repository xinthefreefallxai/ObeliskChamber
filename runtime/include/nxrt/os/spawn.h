// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os child processes: start an executable with arguments, extra environment variables, a working directory and an optional CPU
// affinity, wait for it with a timeout, kill it. Windows: CreateProcess (arguments quoted into one command line, the environment set in
// this process around the call and restored, suspended while the affinity is applied), a job object for kill_with_parent; POSIX:
// fork + execve with the environment built beforehand (prctl(PR_SET_PDEATHSIG) for kill_with_parent: it fires when the spawning thread
// ends, so spawn from a thread that outlives the child).
#pragma once
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace nxrt::os {

struct SpawnDesc {
    std::string exe;                                         // UTF-8 path of the executable
    std::vector<std::string> args;                           // argv[1..]
    std::vector<std::pair<std::string, std::string>> env;    // set in the child on top of the inherited environment
    std::vector<std::string> env_unset;                      // removed from the child's environment
    std::string cwd;                                         // empty: inherit
    uint64_t affinity_mask = 0;                              // nonzero: logical CPUs the child may run on (bit n = CPU n), from its first instruction
    bool kill_with_parent = false;                           // process_close (and, on Windows, the end of this process) kills a running child
    bool capture_stdout = false;                             // the child's stdout and stderr go to a pipe read with process_read_output
};
struct Process;                                              // opaque handle, freed by process_close

Process* process_spawn(const SpawnDesc& desc);               // nullptr on failure
// Waits for the child to end: true with its exit code (a child killed by a signal reports 128 + signal), false on timeout.
bool process_wait(Process*, uint32_t timeout_ms, int* exit_code);
void process_kill(Process*);                                 // forceful, the child's exit code becomes 1 (POSIX: killed by SIGKILL)
// capture_stdout: everything the child wrote so far (drains the pipe; blocks until the child ends or `timeout_ms` passed since the call).
std::string process_read_output(Process*, uint32_t timeout_ms);
void process_close(Process*);                                // frees the handle; kills a running child spawned with kill_with_parent

}  // namespace nxrt::os
