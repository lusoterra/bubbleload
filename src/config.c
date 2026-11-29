#include "config.h"

#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_INCLUDE_DEPTH 8

enum dkind {
    D_INCLUDE,
    D_EXEC,
    D_RAW,
    D_DIE_WITH_PARENT,
    D_UNSHARE_ALL,
    D_SHARE_NET,
    D_NEW_SESSION,
    D_HOSTNAME,
    D_RO_BIND,
    D_RO_BIND_TRY,
    D_BIND,
    D_BIND_TRY,
    D_SYMLINK,
    D_DIR,
    D_TMPFS,
    D_PROC,
    D_DEV,
    D_CHDIR,
    D_SETENV,
    D_UNSETENV,
    D_MASK,
    D_MKDIR,
    D_HOST_SYMLINK,
    D_RESOLV_CONF,
    D_PROJECT,
    D_CWD,
    D_EXTRA_BINDS,
    D_WAYLAND,
    D_DBUS_SESSION,
    D_AUDIO,
    D_GPU,
    D_DESKTOP
};

struct dspec {
    const char *name;
    enum dkind kind;
    int min_args;
    int max_args; /* -1: unlimited */
};

/* Table ordered by name for readability only; lookup is linear (tiny). */
static const struct dspec specs[] = {
    { "audio",           D_AUDIO,             0,  0 },
    { "bind",            D_BIND,              1,  2 },
    { "bind-try",        D_BIND_TRY,          1,  2 },
    { "chdir",           D_CHDIR,             1,  1 },
    { "cwd",             D_CWD,               0,  0 },
    { "dbus-session",    D_DBUS_SESSION,      0,  0 },
    { "desktop",         D_DESKTOP,           0,  0 },
    { "dev",             D_DEV,               1,  1 },
    { "die-with-parent", D_DIE_WITH_PARENT,   0,  0 },
    { "dir",             D_DIR,               1,  1 },
    { "exec",            D_EXEC,              1, -1 },
    { "extra-binds",     D_EXTRA_BINDS,       0,  0 },
    { "gpu",             D_GPU,               0,  0 },
    { "host-symlink",    D_HOST_SYMLINK,      2,  2 },
    { "hostname",        D_HOSTNAME,          1,  1 },
    { "include",         D_INCLUDE,           1,  1 },
    { "mask",            D_MASK,              1,  1 },
    { "mkdir",           D_MKDIR,             1,  2 },
    { "new-session",     D_NEW_SESSION,       0,  0 },
    { "proc",            D_PROC,              1,  1 },
    { "project",         D_PROJECT,           0,  0 },
    { "raw",             D_RAW,               1, -1 },
    { "resolv-conf",     D_RESOLV_CONF,       0,  0 },
    { "ro-bind",         D_RO_BIND,           1,  2 },
    { "ro-bind-try",     D_RO_BIND_TRY,       1,  2 },
    { "setenv",          D_SETENV,            2,  2 },
    { "share-net",       D_SHARE_NET,         0,  0 },
    { "symlink",         D_SYMLINK,           2,  2 },
    { "tmpfs",           D_TMPFS,             1,  1 },
    { "unshare-all",     D_UNSHARE_ALL,       0,  0 },
    { "unsetenv",        D_UNSETENV,          1,  1 },
    { "wayland",         D_WAYLAND,           0,  0 },
};

struct directive {
    enum dkind kind;
    struct strvec args; /* already expanded */
    char *file;
    int line;
};

struct loader {
    struct bl_emit *emit;
    const struct bl_ctx *ctx;
    const char *dir;
    struct directive *list;
    size_t len;
    size_t cap;
    struct strvec stack; /* canonical paths currently being parsed */
};

/* ---------------------------------------------------------------- buffers */

struct buf {
    char *p;
    size_t len;
    size_t cap;
};

static void buf_init(struct buf *b)
{
    b->p = NULL;
    b->len = 0;
    b->cap = 0;
}

static void buf_putn(struct buf *b, const char *s, size_t n)
{
    if (b->len + n + 1u > b->cap) {
        size_t ncap = b->cap ? b->cap : 32u;

        while (ncap < b->len + n + 1u) {
            if (ncap > ((size_t)-1) / 2u) {
                die("token too long");
            }
            ncap *= 2u;
        }
        b->p = xrealloc(b->p, ncap);
        b->cap = ncap;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}

static void buf_puts(struct buf *b, const char *s)
{
    buf_putn(b, s, strlen(s));
}

static char *buf_take(struct buf *b)
{
    char *p;

    if (b->p == NULL) {
        p = xstrdup("");
    } else {
        p = b->p;
    }
    buf_init(b);
    return p;
}

/* ------------------------------------------------------------- tokenizer */

static int is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' ||
           c == '\v';
}

