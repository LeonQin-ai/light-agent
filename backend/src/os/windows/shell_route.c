/* Syntax hints for the shell tool only. Internal process calls, SSH and
 * explicit shell selections have their own interpreter contracts. */
#include "os/windows_shell.h"
#include "os/os_proc.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <ctype.h>
#include <string.h>

static const char *skip_space(const char *p) {
    while (*p != '\n' && isspace((unsigned char)*p)) ++p;
    return p;
}

static const char *identifier_end(const char *p) {
    while (isalnum((unsigned char)*p) || *p == '_') ++p;
    return p;
}

/* A quoted executable can contain spaces. Match the whole basename, never
 * paths or interpreter names appearing in another program's arguments. */
static int executable(const char *p, const char *name) {
    char quote = (*p == '"' || *p == '\'') ? *p++ : 0;
    const char *base = p;
    while (*p && (quote ? *p != quote : !isspace((unsigned char)*p) && !strchr(";|&", *p))) {
        if (*p == '/' || *p == '\\') base = p + 1;
        ++p;
    }
    if (quote && !*p) return 0;
    size_t n = (size_t)(p - base);
    if (n >= 4 && !_strnicmp(p - 4, ".exe", 4)) n -= 4;
    return n == strlen(name) && !_strnicmp(base, name, n);
}

int windows_ps_launcher(const char *command) {
    while (isspace((unsigned char)*command)) ++command;
    return executable(command, "powershell") || executable(command, "pwsh");
}

/* Discover names once, without interpolating any submitted script. Restrict
 * module discovery to the system installation. Cold module analysis on a
 * fresh host can take seconds, so flush the core names before enumeration. */
static INIT_ONCE catalog_once = INIT_ONCE_STATIC_INIT;
static char *ps_names;

static BOOL CALLBACK load_catalog(PINIT_ONCE once, PVOID param, PVOID *context) {
    (void)once; (void)param; (void)context;
    proc_result *r = proc_run_windows_shell_in(
        "-Command \"$env:PSModulePath=$PSHOME+'\\Modules';"
        "Import-Module Microsoft.PowerShell.Management,Microsoft.PowerShell.Utility,CimCmdlets -ErrorAction SilentlyContinue;"
        "(Get-Command -ListImported -CommandType Cmdlet,Function).Name;"
        "[Console]::Out.Flush();"
        "(Get-Command -CommandType Cmdlet,Function -ErrorAction SilentlyContinue).Name\"",
        3000, NULL, WIN_SHELL_POWERSHELL);
    if (r && r->output && r->timed_out) {
        /* A timeout can truncate the final name. Keep complete lines only. */
        char *last = strrchr(r->output, '\n');
        if (last) *last = 0;
        else *r->output = 0;
    }
    if (r && (r->timed_out || !r->exit_code) && r->output && *r->output) {
        ps_names = r->output;
        r->output = NULL;
    }
    proc_result_free(r);
    return TRUE;
}

static int catalog_has(const char *p, size_t len) {
    if (!InitOnceExecuteOnce(&catalog_once, load_catalog, NULL, NULL) || !ps_names)
        return 0;
    for (const char *name = ps_names; *name;) {
        size_t n = strcspn(name, "\r\n");
        if (len == n && !_strnicmp(name, p, len)) return 1;
        name += n;
        name += strspn(name, "\r\n");
    }
    return 0;
}

/* Recognize Verb-Noun at command positions. Mixed-case cmdlets, script
 * blocks and named PowerShell parameters work even on cold/offline hosts.
 * Lowercase dashed programs are ambiguous. Defer catalog lookup until the
 * entire pipeline has been checked for stronger evidence. */
static int cmdlet(const char *p, int lookup, int *ambiguous) {
    const char *dash = identifier_end(p);
    if (dash == p || *dash != '-' || !isalpha((unsigned char)dash[1])) return 0;
    const char *end = identifier_end(dash + 1);
    if (*end && !isspace((unsigned char)*end) && !strchr(";|)}", *end)) return 0;
    const char *arg = skip_space(end);
    if (arg[0] == '-' && arg[1] == '-') return 0;
    if (*arg == '{' || (*arg == '-' && isupper((unsigned char)arg[1]) && isalpha((unsigned char)arg[2])) ||
        (isupper((unsigned char)*p) && isupper((unsigned char)dash[1]))) return 1;
    *ambiguous = 1;
    return lookup && catalog_has(p, (size_t)(end - p));
}

/* Skip one argument, including quoted data and escaped separators. Looking
 * inside a Python program, grep pattern or quoted Bash script would let
 * incidental text select the outer shell. */
static const char *skip_word(const char *p) {
    char quote = 0;
    for (; *p; ++p) {
        if (!quote && (isspace((unsigned char)*p) || strchr(";|&", *p))) break;
        if (*p == '\\' && p[1] && quote != '\'') ++p;
        else if (quote && *p == quote) quote = 0;
        else if (!quote && (*p == '\'' || *p == '"')) quote = *p;
    }
    return p;
}

/* The same control keyword can introduce different grammars. For example,
 * 'for name in ...' is Bash, 'for ($i=...)' is PowerShell, and 'for %i ...'
 * is CMD. Leave incomplete or ambiguous fragments to the default. */
