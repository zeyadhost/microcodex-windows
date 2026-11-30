// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

// Runs a command and writes its peak resident set size, in KiB, to
// RESULT_FILE. It exits with the command's status.
//
// On POSIX wait4 covers the command and every child it waited for. On Windows
// the command is assigned to a job object and the job's peak memory is used.
//
// Usage: peak-rss RESULT_FILE COMMAND [ARG...]

#ifndef _WIN32
#define _DEFAULT_SOURCE  // wait4() on glibc; must precede all libc headers
#endif

#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>

static char *quote_argument(const char *argument, char *output, size_t capacity) {
    size_t used = 0;
    output[used++] = '"';
    size_t slashes = 0;
    for (const char *cursor = argument; ; ++cursor) {
        if (*cursor == '\\') {
            ++slashes;
            continue;
        }
        const int end = *cursor == '\0';
        if (end || *cursor == '"') {
            while (slashes--) {
                if (used + 2 >= capacity) return NULL;
                output[used++] = '\\';
                output[used++] = '\\';
            }
            if (!end && *cursor == '"' && used + 2 < capacity) output[used++] = '\\';
        }
        slashes = 0;
        if (end) break;
        if (used + 2 >= capacity) return NULL;
        output[used++] = *cursor;
    }
    if (used + 2 >= capacity) return NULL;
    output[used++] = '"';
    output[used] = '\0';
    return output;
}

int main(int argc, char *argv[]) {
    if (argc < 3) {
        fputs("usage: peak-rss RESULT_FILE COMMAND [ARG...]\n", stderr);
        return 2;
    }

    // 32767 is the Windows command-line length limit. Arguments are quoted so
    // prompts containing spaces survive CreateProcess's single-string interface.
    char command_line[32768];
    size_t used = 0;
    for (int index = 2; index < argc; ++index) {
        char quoted[4096];
        if (quote_argument(argv[index], quoted, sizeof(quoted)) == NULL ||
            used + strlen(quoted) + 2 >= sizeof(command_line)) {
            fputs("peak-rss: command line is too long\n", stderr);
            return 2;
        }
        if (index != 2) command_line[used++] = ' ';
        strcpy(command_line + used, quoted);
        used += strlen(quoted);
    }
    command_line[used] = '\0';

    HANDLE job = CreateJobObjectA(NULL, NULL);
    if (job == NULL) {
        fputs("peak-rss: CreateJobObject failed\n", stderr);
        return 2;
    }

    STARTUPINFOA startup;
    PROCESS_INFORMATION process;
    ZeroMemory(&startup, sizeof(startup));
    startup.cb = sizeof(startup);
    ZeroMemory(&process, sizeof(process));
    if (!CreateProcessA(NULL, command_line, NULL, NULL, TRUE, CREATE_SUSPENDED, NULL, NULL, &startup, &process)) {
        fprintf(stderr, "peak-rss: CreateProcess failed: %lu\n", GetLastError());
        CloseHandle(job);
        return 2;
    }
    if (!AssignProcessToJobObject(job, process.hProcess)) {
        fputs("peak-rss: AssignProcessToJobObject failed\n", stderr);
        TerminateProcess(process.hProcess, 2);
    }
    ResumeThread(process.hThread);
    WaitForSingleObject(process.hProcess, INFINITE);

    DWORD status = 1;
    GetExitCodeProcess(process.hProcess, &status);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION information;
    ZeroMemory(&information, sizeof(information));
    unsigned long peak_kib = 0;
    if (QueryInformationJobObject(job, JobObjectExtendedLimitInformation, &information, sizeof(information), NULL)) {
        peak_kib = (unsigned long)(information.PeakJobMemoryUsed / 1024);
    }

    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    CloseHandle(job);

    FILE *result = fopen(argv[1], "w");
    if (result == NULL || fprintf(result, "%lu\n", peak_kib) < 0 || fclose(result) != 0) {
        perror("peak-rss: cannot write the result");
        return 2;
    }
    return (int)status;
}

#else
#include <errno.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

int main(int argc, char *argv[]) {
    if (argc < 3) {
        fputs("usage: peak-rss RESULT_FILE COMMAND [ARG...]\n", stderr);
        return 2;
    }

    const pid_t pid = fork();
    if (pid == -1) {
        perror("peak-rss: fork");
        return 2;
    }
    if (pid == 0) {
        execvp(argv[2], &argv[2]);
        perror("peak-rss: exec");
        _exit(127);
    }

    int status = 0;
    struct rusage usage;
    while (wait4(pid, &status, 0, &usage) == -1) {
        if (errno != EINTR) {
            perror("peak-rss: wait4");
            return 2;
        }
    }

#ifdef __APPLE__
    const long peak_kib = usage.ru_maxrss / 1024;  // bytes on macOS
#else
    const long peak_kib = usage.ru_maxrss;  // KiB on Linux
#endif
    FILE *result = fopen(argv[1], "w");
    if (result == NULL || fprintf(result, "%ld\n", peak_kib) < 0 || fclose(result) != 0) {
        perror("peak-rss: cannot write the result");
        return 2;
    }

    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 128 + WTERMSIG(status);
}
#endif
