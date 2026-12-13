#pragma once
#include "os/os_proc.h"

typedef enum {
    WIN_SHELL_DEFAULT, /* configured shell, otherwise Git Bash or cmd.exe */
    WIN_SHELL_BASH,
    WIN_SHELL_POWERSHELL,
    WIN_SHELL_CMD
} windows_shell;

/* Resolve a single outer interpreter without running or changing the command. */
windows_shell windows_shell_syntax(const char *command); /* no discovery or subprocesses */
windows_shell windows_shell_auto(const char *command);
int windows_ps_launcher(const char *command);

/* PowerShell accepts only internally prepared arguments here (encoded raw
 * scripts or the fixed catalog query). Other modes receive the full command. */
proc_result *proc_run_windows_shell_in(const char *cmd, int timeout_ms, const char *cwd, windows_shell mode);