static windows_shell control_syntax(const char *p, size_t n, const char *arg, int lookup, int *ambiguous) {
    if (n == 3 && !_strnicmp(p, "for", n)) {
        if (*arg == '%') return WIN_SHELL_CMD;
        if (!strncmp(arg, "((", 2)) return WIN_SHELL_BASH;
        if (*arg == '(') return WIN_SHELL_POWERSHELL;
        const char *in = skip_space(identifier_end(arg));
        if (!strncmp(in, "in", 2) && isspace((unsigned char)in[2])) return WIN_SHELL_BASH;
    }
    if ((n == 2 && !_strnicmp(p, "if", n)) || (n == 5 && !_strnicmp(p, "while", n))) {
        if (*arg == '[' || !strncmp(arg, "((", 2)) return WIN_SHELL_BASH;
        if (*arg == '(' && (arg[1] == '$' || cmdlet(skip_space(arg + 1), lookup, ambiguous)))
            return WIN_SHELL_POWERSHELL;
    }
    if (n == 7 && !_strnicmp(p, "foreach", n) && *arg == '(') return WIN_SHELL_POWERSHELL;
    return WIN_SHELL_DEFAULT;
}

static windows_shell infer_shell(const char *command, int lookup, int *ambiguous) {
    int head = 1;
    for (const char *p = skip_space(command); *p; p = skip_space(p)) {
        if (*p == '#') {
            if (p == command && p[1] == '!') {
                const char *interp = skip_space(p + 2);
                if (executable(interp, "env")) interp = skip_space(skip_word(interp));
                if (executable(interp, "bash") || executable(interp, "sh")) return WIN_SHELL_BASH;
                if (windows_ps_launcher(interp)) return WIN_SHELL_POWERSHELL;
            }
            p += strcspn(p, "\n");
            continue;
        }
        if (*p == ';' || *p == '\n' || *p == '|') {
            if (*p == '|' && p[1] == '|') return WIN_SHELL_DEFAULT;
            ++p;
            head = 1;
            continue;
        }
        if (*p == '&') {
            if (head && p[1] != '&') return WIN_SHELL_POWERSHELL;
            return WIN_SHELL_DEFAULT;
        }
        if (head) {
            if (executable(p, "bash") || executable(p, "sh")) return WIN_SHELL_BASH;
            if (executable(p, "cmd")) return WIN_SHELL_CMD;
            if (windows_ps_launcher(p)) {
                /* Single-quoted scripts need a POSIX outer shell. With
                 * Windows quoting, protect $variables from Bash expansion. */
                if (*p == '\'') return WIN_SHELL_BASH;
                const char *q = skip_space(skip_word(p));
                while (*q && !strchr(";\n|&\"", *q)) {
                    if (*q == '\'') return WIN_SHELL_BASH;
                    q = skip_space(skip_word(q));
                }
                return WIN_SHELL_CMD;
            }
            const char *end = identifier_end(p);
            const char *arg = skip_space(end);
            windows_shell control = control_syntax(p, (size_t)(end - p), arg, lookup, ambiguous);
            if (control != WIN_SHELL_DEFAULT) return control;
            if ((end != p && *end == '=') || !strncmp(p, "[[", 2) || !strncmp(p, "((", 2))
                return WIN_SHELL_BASH;
            if ((end - p == 3 && !_strnicmp(p, "dir", 3) && *arg == '/' && arg[1] &&
                 (!arg[2] || isspace((unsigned char)arg[2]))) ||
                (end - p == 2 && !_strnicmp(p, "cd", 2) && !_strnicmp(arg, "/d ", 3)) ||
                (end - p == 3 && !_strnicmp(p, "set", 3) && *identifier_end(arg) == '='))
                return WIN_SHELL_CMD;
            if (cmdlet(p, lookup, ambiguous) || (*p == '(' && cmdlet(p + 1, lookup, ambiguous)) ||
                (*p == '[' && *identifier_end(p + 1) == ']'))
                return WIN_SHELL_POWERSHELL;
        }
        if (*p == '$') {
            if (p[1] == '(' || p[1] == '{') return WIN_SHELL_BASH;
            const char *end = identifier_end(p + 1);
            if (!_strnicmp(p, "$env:", 5) ||
                (head && end > p + 1 && (*end == ':' || *end == '.' || *skip_space(end) == '=')))
                return WIN_SHELL_POWERSHELL;
        }
        if (*p == '@' && (p[1] == '(' || p[1] == '{')) return WIN_SHELL_POWERSHELL;
        if (*p == '%' && p[1] != '%' && *identifier_end(p + 1) == '%') return WIN_SHELL_CMD;
        if (*p == '<' && p[1] == '<') return WIN_SHELL_BASH;
        head = 0;
        p = skip_word(p);
    }
    return WIN_SHELL_DEFAULT;
}

windows_shell windows_shell_syntax(const char *command) {
    int ambiguous = 0;
    return infer_shell(command, 0, &ambiguous);
}

windows_shell windows_shell_auto(const char *command) {
    int ambiguous = 0;
    windows_shell route = infer_shell(command, 0, &ambiguous);
    if (route == WIN_SHELL_DEFAULT && ambiguous)
        route = infer_shell(command, 1, &ambiguous);
    return route;
}