static int ident_start(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static int ident_char(char c)
{
    return ident_start(c) || (c >= '0' && c <= '9');
}

/* Split a line into tokens.  Double quotes group a token, a backslash inside
 * double quotes escapes the next character, '#' at the start of a token
 * starts a comment. */
static void tokenize(const char *line, const char *file, int lineno,
                     struct strvec *out)
{
    const char *p = line;

    for (;;) {
        struct buf b;
        int in_quotes = 0;

        while (is_space(*p)) {
            p++;
        }
        if (*p == '\0' || *p == '#') {
            break;
        }
        buf_init(&b);
        while (*p != '\0') {
            if (in_quotes) {
                if (*p == '"') {
                    in_quotes = 0;
                    p++;
                } else if (*p == '\\') {
                    p++;
                    if (*p == '\0') {
                        die("%s:%d: unterminated double quote", file, lineno);
                    }
                    buf_putn(&b, p, 1u);
                    p++;
                } else {
                    buf_putn(&b, p, 1u);
                    p++;
                }
                continue;
            }
            if (*p == '"') {
                in_quotes = 1;
                p++;
                continue;
            }
            if (is_space(*p)) {
                break;
            }
            buf_putn(&b, p, 1u);
            p++;
        }
        if (in_quotes) {
            die("%s:%d: unterminated double quote", file, lineno);
        }
        strvec_push_owned(out, buf_take(&b));
        if (*p == '\0') {
            break;
        }
    }
}

/* -------------------------------------------------------------- expansion */

/* Returns 1 and sets *out when the variable is known and set, 2 when it is
 * known but unset, 0 when it is unknown. */
static int lookup_var(const struct bl_ctx *ctx, const char *name, size_t len,
                      const char **out)
{
    static char uidbuf[32];

    if (len == 4u && memcmp(name, "HOME", 4u) == 0) {
        *out = ctx->home;
        return 1;
    }
    if (len == 7u && memcmp(name, "PROJECT", 7u) == 0) {
        if (ctx->project == NULL) {
            return 2;
        }
        *out = ctx->project;
        return 1;
    }
    if (len == 3u && memcmp(name, "PWD", 3u) == 0) {
        *out = ctx->pwd;
        return 1;
    }
    if (len == 15u && memcmp(name, "XDG_RUNTIME_DIR", 15u) == 0) {
        const char *v = getenv("XDG_RUNTIME_DIR");

        if (v == NULL || v[0] == '\0') {
            return 2;
        }
        *out = v;
        return 1;
    }
    if (len == 3u && memcmp(name, "UID", 3u) == 0) {
        snprintf(uidbuf, sizeof uidbuf, "%ld", (long)getuid());
        *out = uidbuf;
        return 1;
    }
    return 0;
}

/* Expand $VAR and ${VAR}, then a leading "~". */
static char *expand_token(const struct bl_ctx *ctx, const char *tok,
                          const char *file, int lineno)
{
    struct buf b;
    const char *p = tok;

    buf_init(&b);
    if (tok[0] == '~') {
        if (tok[1] != '\0' && tok[1] != '/') {
            die("%s:%d: unsupported ~user expansion: %s", file, lineno, tok);
        }
        buf_puts(&b, ctx->home);
        p = tok + 1;
    }
    while (*p != '\0') {
        const char *name;
        size_t namelen;
        const char *value = NULL;
        int known;

        if (*p != '$') {
            buf_putn(&b, p, 1u);
            p++;
            continue;
        }
        if (p[1] == '{') {
            const char *close = strchr(p + 2, '}');

            if (close == NULL) {
                die("%s:%d: unterminated ${...}", file, lineno);
            }
            name = p + 2;
            namelen = (size_t)(close - name);
            p = close + 1;
        } else if (ident_start(p[1])) {
            name = p + 1;
            namelen = 0;
            while (ident_char(name[namelen])) {
                namelen++;
            }
            p = name + namelen;
        } else {
            buf_putn(&b, p, 1u);
            p++;
            continue;
        }
        if (namelen == 0u || !ident_start(name[0])) {
            die("%s:%d: invalid variable name in ${...}", file, lineno);
        }
        known = lookup_var(ctx, name, namelen, &value);
        if (known == 0) {
            die("%s:%d: unknown variable $%.*s", file, lineno, (int)namelen,
                name);
        }
        if (known == 2) {
            die("%s:%d: $%.*s is not set", file, lineno, (int)namelen, name);
        }
        buf_puts(&b, value);
    }
    return buf_take(&b);
}

/* ---------------------------------------------------------------- parsing */

static const struct dspec *lookup_spec(const char *name)
{
    size_t i;

    for (i = 0; i < sizeof specs / sizeof specs[0]; i++) {
        if (strcmp(specs[i].name, name) == 0) {
            return &specs[i];
        }
    }
    return NULL;
}

static void list_push(struct loader *ld, const struct directive *d)
{
    if (ld->len == ld->cap) {
        size_t ncap = ld->cap ? ld->cap * 2u : 16u;

        if (ncap < ld->cap) {
            die("too many directives");
        }
        ld->list = xrealloc(ld->list, ncap * sizeof *ld->list);
        ld->cap = ncap;
    }
    ld->list[ld->len++] = *d;
}

static void arity_error(const struct dspec *spec, const char *file, int lineno,
                        size_t got)
{
    if (spec->max_args < 0) {
        die("%s:%d: '%s' takes at least %d argument(s), got %zu", file, lineno,
            spec->name, spec->min_args, got);
    }
    if (spec->min_args == spec->max_args) {
        die("%s:%d: '%s' takes exactly %d argument(s), got %zu", file, lineno,
            spec->name, spec->min_args, got);
    }
    die("%s:%d: '%s' takes %d to %d arguments, got %zu", file, lineno,
        spec->name, spec->min_args, spec->max_args, got);
}

static char *include_chain(const struct strvec *stack, const char *path)
{
    struct buf b;
    size_t i;

    buf_init(&b);
    for (i = 0; i < stack->len; i++) {
        buf_puts(&b, stack->v[i]);
        buf_puts(&b, " -> ");
    }
    buf_puts(&b, path);
    return buf_take(&b);
}

static void parse_file(struct loader *ld, const char *path, int depth)
{
    FILE *f;
    char *line = NULL;
    size_t linecap = 0;
    ssize_t got;
    int lineno = 0;
    char *canon;
    size_t i;

    if (depth > MAX_INCLUDE_DEPTH) {
        die("%s: include depth limit (%d) exceeded", path, MAX_INCLUDE_DEPTH);
    }
    canon = realpath(path, NULL);
    if (canon == NULL) {
        die("%s: %s", path, strerror(errno));
    }
    for (i = 0; i < ld->stack.len; i++) {
        if (strcmp(ld->stack.v[i], canon) == 0) {
            char *chain = include_chain(&ld->stack, canon);

            die("include cycle detected: %s", chain);
        }
    }
    check_secure_file(path);
    f = fopen(path, "r");
    if (f == NULL) {
        die("%s: %s", path, strerror(errno));
    }
    strvec_push_owned(&ld->stack, canon);

    while ((got = getline(&line, &linecap, f)) != -1) {
        struct strvec toks;
        const struct dspec *spec;
        size_t nargs;

        lineno++;
        strvec_init(&toks);
        tokenize(line, path, lineno, &toks);
        if (toks.len == 0u) {
            strvec_free(&toks);
            continue;
        }
        spec = lookup_spec(toks.v[0]);
        if (spec == NULL) {
            die("%s:%d: unknown directive '%s'", path, lineno, toks.v[0]);
        }
        nargs = toks.len - 1u;
        if (nargs < (size_t)spec->min_args ||
            (spec->max_args >= 0 && nargs > (size_t)spec->max_args)) {
            arity_error(spec, path, lineno, nargs);
        }
        if (spec->kind == D_INCLUDE) {
            char *name = expand_token(ld->ctx, toks.v[1], path, lineno);
            char *ipath;

            if (!valid_name(name)) {
                die("%s:%d: invalid include name '%s'", path, lineno, name);
            }
            ipath = join_path(ld->dir, name, ".conf");
            parse_file(ld, ipath, depth + 1);
            free(ipath);
            free(name);
        } else {
            struct directive d;
            size_t a;

            d.kind = spec->kind;
            d.file = xstrdup(path);
            d.line = lineno;
            strvec_init(&d.args);
            for (a = 1u; a < toks.len; a++) {
                strvec_push_owned(&d.args,
                                  expand_token(ld->ctx, toks.v[a], path,
                                               lineno));
            }
            list_push(ld, &d);
        }
        strvec_free(&toks);
    }
    if (ferror(f)) {
        die("%s: read error: %s", path, strerror(errno));
    }
    fclose(f);
    free(line);
    free(ld->stack.v[--ld->stack.len]);
}

/* --------------------------------------------------------------- emission */

void bl_group(struct bl_emit *e)
{
    sizevec_push(&e->groups, e->argv.len);
}

void bl_arg(struct bl_emit *e, const char *arg)
{
    strvec_push(&e->argv, arg);
}

static void emit_bind(struct bl_emit *e, const char *flag,
                      const struct directive *d)
{
    bl_group(e);
    bl_arg(e, flag);
    bl_arg(e, d->args.v[0]);
    bl_arg(e, d->args.len > 1u ? d->args.v[1] : d->args.v[0]);
}

static void emit_extra_binds(struct bl_emit *e, const struct bl_ctx *ctx)
{
    size_t i;

    for (i = 0; i < ctx->ro->len; i++) {
        bl_group(e);
        bl_arg(e, "--ro-bind");
        bl_arg(e, ctx->ro->v[i]);
        bl_arg(e, ctx->ro->v[i]);
    }
    for (i = 0; i < ctx->rw->len; i++) {
        bl_group(e);
        bl_arg(e, "--bind");
        bl_arg(e, ctx->rw->v[i]);
        bl_arg(e, ctx->rw->v[i]);
    }
}

static void emit_project(struct bl_emit *e, const struct bl_ctx *ctx)
{
    bl_group(e);
    bl_arg(e, "--bind");
    bl_arg(e, ctx->project);
    bl_arg(e, ctx->project);
    bl_arg(e, "--chdir");
    bl_arg(e, ctx->project);
}

/* Original script logic: if /etc/resolv.conf is a symlink pointing outside
 * /etc (systemd-resolved), bind the real file to itself so the sandbox sees a
 * usable resolver too. */
static void emit_resolv_conf(struct bl_emit *e)
{
    char *real = realpath("/etc/resolv.conf", NULL);

    if (real == NULL) {
        return;
    }
    if (strncmp(real, "/etc/", 5u) != 0) {
        bl_group(e);
        bl_arg(e, "--ro-bind");
        bl_arg(e, real);
        bl_arg(e, real);
    }
    free(real);
}

/* --------------------------------------------------- desktop detection */

static const char *env_value(const char *name)
{
    const char *v = getenv(name);

    return (v != NULL && v[0] != '\0') ? v : NULL;
}

static int path_exists(const char *path)
{
    struct stat st;

    return stat(path, &st) == 0;
}

static int path_is_socket(const char *path)
{
    struct stat st;

    return stat(path, &st) == 0 && S_ISSOCK(st.st_mode);
}

static int path_is_dir(const char *path)
{
    struct stat st;

    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static char *join_two(const char *dir, const char *name)
{
    size_t n = strlen(dir);

    if (n > 0u && dir[n - 1u] == '/') {
        return xasprintf("%s%s", dir, name);
    }
    return xasprintf("%s/%s", dir, name);
}

static void emit_dir(struct bl_emit *e, const char *path)
{
    bl_group(e);
    bl_arg(e, "--dir");
    bl_arg(e, path);
}

static void emit_path_bind(struct bl_emit *e, const char *flag,
                           const char *path)
{
    bl_group(e);
    bl_arg(e, flag);
    bl_arg(e, path);
    bl_arg(e, path);
}

static void emit_env(struct bl_emit *e, const char *name, const char *value)
{
    bl_group(e);
    bl_arg(e, "--setenv");
    bl_arg(e, name);
    bl_arg(e, value);
}

static void emit_unsetenv(struct bl_emit *e, const char *name)
{
    bl_group(e);
    bl_arg(e, "--unsetenv");
    bl_arg(e, name);
}

/* Make the standard XDG runtime directory exist inside the sandbox.  Later
 * socket binds land on top of it; the app can still create its own sockets
 * (discord-ipc-N, for example) without exposing the whole host directory. */
static void emit_runtime_dirs(struct bl_emit *e, const char *runtime)
{
    if (e->runtime_dirs) {
        return;
    }
    e->runtime_dirs = 1;
    emit_dir(e, "/run");
    emit_dir(e, "/run/user");
    emit_dir(e, runtime);
    emit_env(e, "XDG_RUNTIME_DIR", runtime);
}

/* Returns the socket path and, through display_out, the value to export as
 * WAYLAND_DISPLAY.  WAYLAND_DISPLAY is authoritative when it names a real
 * socket; otherwise the lowest-numbered wayland-* socket in the runtime
 * directory is used, which is what makes this work across wayland-0,
 * wayland-1 and later restarts. */
static char *wayland_socket_path(const char *runtime, char **display_out)
{
    const char *wd = env_value("WAYLAND_DISPLAY");
    char *path = NULL;

    if (wd != NULL) {
        if (wd[0] == '/') {
            path = xstrdup(wd);
        } else if (runtime != NULL) {
            path = join_two(runtime, wd);
        } else {
            return NULL;
        }
        if (path_is_socket(path)) {
            *display_out = xstrdup(wd);
            return path;
        }
        free(path);
    }
    if (runtime == NULL) {
        return NULL;
    }

    {
        DIR *d = opendir(runtime);
        struct dirent *de;
        char *best = NULL;
        long best_n = -1;

        if (d == NULL) {
            return NULL;
        }
        while ((de = readdir(d)) != NULL) {
            const char *suffix;
            char *end;
            char *cand;
            long n;

            if (strncmp(de->d_name, "wayland-", 8u) != 0) {
                continue;
            }
            suffix = de->d_name + 8u;
            if (*suffix == '\0') {
                continue;
            }
            errno = 0;
            n = strtol(suffix, &end, 10);
            if (errno != 0 || end == suffix || *end != '\0' || n < 0) {
                continue;
            }
            cand = join_two(runtime, de->d_name);
            if (path_is_socket(cand) && (best == NULL || n < best_n)) {
                free(best);
                best = xstrdup(de->d_name);
                best_n = n;
            }
            free(cand);
        }
        closedir(d);
        if (best == NULL) {
            return NULL;
        }
        *display_out = best;
        return join_two(runtime, best);
    }
}

static void emit_wayland(struct bl_emit *e)
{
    const char *runtime = env_value("XDG_RUNTIME_DIR");
    char *display = NULL;
    char *sock = wayland_socket_path(runtime, &display);

    if (sock == NULL) {
        warnmsg("wayland: no Wayland socket found (WAYLAND_DISPLAY is unset "
                "or stale, and no wayland-* socket is present in %s)",
                runtime != NULL ? runtime : "$XDG_RUNTIME_DIR");
        return;
    }
    if (runtime != NULL) {
        emit_runtime_dirs(e, runtime);
    }
    emit_path_bind(e, "--bind", sock);
    emit_env(e, "WAYLAND_DISPLAY", display);
    /* An inherited WAYLAND_SOCKET fd is not usable after the sandbox is
     * built; force the path-based connection to the socket we just bound. */
    emit_unsetenv(e, "WAYLAND_SOCKET");
    emit_env(e, "XDG_SESSION_TYPE", "wayland");
    free(display);
    free(sock);
}

static int hex_value(unsigned char c)
{
    if (c >= '0' && c <= '9') {
        return (int)(c - '0');
    }
    if (c >= 'a' && c <= 'f') {
        return (int)(c - 'a') + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return (int)(c - 'A') + 10;
    }
    return -1;
}

/* D-Bus escapes non-printable bytes in addresses as %XX. */
static char *decode_percent(const char *s, size_t len)
{
    struct buf b;
    size_t i;

    buf_init(&b);
    for (i = 0; i < len; i++) {
        if (s[i] == '%' && i + 2u < len) {
            int hi = hex_value((unsigned char)s[i + 1u]);
            int lo = hex_value((unsigned char)s[i + 2u]);

            if (hi >= 0 && lo >= 0) {
                char c = (char)((hi << 4) | lo);

                buf_putn(&b, &c, 1u);
                i += 2u;
                continue;
            }
        }
        buf_putn(&b, s + i, 1u);
    }
    return buf_take(&b);
}

/* First unix:path= endpoint of a D-Bus address.  Abstract sockets and TCP
 * transports do not need a bind mount (the network namespace is shared), so
 * they yield NULL and only the environment variable is exported. */
static char *dbus_path_from_address(const char *addr)
{
    static const char prefix[] = "unix:path=";
    const char *p = strstr(addr, prefix);
    const char *value;
    const char *end;

    if (p == NULL) {
        return NULL;
    }
    value = p + sizeof prefix - 1u;
    end = value;
    while (*end != '\0' && *end != ';' && *end != ',') {
        end++;
    }
    return decode_percent(value, (size_t)(end - value));
}

static void emit_dbus_session(struct bl_emit *e)
{
    const char *runtime = env_value("XDG_RUNTIME_DIR");
    const char *addr = env_value("DBUS_SESSION_BUS_ADDRESS");
    char *path = NULL;

    if (addr != NULL) {
        path = dbus_path_from_address(addr);
    }
    if (path == NULL && runtime != NULL) {
        char *def = join_two(runtime, "bus");

        if (path_is_socket(def)) {
            path = def;
        } else {
            free(def);
        }
    }

    if (path != NULL) {
        int real = path_is_socket(path);

        if (!real) {
            warnmsg("dbus-session: %s is not a socket, binding it with "
                    "--bind-try", path);
        }
        if (runtime != NULL) {
            emit_runtime_dirs(e, runtime);
        }
        emit_path_bind(e, real ? "--bind" : "--bind-try", path);
    }

    if (addr != NULL) {
        emit_env(e, "DBUS_SESSION_BUS_ADDRESS", addr);
    } else if (path != NULL) {
        char *value = xasprintf("unix:path=%s", path);

        emit_env(e, "DBUS_SESSION_BUS_ADDRESS", value);
        free(value);
    } else {
        warnmsg("dbus-session: no session bus found "
                "(DBUS_SESSION_BUS_ADDRESS is unset and %s/bus does not "
                "exist)", runtime != NULL ? runtime : "$XDG_RUNTIME_DIR");
    }
    free(path);
}

static void emit_audio(struct bl_emit *e)
{
    const char *runtime = env_value("XDG_RUNTIME_DIR");
    char *pipewire;
    char *pulse_dir;
    char *pulse_native;
    int pipewire_ok;
    int pulse_ok;

    if (runtime == NULL) {
        warnmsg("audio: $XDG_RUNTIME_DIR is not set");
        return;
    }
    pipewire = join_two(runtime, "pipewire-0");
    pulse_dir = join_two(runtime, "pulse");
    pulse_native = join_two(runtime, "pulse/native");
    pipewire_ok = path_is_socket(pipewire);
    pulse_ok = path_is_socket(pulse_native);

    emit_runtime_dirs(e, runtime);
    if (pipewire_ok) {
        emit_path_bind(e, "--bind", pipewire);
    }
    if (path_is_dir(pulse_dir)) {
        emit_path_bind(e, "--bind", pulse_dir);
    } else if (pulse_ok) {
        emit_path_bind(e, "--bind", pulse_native);
    }
    if (pulse_ok) {
        if (env_value("PULSE_SERVER") == NULL) {
            char *server = xasprintf("unix:%s", pulse_native);

            emit_env(e, "PULSE_SERVER", server);
            free(server);
        }
    }
    if (!pipewire_ok && !pulse_ok) {
        warnmsg("audio: neither pipewire-0 nor a PulseAudio socket is "
                "present in %s", runtime);
    }
    free(pipewire);
    free(pulse_dir);
    free(pulse_native);
}

static void emit_gpu(struct bl_emit *e)
{
    static const char *const nvidia[] = {
        "nvidiactl", "nvidia0", "nvidia1", "nvidia2", "nvidia3",
        "nvidia-uvm", "nvidia-uvm-tools", "nvidia-modeset", "nvidia-caps"
    };
    size_t i;

    /* Mesa/Vulkan read sysfs and udev data to identify the DRM device. */
    emit_path_bind(e, "--ro-bind-try", "/sys");
    emit_path_bind(e, "--ro-bind-try", "/run/udev");

    /* --dev-bind, not --bind: a plain bind makes the device node "nodev",
     * so Vulkan enumerates nothing and silently falls back to llvmpipe. */
    if (path_exists("/dev/dri")) {
        emit_path_bind(e, "--dev-bind-try", "/dev/dri");
    }
    for (i = 0; i < sizeof nvidia / sizeof nvidia[0]; i++) {
        char *path = xasprintf("/dev/%s", nvidia[i]);

        if (path_exists(path)) {
            emit_path_bind(e, "--dev-bind-try", path);
        }
        free(path);
    }
}

static void emit_desktop(struct bl_emit *e)
{
    const char *runtime = env_value("XDG_RUNTIME_DIR");

    if (runtime != NULL) {
        emit_runtime_dirs(e, runtime);
    }
    emit_wayland(e);
    emit_dbus_session(e);
    emit_audio(e);
    emit_gpu(e);
}

static void emit_directive(struct bl_emit *e, const struct directive *d)
{
    size_t i;

    switch (d->kind) {
    case D_DIE_WITH_PARENT:
        bl_group(e);
        bl_arg(e, "--die-with-parent");
        return;
    case D_UNSHARE_ALL:
        bl_group(e);
        bl_arg(e, "--unshare-all");
        return;
    case D_SHARE_NET:
        bl_group(e);
        bl_arg(e, "--share-net");
        return;
    case D_NEW_SESSION:
        bl_group(e);
        bl_arg(e, "--new-session");
        return;
    case D_HOSTNAME:
        bl_group(e);
        bl_arg(e, "--hostname");
        bl_arg(e, d->args.v[0]);
        return;
    case D_RO_BIND:
        emit_bind(e, "--ro-bind", d);
        return;
    case D_RO_BIND_TRY:
        emit_bind(e, "--ro-bind-try", d);
        return;
    case D_BIND:
        emit_bind(e, "--bind", d);
        return;
    case D_BIND_TRY:
        emit_bind(e, "--bind-try", d);
        return;
    case D_SYMLINK:
        bl_group(e);
        bl_arg(e, "--symlink");
        bl_arg(e, d->args.v[0]);
        bl_arg(e, d->args.v[1]);
        return;
    case D_DIR:
        bl_group(e);
        bl_arg(e, "--dir");
        bl_arg(e, d->args.v[0]);
        return;
    case D_TMPFS:
        bl_group(e);
        bl_arg(e, "--tmpfs");
        bl_arg(e, d->args.v[0]);
        return;
    case D_PROC:
        bl_group(e);
        bl_arg(e, "--proc");
        bl_arg(e, d->args.v[0]);
        return;
    case D_DEV:
        bl_group(e);
        bl_arg(e, "--dev");
        bl_arg(e, d->args.v[0]);
        return;
    case D_CHDIR:
        bl_group(e);
        bl_arg(e, "--chdir");
        bl_arg(e, d->args.v[0]);
        return;
    case D_SETENV:
        bl_group(e);
        bl_arg(e, "--setenv");
        bl_arg(e, d->args.v[0]);
        bl_arg(e, d->args.v[1]);
        return;
    case D_UNSETENV:
        bl_group(e);
        bl_arg(e, "--unsetenv");
        bl_arg(e, d->args.v[0]);
        return;
    case D_MASK:
        bl_group(e);
        bl_arg(e, "--ro-bind");
        bl_arg(e, "/dev/null");
        bl_arg(e, d->args.v[0]);
        return;
    case D_RAW:
        bl_group(e);
        for (i = 0; i < d->args.len; i++) {
            bl_arg(e, d->args.v[i]);
        }
        return;
    case D_WAYLAND:
        emit_wayland(e);
        return;
    case D_DBUS_SESSION:
        emit_dbus_session(e);
        return;
    case D_AUDIO:
        emit_audio(e);
        return;
    case D_GPU:
        emit_gpu(e);
        return;
    case D_DESKTOP:
        emit_desktop(e);
        return;
    default:
        die("internal error: unhandled directive at %s:%d", d->file, d->line);
    }
}

static size_t parse_mode(const struct directive *d, const char *s)
{
    char *end;
    unsigned long v;

    errno = 0;
    v = strtoul(s, &end, 8);
    if (errno != 0 || end == s || *end != '\0' || v > 0777u) {
        die("%s:%d: invalid mkdir mode '%s' (use octal 0000-0777)",
            d->file, d->line, s);
    }
    return (size_t)v;
}

static void interpret(struct loader *ld)
{
    struct bl_emit *e = ld->emit;
    const struct bl_ctx *ctx = ld->ctx;
    int has_extra = 0;
    /* Whether the implicit command-line binds (the "before project" default)
     * have already been emitted.  This is only skipped when an explicit
     * "extra-binds" directive is present; otherwise the binds are emitted once
     * at the first effective project/cwd mount, or at the very end when there
     * is no effective mount at all. */
    int default_extra_emitted = 0;
    size_t i;

    for (i = 0; i < ld->len; i++) {
        if (ld->list[i].kind == D_EXTRA_BINDS) {
            has_extra = 1;
        }
    }

    for (i = 0; i < ld->len; i++) {
        const struct directive *d = &ld->list[i];

        switch (d->kind) {
        case D_INCLUDE:
            die("internal error: include directive was not inlined");
            break;
        case D_EXEC:
            strvec_free(&e->cmd);
            strvec_init(&e->cmd);
            for (size_t a = 0; a < d->args.len; a++) {
                strvec_push(&e->cmd, d->args.v[a]);
            }
            e->has_exec = 1;
            break;
        case D_MKDIR:
            /* Host side, applied right before exec. */
            strvec_push(&e->mkdirs, d->args.v[0]);
            sizevec_push(&e->mkdir_modes,
                         d->args.len == 2u
                             ? parse_mode(d, d->args.v[1])
                             : (size_t)-1);
            break;
        case D_HOST_SYMLINK:
            /* Host side, applied after the mkdir directories exist. */
            strvec_push(&e->link_targets, d->args.v[0]);
            strvec_push(&e->link_paths, d->args.v[1]);
            break;
        case D_RESOLV_CONF:
            emit_resolv_conf(e);
            break;
        case D_EXTRA_BINDS:
            emit_extra_binds(e, ctx);
            break;
        case D_PROJECT:
            if (ctx->project == NULL) {
                warnmsg("%s:%d: $PROJECT is unset, skipping 'project' "
                        "(use -P DIR or --cwd to expose a directory)",
                        d->file, d->line);
                break;
            }
            /* Without an explicit "extra-binds" directive the command line
             * binds are placed just before the project mount. */
            if (!has_extra && !default_extra_emitted) {
                emit_extra_binds(e, ctx);
                default_extra_emitted = 1;
            }
            emit_project(e, ctx);
            break;
        case D_CWD:
            if (!ctx->allow_home && ctx->home_real != NULL &&
                strcmp(ctx->pwd, ctx->home_real) == 0) {
                warnmsg("%s:%d: current directory is $HOME, skipping 'cwd' "
                        "(use --allow-home)", d->file, d->line);
                break;
            }
            if (!has_extra && !default_extra_emitted) {
                emit_extra_binds(e, ctx);
                default_extra_emitted = 1;
            }
            bl_group(e);
            bl_arg(e, "--bind");
            bl_arg(e, ctx->pwd);
            bl_arg(e, ctx->pwd);
            bl_arg(e, "--chdir");
            bl_arg(e, ctx->pwd);
            break;
        default:
            emit_directive(e, d);
            break;
        }
    }
    if (!has_extra && !default_extra_emitted) {
        emit_extra_binds(e, ctx);
    }
}

/* ------------------------------------------------------------------- API */

void bl_emit_init(struct bl_emit *e)
{
    strvec_init(&e->argv);
    sizevec_init(&e->groups);
    strvec_init(&e->mkdirs);
    sizevec_init(&e->mkdir_modes);
    strvec_init(&e->link_targets);
    strvec_init(&e->link_paths);
    strvec_init(&e->cmd);
    e->has_exec = 0;
    e->runtime_dirs = 0;
    bl_group(e);
    bl_arg(e, "bwrap");
}

void bl_emit_free(struct bl_emit *e)
{
    strvec_free(&e->argv);
    sizevec_free(&e->groups);
    strvec_free(&e->mkdirs);
    sizevec_free(&e->mkdir_modes);
    strvec_free(&e->link_targets);
    strvec_free(&e->link_paths);
    strvec_free(&e->cmd);
    e->has_exec = 0;
}

void bl_load_profile(struct bl_emit *e, const struct bl_ctx *ctx,
                     const char *dir, const char *path)
{
    struct loader ld;
    size_t i;

    memset(&ld, 0, sizeof ld);
    ld.emit = e;
    ld.ctx = ctx;
    ld.dir = dir;
    strvec_init(&ld.stack);

    parse_file(&ld, path, 0);
    interpret(&ld);

    for (i = 0; i < ld.len; i++) {
        free(ld.list[i].file);
        strvec_free(&ld.list[i].args);
    }
    free(ld.list);
    strvec_free(&ld.stack);
}
