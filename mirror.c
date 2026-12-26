// Build:
//   gcc -Wall -Wextra -O2 -o ./build/mirror mirror.c -lcurl -lcjson
//
// Symlinks (target first, link name second):
//   mkdir -p ./bin ./build
//   ln -sf "$(pwd)/build/mirror" "$(pwd)/bin/github"
//   ln -sf "$(pwd)/build/mirror" "$(pwd)/bin/push"
//   ln -sf "$(pwd)/build/mirror" "$(pwd)/bin/mirror"
//   export PATH="$(pwd)/bin:$PATH"

#define _XOPEN_SOURCE 700

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <ftw.h>
#include <glob.h>
#include <inttypes.h>
#include <limits.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <curl/curl.h>
#include <cjson/cJSON.h>

extern char **environ;

#define MAX_DESC_CHARS 350
#define MIRROR_PREFIX "[MIRROR] "
#define EXIT_TEMPFAIL 75 /* EX_TEMPFAIL: caller (bash) may retry */
#define ERR_OOM (-2)
#define MAX_ERR_BODY 2048
#define MAX_REPO_OUT_BYTES 1024
#define ERR_TOO_LARGE (-3)
#define MAX_ASSET_BYTES (2ULL * 1024ULL * 1024ULL * 1024ULL)
#define MAX_RELEASE_PAGES 1000U

/* ------------------------------------------------------------------------- */
/* Usage & small helpers                                                     */
/* ------------------------------------------------------------------------- */

static void usage(void) {
    fprintf(
        stderr,
        "usage:\n"
        "  mirror\n"
        "  github repo <source_url> [--user USER] [--project PROJECT]\n"
        "  github create [--user USER] [--repo REPO] [--private]\n"
        "  push repo --source <source_url> [--dest DEST_URL] [--repo REPO]\n"
        "  push metadata --source <source_url> --platform "
        "<forgejo|gitea|github|git> [--user USER] [--repo REPO]\n"
        "  push releases --source <source_url> --platform "
        "<forgejo|gitea|github|git> [--user USER] [--repo REPO]\n"
        "\n"
        "exit codes:\n"
        "  0   success\n"
        "  1   permanent error\n"
        "  75  transient network/API error (safe to retry from bash)\n"
        "\n"
        "note: github create, push repo, and push metadata also accept\n"
        "      [user]=\"...\", [repository]=\"...\", [destination]=\"...\" "
        "lines on stdin.\n");
}

static void secure_zero(void *ptr, size_t n) {
    if (!ptr || n == 0)
        return;
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    while (n--)
        *p++ = 0;
}

static const char *prog_basename(const char *path) {
    if (!path)
        return "";
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static bool match_opt(int argc, char **argv, int *i, const char *name,
                      const char **out) {
    size_t n = strlen(name);
    if (strcmp(argv[*i], name) == 0) {
        if (*i + 1 >= argc) {
            fprintf(stderr, "Missing value for %s\n", name);
            *out = NULL;
            return true;
        }
        *out = argv[++(*i)];
        return true;
    }
    if (strncmp(argv[*i], name, n) == 0 && argv[*i][n] == '=') {
        *out = argv[*i] + n + 1;
        return true;
    }
    return false;
}

static bool is_valid_segment(const char *s) {
    if (!s || s[0] == '\0')
        return false;
    if (strcmp(s, ".") == 0 || strcmp(s, "..") == 0)
        return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p <= 0x20 || *p == 0x7F || *p == '/' || *p == '\\' || *p == '?' ||
            *p == '#' || *p == '@' || *p == '%') {
            return false;
        }
    }
    return true;
}

static char *xstrdup(const char *s) {
    char *p = strdup(s);
    if (!p)
        fprintf(stderr, "Out of memory\n");
    return p;
}

static char *xstrndup(const char *s, size_t n) {
    char *p = strndup(s, n);
    if (!p)
        fprintf(stderr, "Out of memory\n");
    return p;
}

static char *make_kv_str(const char *prefix, const char *val) {
    size_t plen = strlen(prefix);
    size_t vlen = strlen(val);
    if (plen > SIZE_MAX - vlen - 1) {
        fprintf(stderr, "Out of memory\n");
        return NULL;
    }
    char *s = malloc(plen + vlen + 1);
    if (!s) {
        fprintf(stderr, "Out of memory\n");
        return NULL;
    }
    memcpy(s, prefix, plen);
    memcpy(s + plen, val, vlen);
    s[plen + vlen] = '\0';
    return s;
}

static char *base64_encode(const unsigned char *in, size_t len) {
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (len > (SIZE_MAX - 1) / 4 * 3) {
        fprintf(stderr, "Out of memory\n");
        return NULL;
    }
    size_t out_len = ((len + 2) / 3) * 4;
    char *out = malloc(out_len + 1);
    if (!out) {
        fprintf(stderr, "Out of memory\n");
        return NULL;
    }

    size_t j = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t a = in[i];
        uint32_t b = (i + 1 < len) ? in[i + 1] : 0;
        uint32_t c = (i + 2 < len) ? in[i + 2] : 0;
        uint32_t triple = (a << 16) | (b << 8) | c;

        out[j++] = tbl[(triple >> 18) & 0x3F];
        out[j++] = tbl[(triple >> 12) & 0x3F];
        out[j++] = (i + 1 < len) ? tbl[(triple >> 6) & 0x3F] : '=';
        out[j++] = (i + 2 < len) ? tbl[triple & 0x3F] : '=';
    }
    out[j] = '\0';
    return out;
}

/* ------------------------------------------------------------------------- */
/* Dynamic string buffer                                                     */
/* ------------------------------------------------------------------------- */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} StrBuf;

static void sb_init(StrBuf *sb) {
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

static void sb_free(StrBuf *sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

static void sb_secure_free(StrBuf *sb) {
    secure_zero(sb->data, sb->len);
    sb_free(sb);
}

static int sb_reserve(StrBuf *sb, size_t extra) {
    if (extra > SIZE_MAX - sb->len - 1) {
        fprintf(stderr, "Out of memory\n");
        return -1;
    }
    size_t needed = sb->len + extra + 1;
    if (needed <= sb->cap)
        return 0;

    size_t new_cap = sb->cap ? sb->cap : 128;
    while (new_cap < needed) {
        if (new_cap > SIZE_MAX / 2) {
            new_cap = needed;
            break;
        }
        new_cap *= 2;
    }

    char *p = realloc(sb->data, new_cap);
    if (!p) {
        fprintf(stderr, "Out of memory\n");
        return -1;
    }
    sb->data = p;
    sb->cap = new_cap;
    return 0;
}

static int sb_append_mem(StrBuf *sb, const char *s, size_t n) {
    if (sb_reserve(sb, n) != 0)
        return -1;
    if (n > 0)
        memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
    return 0;
}

static int sb_append_cstr(StrBuf *sb, const char *s) {
    return sb_append_mem(sb, s, strlen(s));
}

static int sb_append_char(StrBuf *sb, char c) {
    return sb_append_mem(sb, &c, 1);
}

/* ------------------------------------------------------------------------- */
/* Bash associative-array output & stdin parsing                             */
/* ------------------------------------------------------------------------- */

static int add_capped(size_t *total, size_t n, size_t limit) {
    if (n > limit - *total)
        return -1;
    *total += n;
    return 0;
}

static int bash_val_len_capped(const char *val, size_t *total, size_t limit) {
    for (const unsigned char *p = (const unsigned char *)val; *p; p++) {
        size_t n = (*p == '\\' || *p == '"' || *p == '$' || *p == '`') ? 2 : 1;
        if (add_capped(total, n, limit) != 0)
            return -1;
    }
    return 0;
}

static int bash_kv_len_capped(const char *key, const char *val, size_t *total,
                              size_t limit) {
    /* "[key]=\"<escaped val>\"\n" adds 6 literal wrapper bytes. */
    if (add_capped(total, 6, limit) != 0 ||
        add_capped(total, strlen(key), limit) != 0) {
        return -1;
    }
    return bash_val_len_capped(val, total, limit);
}

static void print_bash_kv(const char *key, const char *val) {
    printf("[%s]=\"", key);
    for (const unsigned char *p = (const unsigned char *)val; *p; p++) {
        if (*p == '\\' || *p == '"' || *p == '$' || *p == '`') {
            putchar('\\');
        }
        putchar(*p);
    }
    printf("\"\n");
}

static int parse_kv_stdin(char **user, char **repo, char **dest) {
    char *line = NULL;
    size_t cap = 0;

    errno = 0;
    while (getline(&line, &cap, stdin) != -1) {
        char *p = line;
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p != '[') {
            errno = 0;
            continue;
        }
        p++;

        char *close_bracket = strchr(p, ']');
        if (!close_bracket || close_bracket[1] != '=' ||
            close_bracket[2] != '"') {
            errno = 0;
            continue;
        }
        *close_bracket = '\0';
        const char *key = p;
        p = close_bracket + 3;

        StrBuf val;
        sb_init(&val);
        bool closed = false;

        while (*p) {
            if (*p == '\\' && p[1] != '\0') {
                p++;
                if (sb_append_char(&val, *p) != 0) {
                    sb_free(&val);
                    free(line);
                    return -1;
                }
            } else if (*p == '"') {
                closed = true;
                break;
            } else {
                if (sb_append_char(&val, *p) != 0) {
                    sb_free(&val);
                    free(line);
                    return -1;
                }
            }
            p++;
        }

        if (!closed) {
            sb_free(&val);
            errno = 0;
            continue;
        }

        char *v = val.data ? val.data : xstrdup("");
        if (!v) {
            free(line);
            return -1;
        }

        if (user && !*user && strcmp(key, "user") == 0) {
            *user = v;
        } else if (repo && !*repo && strcmp(key, "repository") == 0) {
            *repo = v;
        } else if (dest && !*dest && strcmp(key, "destination") == 0) {
            *dest = v;
        } else {
            free(v);
        }
        errno = 0;
    }

    if (ferror(stdin)) {
        fprintf(stderr, "Failed reading stdin: %s\n",
                errno ? strerror(errno) : "I/O error");
        free(line);
        return -1;
    }

    free(line);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Minimal JSON helpers (escaping + depth-1 string extraction)               */
/* ------------------------------------------------------------------------- */

static int hex_val(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static int parse_hex4(const char *p, uint32_t *out) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        int h = hex_val(p[i]);
        if (h < 0)
            return -1;
        v = (v << 4) | (uint32_t)h;
    }
    *out = v;
    return 0;
}

static int sb_append_utf8(StrBuf *sb, uint32_t cp) {
    char buf[4];
    size_t n = 0;
    if (cp <= 0x7F) {
        buf[0] = (char)cp;
        n = 1;
    } else if (cp <= 0x7FF) {
        buf[0] = (char)(0xC0 | (cp >> 6));
        buf[1] = (char)(0x80 | (cp & 0x3F));
        n = 2;
    } else if (cp <= 0xFFFF) {
        buf[0] = (char)(0xE0 | (cp >> 12));
        buf[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[2] = (char)(0x80 | (cp & 0x3F));
        n = 3;
    } else if (cp <= 0x10FFFF) {
        buf[0] = (char)(0xF0 | (cp >> 18));
        buf[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        buf[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[3] = (char)(0x80 | (cp & 0x3F));
        n = 4;
    } else {
        return -1;
    }
    return sb_append_mem(sb, buf, n);
}

static int sb_append_json_string(StrBuf *sb, const char *s) {
    if (sb_append_char(sb, '"') != 0)
        return -1;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        switch (c) {
        case '"':
            if (sb_append_cstr(sb, "\\\"") != 0)
                return -1;
            break;
        case '\\':
            if (sb_append_cstr(sb, "\\\\") != 0)
                return -1;
            break;
        case '\b':
            if (sb_append_cstr(sb, "\\b") != 0)
                return -1;
            break;
        case '\f':
            if (sb_append_cstr(sb, "\\f") != 0)
                return -1;
            break;
        case '\n':
            if (sb_append_cstr(sb, "\\n") != 0)
                return -1;
            break;
        case '\r':
            if (sb_append_cstr(sb, "\\r") != 0)
                return -1;
            break;
        case '\t':
            if (sb_append_cstr(sb, "\\t") != 0)
                return -1;
            break;
        default:
            if (c < 0x20) {
                char esc[7];
                snprintf(esc, sizeof(esc), "\\u%04x", c);
                if (sb_append_cstr(sb, esc) != 0)
                    return -1;
            } else {
                if (sb_append_char(sb, (char)c) != 0)
                    return -1;
            }
            break;
        }
    }
    return sb_append_char(sb, '"');
}

/* Returns 0 on success, -1 on syntax error, ERR_OOM (-2) on allocation failure.
 */
static int json_parse_string(const char **pp, StrBuf *out) {
    const char *p = *pp;
    if (*p != '"')
        return -1;
    p++;

    while (*p && *p != '"') {
        if (*p == '\\') {
            p++;
            switch (*p) {
            case '"':
            case '\\':
            case '/':
                if (out && sb_append_char(out, *p) != 0)
                    return ERR_OOM;
                break;
            case 'b':
                if (out && sb_append_char(out, '\b') != 0)
                    return ERR_OOM;
                break;
            case 'f':
                if (out && sb_append_char(out, '\f') != 0)
                    return ERR_OOM;
                break;
            case 'n':
                if (out && sb_append_char(out, '\n') != 0)
                    return ERR_OOM;
                break;
            case 'r':
                if (out && sb_append_char(out, '\r') != 0)
                    return ERR_OOM;
                break;
            case 't':
                if (out && sb_append_char(out, '\t') != 0)
                    return ERR_OOM;
                break;
            case 'u': {
                uint32_t cp = 0;
                if (parse_hex4(p + 1, &cp) != 0)
                    return -1;
                p += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    uint32_t low = 0;
                    if (p[1] == '\\' && p[2] == 'u' &&
                        parse_hex4(p + 3, &low) == 0 && low >= 0xDC00 &&
                        low <= 0xDFFF) {
                        cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                        p += 6;
                    } else {
                        cp = 0xFFFD;
                    }
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    cp = 0xFFFD;
                }
                if (out && sb_append_utf8(out, cp) != 0)
                    return ERR_OOM;
                break;
            }
            default:
                return -1;
            }
        } else {
            if (out && sb_append_char(out, *p) != 0)
                return ERR_OOM;
        }
        p++;
    }

    if (*p != '"')
        return -1;
    *pp = p + 1;
    return 0;
}

static bool is_json_delim(unsigned char c) {
    return c == '\0' || isspace(c) || c == ',' || c == '}' || c == ']';
}

/* Extracts a top-level string (or null -> "") field from a JSON object.
 * Returns 1 if found, 0 if absent, -1 on parse error, ERR_OOM (-2) on OOM. */
static int json_get_top_level_string(const char *json, const char *target_key,
                                     char **out) {
    const char *p = json;
    *out = NULL;

    while (isspace((unsigned char)*p))
        p++;
    if (*p != '{')
        return -1;
    p++;

    int depth = 1;
    bool expect_key = true;

    while (*p && depth > 0) {
        while (isspace((unsigned char)*p))
            p++;
        if (!*p)
            break;

        if (*p == '{' || *p == '[') {
            depth++;
            expect_key = false;
            p++;
        } else if (*p == '}' || *p == ']') {
            depth--;
            expect_key = false;
            p++;
        } else if (*p == ',') {
            if (depth == 1)
                expect_key = true;
            p++;
        } else if (*p == ':') {
            p++;
        } else if (*p == '"') {
            if (depth == 1 && expect_key) {
                StrBuf key;
                sb_init(&key);
                int prc = json_parse_string(&p, &key);
                if (prc != 0) {
                    sb_free(&key);
                    return prc;
                }
                expect_key = false;

                if (key.data && strcmp(key.data, target_key) == 0) {
                    sb_free(&key);
                    while (isspace((unsigned char)*p))
                        p++;
                    if (*p != ':')
                        return -1;
                    p++;
                    while (isspace((unsigned char)*p))
                        p++;

                    if (*p == '"') {
                        StrBuf val;
                        sb_init(&val);
                        prc = json_parse_string(&p, &val);
                        if (prc != 0) {
                            sb_free(&val);
                            return prc;
                        }
                        *out = val.data ? val.data : xstrdup("");
                        return *out ? 1 : ERR_OOM;
                    }
                    if (strncmp(p, "null", 4) == 0 &&
                        is_json_delim((unsigned char)p[4])) {
                        *out = xstrdup("");
                        return *out ? 1 : ERR_OOM;
                    }
                    return -1;
                }
                sb_free(&key);
            } else {
                int prc = json_parse_string(&p, NULL);
                if (prc != 0)
                    return prc;
            }
        } else {
            p++;
        }
    }

    return 0;
}

static size_t utf8_truncate_len(const char *s, size_t max_chars) {
    const unsigned char *p = (const unsigned char *)s;
    size_t count = 0;
    while (*p) {
        if ((*p & 0xC0) != 0x80) {
            if (count == max_chars) {
                return (size_t)(p - (const unsigned char *)s);
            }
            count++;
        }
        p++;
    }
    return (size_t)(p - (const unsigned char *)s);
}

/* ------------------------------------------------------------------------- */
/* URL parsing & auth stripping                                              */
/* ------------------------------------------------------------------------- */

typedef struct {
    char *origin; /* e.g. https://git.jelius.dev */
    char *user;   /* e.g. jelius-sama */
    char *repo;   /* e.g. jellium */
} ParsedUrl;

static void free_parsed_url(ParsedUrl *u) {
    free(u->origin);
    free(u->user);
    free(u->repo);
    u->origin = u->user = u->repo = NULL;
}

/* Returns 0 on success, -1 on invalid URL, ERR_OOM (-2) on allocation failure.
 */
static int parse_git_url(const char *url, ParsedUrl *out) {
    out->origin = out->user = out->repo = NULL;
    if (!url || !*url)
        return -1;

    const char *scheme_end = strstr(url, "://");
    if (!scheme_end || scheme_end == url)
        return -1;

    const char *host_start = scheme_end + 3;
    const char *path_start = strchr(host_start, '/');
    if (!path_start || path_start == host_start)
        return -1;

    size_t origin_len = (size_t)(path_start - url);
    char *origin = xstrndup(url, origin_len);
    char *path = origin ? xstrdup(path_start + 1) : NULL;
    if (!origin || !path) {
        free(origin);
        free(path);
        return ERR_OOM;
    }

    char *qf = strpbrk(path, "?#");
    if (qf)
        *qf = '\0';

    size_t plen = strlen(path);
    while (plen > 0 && path[plen - 1] == '/') {
        path[--plen] = '\0';
    }
    if (plen > 4 && strcmp(path + plen - 4, ".git") == 0) {
        plen -= 4;
        path[plen] = '\0';
    }
    while (plen > 0 && path[plen - 1] == '/') {
        path[--plen] = '\0';
    }

    char *last_slash = strrchr(path, '/');
    if (!last_slash || last_slash == path) {
        free(origin);
        free(path);
        return -1;
    }

    char *repo = xstrdup(last_slash + 1);
    *last_slash = '\0';

    char *prev_slash = strrchr(path, '/');
    char *user = repo ? xstrdup(prev_slash ? prev_slash + 1 : path) : NULL;
    free(path);

    if (!repo || !user) {
        free(origin);
        free(user);
        free(repo);
        return ERR_OOM;
    }

    if (!is_valid_segment(user) || !is_valid_segment(repo)) {
        free(origin);
        free(user);
        free(repo);
        return -1;
    }

    out->origin = origin;
    out->user = user;
    out->repo = repo;
    return 0;
}

typedef struct {
    bool is_https;
    char *clean_url;    /* URL with any userinfo@ stripped (when https) */
    char *origin_slash; /* lowercased https://host[:port]/ */
    char *host_lower;   /* lowercased host without port */
    char *userinfo;     /* optional raw user[:pass] stripped from URL */
} UrlAuth;

static void free_url_auth(UrlAuth *ua) {
    free(ua->clean_url);
    free(ua->origin_slash);
    free(ua->host_lower);
    if (ua->userinfo) {
        secure_zero(ua->userinfo, strlen(ua->userinfo));
        free(ua->userinfo);
    }
    ua->is_https = false;
    ua->clean_url = ua->origin_slash = ua->host_lower = ua->userinfo = NULL;
}

static bool is_https_scheme(const char *url, const char *scheme_end) {
    if ((size_t)(scheme_end - url) != 5)
        return false;
    const char expected[] = "https";
    for (int i = 0; i < 5; i++) {
        if (tolower((unsigned char)url[i]) != expected[i])
            return false;
    }
    return true;
}

static int parse_https_auth(const char *url, UrlAuth *out) {
    memset(out, 0, sizeof(*out));
    const char *scheme_end = strstr(url, "://");
    if (!scheme_end || !is_https_scheme(url, scheme_end)) {
        return 0;
    }

    const char *auth_start = scheme_end + 3;
    const char *auth_end = strpbrk(auth_start, "/?#");
    if (!auth_end)
        auth_end = url + strlen(url);
    if (auth_end == auth_start) {
        fprintf(stderr, "Invalid HTTPS destination URL: missing host\n");
        return -1;
    }

    const char *at = NULL;
    for (const char *p = auth_end; p > auth_start; p--) {
        if (p[-1] == '@') {
            at = p - 1;
            break;
        }
    }

    const char *hostport_start = at ? at + 1 : auth_start;
    if (hostport_start >= auth_end) {
        fprintf(stderr, "Invalid HTTPS destination URL: missing host\n");
        return -1;
    }

    size_t hostport_len = (size_t)(auth_end - hostport_start);
    const char *host_end = auth_end;
    if (hostport_start[0] == '[') {
        const char *rb = memchr(hostport_start, ']', hostport_len);
        if (!rb) {
            fprintf(stderr,
                    "Invalid HTTPS destination URL: unclosed IPv6 literal\n");
            return -1;
        }
        host_end = rb + 1;
    } else {
        const char *colon = memchr(hostport_start, ':', hostport_len);
        if (colon)
            host_end = colon;
    }

    out->is_https = true;

    if (at && at > auth_start) {
        out->userinfo = xstrndup(auth_start, (size_t)(at - auth_start));
        if (!out->userinfo)
            goto oom;
    }

    StrBuf clean;
    sb_init(&clean);
    if (sb_append_cstr(&clean, "https://") != 0 ||
        sb_append_cstr(&clean, hostport_start) != 0) {
        sb_free(&clean);
        goto oom;
    }
    out->clean_url = clean.data;

    StrBuf origin;
    sb_init(&origin);
    if (sb_append_cstr(&origin, "https://") != 0 ||
        sb_append_mem(&origin, hostport_start, hostport_len) != 0 ||
        sb_append_char(&origin, '/') != 0) {
        sb_free(&origin);
        goto oom;
    }
    for (size_t i = 0; i < origin.len; i++) {
        origin.data[i] = (char)tolower((unsigned char)origin.data[i]);
    }
    out->origin_slash = origin.data;

    size_t host_len = (size_t)(host_end - hostport_start);
    out->host_lower = xstrndup(hostport_start, host_len);
    if (!out->host_lower)
        goto oom;
    for (size_t i = 0; i < host_len; i++) {
        out->host_lower[i] = (char)tolower((unsigned char)out->host_lower[i]);
    }

    return 0;

oom:
    free_url_auth(out);
    return ERR_OOM;
}

/* ------------------------------------------------------------------------- */
/* HTTP client (libcurl — single attempt; retries live in bash)              */
/* ------------------------------------------------------------------------- */

typedef struct {
    long status;
    StrBuf body;
} HttpResponse;

static bool is_transient_curl_error(CURLcode res) {
    switch (res) {
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_RESOLVE_PROXY:
    case CURLE_COULDNT_CONNECT:
    case CURLE_OPERATION_TIMEDOUT:
    case CURLE_RECV_ERROR:
    case CURLE_SEND_ERROR:
    case CURLE_GOT_NOTHING:
    case CURLE_PARTIAL_FILE:
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_HTTP2:
    case CURLE_AGAIN:
        return true;
    default:
        return false;
    }
}

static bool is_transient_http_status(long status) {
    return status == 408 || status == 429 || (status >= 500 && status <= 599);
}

static void log_http_body(const HttpResponse *resp) {
    if (!resp->body.data || resp->body.len == 0)
        return;
    if (resp->body.len <= MAX_ERR_BODY) {
        fprintf(stderr, "%s\n", resp->body.data);
    } else {
        fprintf(stderr, "%.*s... (truncated, %zu bytes total)\n", MAX_ERR_BODY,
                resp->body.data, resp->body.len);
    }
}

static size_t curl_write_cb(void *contents, size_t size, size_t nmemb,
                            void *userp) {
    size_t total = size * nmemb;
    StrBuf *sb = (StrBuf *)userp;
    if (sb_append_mem(sb, (const char *)contents, total) != 0) {
        return 0;
    }
    return total;
}

/* Returns 0 on completed HTTP request, 1 on permanent error, EXIT_TEMPFAIL on
 * transient error. */
static int http_request(const char *method, const char *url,
                        const char *bearer_token, const char *json_body,
                        bool github_headers, HttpResponse *resp) {
    sb_init(&resp->body);
    resp->status = 0;

    CURL *curl = curl_easy_init();
    if (!curl) {
        fprintf(stderr, "curl_easy_init failed\n");
        return 1;
    }

    int rc = 1;
    struct curl_slist *headers = NULL;
    StrBuf auth_hdr;
    sb_init(&auth_hdr);

    if (github_headers) {
        struct curl_slist *tmp =
            curl_slist_append(headers, "Accept: application/vnd.github+json");
        if (!tmp) {
            fprintf(stderr, "Out of memory\n");
            goto fail;
        }
        headers = tmp;
    }
    if (bearer_token && bearer_token[0] != '\0') {
        if (sb_append_cstr(&auth_hdr, "Authorization: Bearer ") != 0 ||
            sb_append_cstr(&auth_hdr, bearer_token) != 0) {
            goto fail;
        }
        struct curl_slist *tmp = curl_slist_append(headers, auth_hdr.data);
        if (!tmp) {
            fprintf(stderr, "Out of memory\n");
            goto fail;
        }
        headers = tmp;
    }
    if (json_body) {
        struct curl_slist *tmp =
            curl_slist_append(headers, "Content-Type: application/json");
        if (!tmp) {
            fprintf(stderr, "Out of memory\n");
            goto fail;
        }
        headers = tmp;
    }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "mirror-cli/1.0");
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp->body);
    if (headers)
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);

    if (strcmp(method, "GET") != 0) {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
    }
    if (json_body) {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json_body);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)strlen(json_body));
    }

    CURLcode res = curl_easy_perform(curl);
    if (res != CURLE_OK) {
        fprintf(stderr, "HTTP %s failed: %s\n", method,
                curl_easy_strerror(res));
        rc = is_transient_curl_error(res) ? EXIT_TEMPFAIL : 1;
        goto fail;
    }

    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp->status);

    sb_secure_free(&auth_hdr);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return 0;

fail:
    sb_secure_free(&auth_hdr);
    if (headers)
        curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    sb_free(&resp->body);
    return rc;
}

typedef struct {
    FILE *fp;
    uint64_t bytes;
    uint64_t max_bytes;
    bool too_large;
    bool write_err;
    CURL *curl;
    StrBuf *err_body;
} DownloadCtx;

static size_t curl_download_cb(void *ptr, size_t size, size_t nmemb,
                               void *userp) {
    DownloadCtx *ctx = (DownloadCtx *)userp;
    if (size != 0 && nmemb > SIZE_MAX / size) {
        ctx->write_err = true;
        return 0;
    }
    size_t total = size * nmemb;
    if (total == 0)
        return 0;

    long code = 0;
    curl_easy_getinfo(ctx->curl, CURLINFO_RESPONSE_CODE, &code);
    if (code >= 300 && code < 400) {
        /* Discard redirect body if server sends one. */
        return total;
    }
    if (code >= 400) {
        if (ctx->err_body->len < MAX_ERR_BODY) {
            size_t rem = MAX_ERR_BODY - ctx->err_body->len;
            size_t take = total < rem ? total : rem;
            (void)sb_append_mem(ctx->err_body, (const char *)ptr, take);
        }
        return total;
    }

    if (ctx->max_bytes > 0 && total > ctx->max_bytes - ctx->bytes) {
        ctx->too_large = true;
        return 0;
    }
    if (fwrite(ptr, 1, total, ctx->fp) != total) {
        ctx->write_err = true;
        return 0;
    }
    ctx->bytes += total;
    return total;
}

/* Streams an HTTP GET response body directly into fp.
 * Returns 0 on completed HTTP request (resp->status set), ERR_TOO_LARGE if the
 * 2xx body exceeds max_bytes, 1 on permanent error, or EXIT_TEMPFAIL on
 * transient libcurl error. */
static int http_download_to_fp(const char *url, const char *bearer_token,
                               const char *accept_hdr, FILE *fp,
                               uint64_t max_bytes, uint64_t *out_bytes,
                               HttpResponse *resp) {
    sb_init(&resp->body);
    resp->status = 0;
    *out_bytes = 0;

    CURL *curl = curl_easy_init();
    if (!curl) {
        fprintf(stderr, "curl_easy_init failed\n");
        return 1;
    }

    int rc = 1;
    struct curl_slist *headers = NULL;
    StrBuf auth_hdr;
    sb_init(&auth_hdr);

    if (accept_hdr && accept_hdr[0] != '\0') {
        struct curl_slist *tmp = curl_slist_append(headers, accept_hdr);
        if (!tmp) {
            fprintf(stderr, "Out of memory\n");
            goto fail;
        }
        headers = tmp;
    }
    if (bearer_token && bearer_token[0] != '\0') {
        if (sb_append_cstr(&auth_hdr, "Authorization: Bearer ") != 0 ||
            sb_append_cstr(&auth_hdr, bearer_token) != 0) {
            goto fail;
        }
        struct curl_slist *tmp = curl_slist_append(headers, auth_hdr.data);
        if (!tmp) {
            fprintf(stderr, "Out of memory\n");
            goto fail;
        }
        headers = tmp;
    }

    DownloadCtx ctx = {
        .fp = fp,
        .bytes = 0,
        .max_bytes = max_bytes,
        .too_large = false,
        .write_err = false,
        .curl = curl,
        .err_body = &resp->body,
    };

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "mirror-cli/1.0");
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 60L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_download_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    if (headers)
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);

    CURLcode res = curl_easy_perform(curl);
    if (ctx.too_large) {
        rc = ERR_TOO_LARGE;
        goto fail;
    }
    if (ctx.write_err) {
        fprintf(stderr, "Failed writing downloaded asset to temp file\n");
        rc = 1;
        goto fail;
    }
    if (res != CURLE_OK) {
        fprintf(stderr, "HTTP download failed: %s\n", curl_easy_strerror(res));
        rc = is_transient_curl_error(res) ? EXIT_TEMPFAIL : 1;
        goto fail;
    }

    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp->status);
    if (resp->status >= 200 && resp->status < 300) {
        if (fflush(fp) != 0 || ferror(fp)) {
            fprintf(stderr, "Failed flushing downloaded asset: %s\n",
                    strerror(errno));
            rc = 1;
            goto fail;
        }
        *out_bytes = ctx.bytes;
    }

    sb_secure_free(&auth_hdr);
    if (headers)
        curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return 0;

fail:
    sb_secure_free(&auth_hdr);
    if (headers)
        curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    sb_free(&resp->body);
    return rc;
}

typedef struct {
    FILE *fp;
    bool read_err;
} UploadCtx;

static size_t curl_upload_read_cb(char *ptr, size_t size, size_t nmemb,
                                  void *userp) {
    UploadCtx *ctx = (UploadCtx *)userp;
    if (size != 0 && nmemb > SIZE_MAX / size) {
        ctx->read_err = true;
        return CURL_READFUNC_ABORT;
    }
    size_t max_bytes = size * nmemb;
    if (max_bytes == 0)
        return 0;

    size_t n = fread(ptr, 1, max_bytes, ctx->fp);
    if (n == 0 && ferror(ctx->fp)) {
        ctx->read_err = true;
        return CURL_READFUNC_ABORT;
    }
    return n;
}

static int curl_upload_seek_cb(void *userp, curl_off_t offset, int origin) {
    UploadCtx *ctx = (UploadCtx *)userp;
    off_t off = (off_t)offset;
    if ((curl_off_t)off != offset)
        return CURL_SEEKFUNC_CANTSEEK;
    if (fseeko(ctx->fp, off, origin) != 0)
        return CURL_SEEKFUNC_CANTSEEK;
    return CURL_SEEKFUNC_OK;
}

/* Streams content_len bytes from fp as an application/octet-stream HTTP POST.
 * Returns 0 on completed HTTP request (resp->status set), 1 on permanent error,
 * or EXIT_TEMPFAIL on transient libcurl error. */
static int http_upload_from_fp(const char *url, const char *bearer_token,
                               FILE *fp, uint64_t content_len,
                               HttpResponse *resp) {
    sb_init(&resp->body);
    resp->status = 0;

    if (content_len >= MAX_ASSET_BYTES) {
        fprintf(stderr, "Asset size exceeds supported upload limit\n");
        return ERR_TOO_LARGE;
    }

    CURL *curl = curl_easy_init();
    if (!curl) {
        fprintf(stderr, "curl_easy_init failed\n");
        return 1;
    }

    int rc = 1;
    struct curl_slist *headers = NULL;
    StrBuf auth_hdr;
    sb_init(&auth_hdr);

    struct curl_slist *tmp =
        curl_slist_append(headers, "Accept: application/vnd.github+json");
    if (!tmp) {
        fprintf(stderr, "Out of memory\n");
        goto fail;
    }
    headers = tmp;

    tmp = curl_slist_append(headers, "Content-Type: application/octet-stream");
    if (!tmp) {
        fprintf(stderr, "Out of memory\n");
        goto fail;
    }
    headers = tmp;

    if (bearer_token && bearer_token[0] != '\0') {
        if (sb_append_cstr(&auth_hdr, "Authorization: Bearer ") != 0 ||
            sb_append_cstr(&auth_hdr, bearer_token) != 0) {
            goto fail;
        }
        tmp = curl_slist_append(headers, auth_hdr.data);
        if (!tmp) {
            fprintf(stderr, "Out of memory\n");
            goto fail;
        }
        headers = tmp;
    }

    UploadCtx uctx = {
        .fp = fp,
        .read_err = false,
    };

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "mirror-cli/1.0");
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 60L);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE,
                     (curl_off_t)content_len);
    curl_easy_setopt(curl, CURLOPT_READFUNCTION, curl_upload_read_cb);
    curl_easy_setopt(curl, CURLOPT_READDATA, &uctx);
    curl_easy_setopt(curl, CURLOPT_SEEKFUNCTION, curl_upload_seek_cb);
    curl_easy_setopt(curl, CURLOPT_SEEKDATA, &uctx);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp->body);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);

    CURLcode res = curl_easy_perform(curl);
    if (uctx.read_err) {
        fprintf(stderr, "Failed reading asset temp file during upload\n");
        rc = 1;
        goto fail;
    }
    if (res != CURLE_OK) {
        fprintf(stderr, "HTTP upload failed: %s\n", curl_easy_strerror(res));
        rc = is_transient_curl_error(res) ? EXIT_TEMPFAIL : 1;
        goto fail;
    }

    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp->status);

    sb_secure_free(&auth_hdr);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return 0;

fail:
    sb_secure_free(&auth_hdr);
    if (headers)
        curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    sb_free(&resp->body);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Process execution, git env builder & temp directory cleanup               */
/* ------------------------------------------------------------------------- */

static void free_env(char **envp) {
    if (!envp)
        return;
    for (size_t i = 0; envp[i]; i++) {
        if (strncmp(envp[i], "GIT_CONFIG_VALUE_", 17) == 0) {
            secure_zero(envp[i], strlen(envp[i]));
        }
        free(envp[i]);
    }
    free(envp);
}

static bool starts_with(const char *s, const char *prefix) {
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

/* Builds a child env for git with GIT_TERMINAL_PROMPT=0 and, when requested,
 * injects http.<origin_slash>.extraheader via GIT_CONFIG_* so credentials never
 * appear in argv or git's stderr. */
static char **build_git_env(const char *origin_slash, const char *header_val) {
    size_t env_count = 0;
    while (environ && environ[env_count])
        env_count++;

    bool add_header = (origin_slash && header_val);
    int old_count = 0;
    char key0[48] = {0}, val0[48] = {0};
    char key1[48] = {0}, val1[48] = {0};

    if (add_header) {
        const char *cc = getenv("GIT_CONFIG_COUNT");
        if (cc && cc[0] != '\0') {
            if (!isdigit((unsigned char)cc[0])) {
                fprintf(stderr, "Invalid GIT_CONFIG_COUNT value: %s\n", cc);
                return NULL;
            }
            char *end = NULL;
            errno = 0;
            long parsed = strtol(cc, &end, 10);
            if (errno != 0 || !end || *end != '\0' || parsed < 0 ||
                parsed > INT_MAX - 2) {
                fprintf(stderr, "Invalid GIT_CONFIG_COUNT value: %s\n", cc);
                return NULL;
            }
            old_count = (int)parsed;
        }
        snprintf(key0, sizeof(key0), "GIT_CONFIG_KEY_%d=", old_count);
        snprintf(val0, sizeof(val0), "GIT_CONFIG_VALUE_%d=", old_count);
        snprintf(key1, sizeof(key1), "GIT_CONFIG_KEY_%d=", old_count + 1);
        snprintf(val1, sizeof(val1), "GIT_CONFIG_VALUE_%d=", old_count + 1);
    }

    char **envp = calloc(env_count + 7, sizeof(char *));
    if (!envp) {
        fprintf(stderr, "Out of memory\n");
        return NULL;
    }

    size_t n = 0;
    for (size_t i = 0; i < env_count; i++) {
        const char *e = environ[i];
        if (starts_with(e, "GIT_TERMINAL_PROMPT="))
            continue;
        if (add_header) {
            if (starts_with(e, "GIT_CONFIG_COUNT=") || starts_with(e, key0) ||
                starts_with(e, val0) || starts_with(e, key1) ||
                starts_with(e, val1)) {
                continue;
            }
        }
        envp[n] = xstrdup(e);
        if (!envp[n]) {
            free_env(envp);
            return NULL;
        }
        n++;
    }

    envp[n] = xstrdup("GIT_TERMINAL_PROMPT=0");
    if (!envp[n]) {
        free_env(envp);
        return NULL;
    }
    n++;

    if (add_header) {
        StrBuf cfg_key;
        sb_init(&cfg_key);
        if (sb_append_cstr(&cfg_key, "http.") != 0 ||
            sb_append_cstr(&cfg_key, origin_slash) != 0 ||
            sb_append_cstr(&cfg_key, ".extraheader") != 0) {
            sb_free(&cfg_key);
            free_env(envp);
            return NULL;
        }

        char count_buf[48];
        snprintf(count_buf, sizeof(count_buf), "GIT_CONFIG_COUNT=%d",
                 old_count + 2);

        /* First entry is empty to clear any inherited extraheader for this
         * origin. */
        envp[n] = xstrdup(count_buf);
        if (envp[n])
            n++;
        envp[n] = make_kv_str(key0, cfg_key.data);
        if (envp[n])
            n++;
        envp[n] = xstrdup(val0);
        if (envp[n])
            n++;
        envp[n] = make_kv_str(key1, cfg_key.data);
        if (envp[n])
            n++;
        envp[n] = make_kv_str(val1, header_val);
        bool ok = (envp[n] != NULL);
        if (ok)
            n++;

        sb_free(&cfg_key);
        if (!ok || !envp[n - 5] || !envp[n - 4] || !envp[n - 3] ||
            !envp[n - 2]) {
            free_env(envp);
            return NULL;
        }
    }

    envp[n] = NULL;
    return envp;
}

static int run_cmd_env(char *const argv[], char *const envp[]) {
    pid_t pid;
    int rc =
        posix_spawnp(&pid, argv[0], NULL, NULL, argv, envp ? envp : environ);
    if (rc != 0) {
        fprintf(stderr, "posix_spawnp(%s) failed: %s\n", argv[0], strerror(rc));
        return -1;
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR)
            continue;
        fprintf(stderr, "waitpid(%s) failed: %s\n", argv[0], strerror(errno));
        return -1;
    }

    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    if (WIFSIGNALED(status))
        return 128 + WTERMSIG(status);
    return -1;
}

static int remove_cb(const char *fpath, const struct stat *sb, int typeflag,
                     struct FTW *ftwbuf) {
    (void)sb;
    (void)typeflag;
    (void)ftwbuf;
    if (remove(fpath) != 0) {
        fprintf(stderr, "remove(%s) failed: %s\n", fpath, strerror(errno));
        return -1;
    }
    return 0;
}

static void rm_rf(const char *path) {
    nftw(path, remove_cb, 64, FTW_DEPTH | FTW_PHYS);
}

static bool is_two_hex(const char *s) {
    return hex_val(s[0]) >= 0 && hex_val(s[1]) >= 0 && s[2] == '\0';
}

static char *path_join(const char *a, const char *b) {
    size_t la = strlen(a);
    size_t lb = strlen(b);
    if (la > SIZE_MAX - 2 || lb > SIZE_MAX - 2 - la) {
        fprintf(stderr, "Out of memory\n");
        return NULL;
    }
    char *out = malloc(la + 1 + lb + 1);
    if (!out) {
        fprintf(stderr, "Out of memory\n");
        return NULL;
    }
    memcpy(out, a, la);
    out[la] = '/';
    memcpy(out + la + 1, b, lb + 1);
    return out;
}

/* Returns 1 if bare_dir/lfs/objects contains at least one object file,
 * 0 if none exist, or -1 on OOM / unexpected I/O error. */
static int bare_repo_has_lfs_objects(const char *bare_dir) {
    char *root = path_join(bare_dir, "lfs/objects");
    if (!root)
        return -1;

    DIR *d1 = opendir(root);
    if (!d1) {
        int err = errno;
        free(root);
        return (err == ENOENT) ? 0 : -1;
    }

    int found = 0;
    struct dirent *e1;
    while (!found && (e1 = readdir(d1)) != NULL) {
        if (!is_two_hex(e1->d_name))
            continue;

        char *p1 = path_join(root, e1->d_name);
        if (!p1) {
            found = -1;
            break;
        }

        DIR *d2 = opendir(p1);
        if (!d2) {
            int err = errno;
            free(p1);
            if (err == ENOENT || err == ENOTDIR)
                continue;
            found = -1;
            break;
        }

        struct dirent *e2;
        while (!found && (e2 = readdir(d2)) != NULL) {
            if (!is_two_hex(e2->d_name))
                continue;

            char *p2 = path_join(p1, e2->d_name);
            if (!p2) {
                found = -1;
                break;
            }

            DIR *d3 = opendir(p2);
            if (!d3) {
                int err = errno;
                free(p2);
                if (err == ENOENT || err == ENOTDIR)
                    continue;
                found = -1;
                break;
            }

            struct dirent *e3;
            while (!found && (e3 = readdir(d3)) != NULL) {
                if (strcmp(e3->d_name, ".") == 0 ||
                    strcmp(e3->d_name, "..") == 0) {
                    continue;
                }
                char *p3 = path_join(p2, e3->d_name);
                if (!p3) {
                    found = -1;
                    break;
                }

                struct stat st;
                if (stat(p3, &st) == 0 && S_ISREG(st.st_mode))
                    found = 1;
                free(p3);
            }

            closedir(d3);
            free(p2);
        }

        closedir(d2);
        free(p1);
    }

    closedir(d1);
    free(root);
    return found;
}

/* ------------------------------------------------------------------------- */
/* Subcommands                                                               */
/* ------------------------------------------------------------------------- */

static int cmd_github_repo(int argc, char **argv) {
    const char *src_url = NULL;
    const char *override_user = NULL;
    const char *override_project = NULL;

    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        if (match_opt(argc, argv, &i, "--user", &val)) {
            if (!val)
                return 1;
            override_user = val;
        } else if (match_opt(argc, argv, &i, "--project", &val) ||
                   match_opt(argc, argv, &i, "--repo", &val) ||
                   match_opt(argc, argv, &i, "--repository", &val)) {
            if (!val)
                return 1;
            override_project = val;
        } else if (match_opt(argc, argv, &i, "--source", &val)) {
            if (!val)
                return 1;
            src_url = val;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return 1;
        } else if (!src_url) {
            src_url = argv[i];
        } else {
            usage();
            return 1;
        }
    }

    if (!src_url) {
        usage();
        return 1;
    }

    ParsedUrl parsed = {0};
    int prc = parse_git_url(src_url, &parsed);
    if (prc == ERR_OOM)
        return 1;
    if (prc != 0) {
        fprintf(
            stderr,
            "Invalid source URL (expected scheme://domain/user/repo.git): %s\n",
            src_url);
        return 1;
    }

    const char *user = override_user ? override_user : parsed.user;
    const char *repo = override_project ? override_project : parsed.repo;

    if (!is_valid_segment(user) || !is_valid_segment(repo)) {
        fprintf(stderr, "Invalid user or repository name\n");
        free_parsed_url(&parsed);
        return 1;
    }

    const char *dest_prefix = "https://github.com/";
    const char *dest_suffix = ".git";

    /* Peek at exact escaped output size before allocating or printing. */
    size_t out_bytes = 0;
    if (bash_kv_len_capped("user", user, &out_bytes, MAX_REPO_OUT_BYTES) != 0 ||
        bash_kv_len_capped("repository", repo, &out_bytes,
                           MAX_REPO_OUT_BYTES) != 0 ||
        add_capped(&out_bytes, 6 + strlen("destination") + 1,
                   MAX_REPO_OUT_BYTES) != 0 ||
        bash_val_len_capped(dest_prefix, &out_bytes, MAX_REPO_OUT_BYTES) != 0 ||
        bash_val_len_capped(user, &out_bytes, MAX_REPO_OUT_BYTES) != 0 ||
        bash_val_len_capped(repo, &out_bytes, MAX_REPO_OUT_BYTES) != 0 ||
        bash_val_len_capped(dest_suffix, &out_bytes, MAX_REPO_OUT_BYTES) != 0) {
        fprintf(stderr, "github repo output exceeds %zu bytes\n",
                (size_t)MAX_REPO_OUT_BYTES);
        free_parsed_url(&parsed);
        return 1;
    }

    /* Emit token-free destination URL; push repo injects GH_PAT via git env
     * config. */
    StrBuf dest;
    sb_init(&dest);
    if (sb_append_cstr(&dest, dest_prefix) != 0 ||
        sb_append_cstr(&dest, user) != 0 || sb_append_cstr(&dest, "/") != 0 ||
        sb_append_cstr(&dest, repo) != 0 ||
        sb_append_cstr(&dest, dest_suffix) != 0) {
        sb_free(&dest);
        free_parsed_url(&parsed);
        return 1;
    }

    print_bash_kv("user", user);
    print_bash_kv("repository", repo);
    print_bash_kv("destination", dest.data);

    sb_free(&dest);
    free_parsed_url(&parsed);
    return 0;
}

static int cmd_github_create(int argc, char **argv) {
    const char *pat = getenv("GH_PAT");
    if (!pat || pat[0] == '\0') {
        fprintf(stderr, "GH_PAT must be set\n");
        return 1;
    }

    const char *user_opt = NULL;
    const char *repo_opt = NULL;
    bool is_private = false;

    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        if (match_opt(argc, argv, &i, "--user", &val)) {
            if (!val)
                return 1;
            user_opt = val;
        } else if (match_opt(argc, argv, &i, "--repo", &val) ||
                   match_opt(argc, argv, &i, "--repository", &val) ||
                   match_opt(argc, argv, &i, "--project", &val)) {
            if (!val)
                return 1;
            repo_opt = val;
        } else if (strcmp(argv[i], "--private") == 0) {
            is_private = true;
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return 1;
        }
    }

    char *stdin_user = NULL;
    char *stdin_repo = NULL;
    if ((!user_opt || !repo_opt) && !isatty(STDIN_FILENO)) {
        if (parse_kv_stdin(&stdin_user, &stdin_repo, NULL) != 0) {
            free(stdin_user);
            free(stdin_repo);
            return 1;
        }
    }

    const char *user = user_opt ? user_opt : stdin_user;
    const char *repo = repo_opt ? repo_opt : stdin_repo;

    int rc = 1;
    StrBuf check_url, payload;
    sb_init(&check_url);
    sb_init(&payload);
    HttpResponse resp = {0, {0}};
    bool curl_inited = false;

    if (!is_valid_segment(user) || !is_valid_segment(repo)) {
        fprintf(stderr,
                "Missing or invalid user/repository for github create\n");
        goto cleanup;
    }

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != 0) {
        fprintf(stderr, "curl_global_init failed\n");
        goto cleanup;
    }
    curl_inited = true;

    if (sb_append_cstr(&check_url, "https://api.github.com/repos/") != 0 ||
        sb_append_cstr(&check_url, user) != 0 ||
        sb_append_cstr(&check_url, "/") != 0 ||
        sb_append_cstr(&check_url, repo) != 0) {
        goto cleanup;
    }

    int hrc = http_request("GET", check_url.data, pat, NULL, true, &resp);
    if (hrc != 0) {
        rc = hrc;
        goto cleanup;
    }

    if (resp.status == 200) {
        printf("Repository %s/%s already exists on GitHub.\n", user, repo);
        rc = 0;
        goto cleanup;
    }
    if (resp.status != 404) {
        fprintf(stderr, "Unexpected GitHub API status (%ld) checking %s/%s\n",
                resp.status, user, repo);
        log_http_body(&resp);
        rc = is_transient_http_status(resp.status) ? EXIT_TEMPFAIL : 1;
        goto cleanup;
    }

    sb_free(&resp.body);
    printf("Repository %s/%s not found on GitHub. Creating it...\n", user,
           repo);
    fflush(stdout);

    if (sb_append_cstr(&payload, "{\"name\":") != 0 ||
        sb_append_json_string(&payload, repo) != 0 ||
        sb_append_cstr(&payload, ",\"private\":") != 0 ||
        sb_append_cstr(&payload, is_private ? "true" : "false") != 0 ||
        sb_append_cstr(&payload, "}") != 0) {
        goto cleanup;
    }

    hrc = http_request("POST", "https://api.github.com/user/repos", pat,
                       payload.data, true, &resp);
    if (hrc != 0) {
        rc = hrc;
        goto cleanup;
    }

    if (resp.status != 200 && resp.status != 201) {
        fprintf(stderr, "Failed to create repository %s/%s (HTTP %ld)\n", user,
                repo, resp.status);
        log_http_body(&resp);
        rc = is_transient_http_status(resp.status) ? EXIT_TEMPFAIL : 1;
        goto cleanup;
    }

    printf("Repository %s/%s created!\n", user, repo);
    rc = 0;

cleanup:
    sb_free(&resp.body);
    sb_free(&check_url);
    sb_free(&payload);
    if (curl_inited)
        curl_global_cleanup();
    free(stdin_user);
    free(stdin_repo);
    return rc;
}

static int cmd_push_repo(int argc, char **argv) {
    const char *src_url = NULL;
    const char *dst_opt = NULL;
    const char *repo_opt = NULL;

    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        if (match_opt(argc, argv, &i, "--source", &val)) {
            if (!val)
                return 1;
            src_url = val;
        } else if (match_opt(argc, argv, &i, "--dest", &val) ||
                   match_opt(argc, argv, &i, "--destination", &val)) {
            if (!val)
                return 1;
            dst_opt = val;
        } else if (match_opt(argc, argv, &i, "--repo", &val) ||
                   match_opt(argc, argv, &i, "--repository", &val) ||
                   match_opt(argc, argv, &i, "--project", &val)) {
            if (!val)
                return 1;
            repo_opt = val;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return 1;
        } else if (!src_url) {
            src_url = argv[i];
        } else {
            usage();
            return 1;
        }
    }

    char *stdin_repo = NULL;
    char *stdin_dest = NULL;
    if ((!dst_opt || !repo_opt) && !isatty(STDIN_FILENO)) {
        if (parse_kv_stdin(NULL, &stdin_repo, &stdin_dest) != 0) {
            free(stdin_repo);
            free(stdin_dest);
            return 1;
        }
    }

    ParsedUrl parsed = {0};
    UrlAuth dst_auth = {0};
    StrBuf auth_pair, header_val;
    sb_init(&auth_pair);
    sb_init(&header_val);
    char *b64 = NULL;
    char **clone_env = NULL;
    char **push_env = NULL;

    const char *dst_url = dst_opt ? dst_opt : stdin_dest;
    const char *repo = repo_opt ? repo_opt : stdin_repo;
    int rc = 1;
    char *bare_path = NULL;
    char tmp_tmpl[] = "/tmp/mirror-XXXXXX";
    bool tmp_created = false;

    if (!src_url || src_url[0] == '\0' || src_url[0] == '-') {
        fprintf(stderr, "Missing or invalid --source URL\n");
        goto cleanup;
    }
    if (!dst_url || dst_url[0] == '\0' || dst_url[0] == '-') {
        fprintf(stderr, "Missing or invalid --dest URL\n");
        goto cleanup;
    }

    if (!repo) {
        int prc = parse_git_url(src_url, &parsed);
        if (prc == ERR_OOM)
            goto cleanup;
        if (prc != 0) {
            fprintf(stderr, "Could not derive repository name from source URL; "
                            "pass --repo\n");
            goto cleanup;
        }
        repo = parsed.repo;
    }
    if (!is_valid_segment(repo)) {
        fprintf(stderr, "Invalid repository name: %s\n", repo);
        goto cleanup;
    }

    if (parse_https_auth(dst_url, &dst_auth) != 0) {
        goto cleanup;
    }

    const char *push_target = dst_url;
    if (dst_auth.is_https) {
        push_target = dst_auth.clean_url;
        bool is_github = (strcmp(dst_auth.host_lower, "github.com") == 0);

        if (dst_auth.userinfo) {
            fprintf(
                stderr,
                "warning: stripped embedded credentials from destination URL; "
                "passing them via Authorization header\n");
            if (strchr(dst_auth.userinfo, ':') != NULL) {
                if (sb_append_cstr(&auth_pair, dst_auth.userinfo) != 0)
                    goto cleanup;
            } else if (is_github) {
                if (sb_append_cstr(&auth_pair, "x-access-token:") != 0 ||
                    sb_append_cstr(&auth_pair, dst_auth.userinfo) != 0) {
                    goto cleanup;
                }
            } else {
                if (sb_append_cstr(&auth_pair, dst_auth.userinfo) != 0 ||
                    sb_append_char(&auth_pair, ':') != 0) {
                    goto cleanup;
                }
            }
        } else if (is_github) {
            const char *pat = getenv("GH_PAT");
            if (!pat || pat[0] == '\0') {
                fprintf(stderr, "GH_PAT must be set to push to github.com\n");
                goto cleanup;
            }
            if (sb_append_cstr(&auth_pair, "x-access-token:") != 0 ||
                sb_append_cstr(&auth_pair, pat) != 0) {
                goto cleanup;
            }
        }

        if (auth_pair.len > 0) {
            b64 = base64_encode((const unsigned char *)auth_pair.data,
                                auth_pair.len);
            if (!b64)
                goto cleanup;
            if (sb_append_cstr(&header_val, "Authorization: Basic ") != 0 ||
                sb_append_cstr(&header_val, b64) != 0) {
                goto cleanup;
            }
            push_env = build_git_env(dst_auth.origin_slash, header_val.data);
        } else {
            push_env = build_git_env(NULL, NULL);
        }
    } else {
        push_env = build_git_env(NULL, NULL);
    }

    if (!push_env)
        goto cleanup;

    clone_env = build_git_env(NULL, NULL);
    if (!clone_env)
        goto cleanup;

    if (!mkdtemp(tmp_tmpl)) {
        fprintf(stderr, "mkdtemp failed: %s\n", strerror(errno));
        goto cleanup;
    }
    tmp_created = true;

    size_t bare_len = strlen(tmp_tmpl) + 1 + strlen(repo) + 4 + 1;
    bare_path = malloc(bare_len);
    if (!bare_path) {
        fprintf(stderr, "Out of memory\n");
        goto cleanup;
    }
    snprintf(bare_path, bare_len, "%s/%s.git", tmp_tmpl, repo);

    char *clone_argv[] = {(char *)"git",   (char *)"clone", (char *)"--bare",
                          (char *)src_url, bare_path,       NULL};
    fflush(stdout);
    int clone_rc = run_cmd_env(clone_argv, clone_env);
    if (clone_rc != 0) {
        fprintf(stderr, "git clone failed (exit %d)\n", clone_rc);
        goto cleanup;
    }

    char *lfs_fetch_argv[] = {(char *)"git",    (char *)"-C",
                              bare_path,        (char *)"lfs",
                              (char *)"fetch",  (char *)"--all",
                              (char *)"origin", NULL};
    fflush(stdout);
    int lfs_fetch_rc = run_cmd_env(lfs_fetch_argv, clone_env);
    if (lfs_fetch_rc != 0) {
        fprintf(stderr, "git lfs fetch failed (exit %d)\n", lfs_fetch_rc);
        goto cleanup;
    }

    int has_lfs = bare_repo_has_lfs_objects(bare_path);
    if (has_lfs < 0) {
        fprintf(stderr, "Failed inspecting LFS objects directory\n");
        goto cleanup;
    }
    if (has_lfs == 1) {
        char *remote_add_argv[] = {(char *)"git",
                                   (char *)"-C",
                                   bare_path,
                                   (char *)"remote",
                                   (char *)"add",
                                   (char *)"mirror-dest",
                                   (char *)push_target,
                                   NULL};
        fflush(stdout);
        int remote_rc = run_cmd_env(remote_add_argv, clone_env);
        if (remote_rc != 0) {
            fprintf(stderr, "git remote add mirror-dest failed (exit %d)\n",
                    remote_rc);
            goto cleanup;
        }

        char *lfs_push_argv[] = {(char *)"git",
                                 (char *)"-C",
                                 bare_path,
                                 (char *)"lfs",
                                 (char *)"push",
                                 (char *)"--all",
                                 (char *)"mirror-dest",
                                 NULL};
        fflush(stdout);
        int lfs_push_rc = run_cmd_env(lfs_push_argv, push_env);
        if (lfs_push_rc != 0) {
            fprintf(stderr, "git lfs push failed (exit %d)\n", lfs_push_rc);
            goto cleanup;
        }
    }

    char *push_argv[] = {(char *)"git",
                         (char *)"-C",
                         bare_path,
                         (char *)"push",
                         (char *)"--prune",
                         (char *)push_target,
                         (char *)"+refs/heads/*:refs/heads/*",
                         (char *)"+refs/tags/*:refs/tags/*",
                         NULL};
    fflush(stdout);
    int push_rc = run_cmd_env(push_argv, push_env);
    if (push_rc != 0) {
        fprintf(stderr, "git push failed (exit %d)\n", push_rc);
        goto cleanup;
    }

    rc = 0;

cleanup:
    if (tmp_created)
        rm_rf(tmp_tmpl);
    free_env(push_env);
    free_env(clone_env);
    if (b64) {
        secure_zero(b64, strlen(b64));
        free(b64);
    }
    sb_secure_free(&header_val);
    sb_secure_free(&auth_pair);
    free_url_auth(&dst_auth);
    free(bare_path);
    free_parsed_url(&parsed);
    free(stdin_repo);
    free(stdin_dest);
    return rc;
}

static int cmd_push_metadata(int argc, char **argv) {
    const char *pat = getenv("GH_PAT");
    if (!pat || pat[0] == '\0') {
        fprintf(stderr, "GH_PAT must be set\n");
        return 1;
    }

    const char *src_url = NULL;
    const char *platform = NULL;
    const char *user_opt = NULL;
    const char *repo_opt = NULL;

    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        if (match_opt(argc, argv, &i, "--source", &val)) {
            if (!val)
                return 1;
            src_url = val;
        } else if (match_opt(argc, argv, &i, "--platform", &val)) {
            if (!val)
                return 1;
            platform = val;
        } else if (match_opt(argc, argv, &i, "--user", &val)) {
            if (!val)
                return 1;
            user_opt = val;
        } else if (match_opt(argc, argv, &i, "--repo", &val) ||
                   match_opt(argc, argv, &i, "--repository", &val) ||
                   match_opt(argc, argv, &i, "--project", &val)) {
            if (!val)
                return 1;
            repo_opt = val;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return 1;
        } else if (!src_url) {
            src_url = argv[i];
        } else {
            usage();
            return 1;
        }
    }

    if (!src_url || !platform) {
        usage();
        return 1;
    }

    char *stdin_user = NULL;
    char *stdin_repo = NULL;
    if ((!user_opt || !repo_opt) && !isatty(STDIN_FILENO)) {
        if (parse_kv_stdin(&stdin_user, &stdin_repo, NULL) != 0) {
            free(stdin_user);
            free(stdin_repo);
            return 1;
        }
    }

    ParsedUrl parsed = {0};
    int prc = parse_git_url(src_url, &parsed);
    if (prc == ERR_OOM) {
        free(stdin_user);
        free(stdin_repo);
        return 1;
    }
    bool has_parsed = (prc == 0);

    const char *gh_user =
        user_opt
            ? user_opt
            : (stdin_user ? stdin_user : (has_parsed ? parsed.user : NULL));
    const char *gh_repo =
        repo_opt
            ? repo_opt
            : (stdin_repo ? stdin_repo : (has_parsed ? parsed.repo : NULL));

    int rc = 1;
    bool curl_inited = false;
    StrBuf api_url, full_desc, payload, patch_url;
    sb_init(&api_url);
    sb_init(&full_desc);
    sb_init(&payload);
    sb_init(&patch_url);
    HttpResponse resp = {0, {0}};
    char *raw_desc = NULL;
    bool sync_description = false;

    if (!is_valid_segment(gh_user) || !is_valid_segment(gh_repo)) {
        fprintf(stderr, "Missing or invalid target GitHub user/repository\n");
        goto cleanup;
    }

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != 0) {
        fprintf(stderr, "curl_global_init failed\n");
        goto cleanup;
    }
    curl_inited = true;

    if (strcmp(platform, "git") == 0) {
        printf("Platform 'git' does not support description fetching; syncing "
               "homepage only.\n");
    } else if (strcmp(platform, "forgejo") == 0 ||
               strcmp(platform, "gitea") == 0) {
        if (!has_parsed) {
            fprintf(stderr, "Invalid source URL for %s API: %s\n", platform,
                    src_url);
            goto cleanup;
        }
        if (sb_append_cstr(&api_url, parsed.origin) != 0 ||
            sb_append_cstr(&api_url, "/api/v1/repos/") != 0 ||
            sb_append_cstr(&api_url, parsed.user) != 0 ||
            sb_append_cstr(&api_url, "/") != 0 ||
            sb_append_cstr(&api_url, parsed.repo) != 0) {
            goto cleanup;
        }
        int hrc = http_request("GET", api_url.data, NULL, NULL, false, &resp);
        if (hrc != 0) {
            rc = hrc;
            goto cleanup;
        }
        if (resp.status != 200) {
            fprintf(stderr, "Failed to fetch %s metadata (HTTP %ld)\n",
                    platform, resp.status);
            log_http_body(&resp);
            rc = is_transient_http_status(resp.status) ? EXIT_TEMPFAIL : 1;
            goto cleanup;
        }
        sync_description = true;
    } else if (strcmp(platform, "github") == 0) {
        if (!has_parsed) {
            fprintf(stderr, "Invalid source URL for GitHub API: %s\n", src_url);
            goto cleanup;
        }
        if (sb_append_cstr(&api_url, "https://api.github.com/repos/") != 0 ||
            sb_append_cstr(&api_url, parsed.user) != 0 ||
            sb_append_cstr(&api_url, "/") != 0 ||
            sb_append_cstr(&api_url, parsed.repo) != 0) {
            goto cleanup;
        }
        int hrc = http_request("GET", api_url.data, pat, NULL, true, &resp);
        if (hrc != 0) {
            rc = hrc;
            goto cleanup;
        }
        if (resp.status != 200) {
            fprintf(stderr,
                    "Failed to fetch GitHub source metadata (HTTP %ld)\n",
                    resp.status);
            log_http_body(&resp);
            rc = is_transient_http_status(resp.status) ? EXIT_TEMPFAIL : 1;
            goto cleanup;
        }
        sync_description = true;
    } else {
        fprintf(stderr,
                "Unsupported platform '%s' (expected: forgejo, gitea, github, "
                "git)\n",
                platform);
        goto cleanup;
    }

    if (sync_description) {
        int jrc = json_get_top_level_string(
            resp.body.data ? resp.body.data : "", "description", &raw_desc);
        if (jrc == ERR_OOM) {
            goto cleanup;
        }
        if (jrc < 0) {
            fprintf(stderr,
                    "Failed to parse 'description' from API response\n");
            goto cleanup;
        }
        if (jrc == 0) {
            raw_desc = xstrdup("");
            if (!raw_desc)
                goto cleanup;
        }
        sb_free(&resp.body);

        if (sb_append_cstr(&full_desc, MIRROR_PREFIX) != 0 ||
            sb_append_cstr(&full_desc, raw_desc) != 0) {
            goto cleanup;
        }
        size_t cut = utf8_truncate_len(full_desc.data, MAX_DESC_CHARS);
        full_desc.data[cut] = '\0';
        full_desc.len = cut;

        if (sb_append_cstr(&payload, "{\"description\":") != 0 ||
            sb_append_json_string(&payload, full_desc.data) != 0 ||
            sb_append_cstr(&payload, ",\"homepage\":") != 0 ||
            sb_append_json_string(&payload, src_url) != 0 ||
            sb_append_cstr(&payload, "}") != 0) {
            goto cleanup;
        }
    } else {
        if (sb_append_cstr(&payload, "{\"homepage\":") != 0 ||
            sb_append_json_string(&payload, src_url) != 0 ||
            sb_append_cstr(&payload, "}") != 0) {
            goto cleanup;
        }
    }

    if (sb_append_cstr(&patch_url, "https://api.github.com/repos/") != 0 ||
        sb_append_cstr(&patch_url, gh_user) != 0 ||
        sb_append_cstr(&patch_url, "/") != 0 ||
        sb_append_cstr(&patch_url, gh_repo) != 0) {
        goto cleanup;
    }

    int hrc =
        http_request("PATCH", patch_url.data, pat, payload.data, true, &resp);
    if (hrc != 0) {
        rc = hrc;
        goto cleanup;
    }

    if (resp.status != 200) {
        fprintf(stderr,
                "Failed to update GitHub metadata for %s/%s (HTTP %ld)\n",
                gh_user, gh_repo, resp.status);
        log_http_body(&resp);
        rc = is_transient_http_status(resp.status) ? EXIT_TEMPFAIL : 1;
        goto cleanup;
    }

    printf("%s synced!\n",
           sync_description ? "Description and homepage" : "Homepage");
    rc = 0;

cleanup:
    free(raw_desc);
    sb_free(&resp.body);
    sb_free(&api_url);
    sb_free(&full_desc);
    sb_free(&payload);
    sb_free(&patch_url);
    if (curl_inited)
        curl_global_cleanup();
    free_parsed_url(&parsed);
    free(stdin_user);
    free(stdin_repo);
    return rc;
}

typedef struct {
    uint64_t id;
    bool has_id;
    char *name;
    char *label;        /* NULL if absent or empty */
    char *download_url; /* browser_download_url or GitHub API asset URL */
    bool use_github_auth;
    uint64_t size;
    bool has_size;
} ReleaseAsset;

typedef struct {
    uint64_t id;
    bool has_id;
    char *tag_name;
    char *name;
    char *body;
    bool prerelease;
    bool draft;
    ReleaseAsset *assets;
    size_t asset_count;
    size_t asset_cap;
} Release;

typedef struct {
    Release *items;
    size_t count;
    size_t cap;
} ReleaseList;

static void release_asset_free(ReleaseAsset *a) {
    free(a->name);
    free(a->label);
    free(a->download_url);
    memset(a, 0, sizeof(*a));
}

static void release_free(Release *r) {
    free(r->tag_name);
    free(r->name);
    free(r->body);
    for (size_t i = 0; i < r->asset_count; i++)
        release_asset_free(&r->assets[i]);
    free(r->assets);
    memset(r, 0, sizeof(*r));
}

static void release_list_free(ReleaseList *list) {
    for (size_t i = 0; i < list->count; i++)
        release_free(&list->items[i]);
    free(list->items);
    memset(list, 0, sizeof(*list));
}

static int release_add_asset(Release *r, ReleaseAsset *a) {
    if (r->asset_count == r->asset_cap) {
        size_t new_cap = r->asset_cap ? r->asset_cap : 8;
        if (r->asset_cap > SIZE_MAX / 2) {
            fprintf(stderr, "Out of memory\n");
            return -1;
        }
        if (r->asset_cap)
            new_cap = r->asset_cap * 2;
        if (new_cap > SIZE_MAX / sizeof(ReleaseAsset)) {
            fprintf(stderr, "Out of memory\n");
            return -1;
        }
        ReleaseAsset *tmp = realloc(r->assets, new_cap * sizeof(ReleaseAsset));
        if (!tmp) {
            fprintf(stderr, "Out of memory\n");
            return -1;
        }
        r->assets = tmp;
        r->asset_cap = new_cap;
    }
    r->assets[r->asset_count++] = *a;
    memset(a, 0, sizeof(*a));
    return 0;
}

static int release_list_push(ReleaseList *list, Release *r) {
    if (list->count == list->cap) {
        size_t new_cap = list->cap ? list->cap : 8;
        if (list->cap > SIZE_MAX / 2) {
            fprintf(stderr, "Out of memory\n");
            return -1;
        }
        if (list->cap)
            new_cap = list->cap * 2;
        if (new_cap > SIZE_MAX / sizeof(Release)) {
            fprintf(stderr, "Out of memory\n");
            return -1;
        }
        Release *tmp = realloc(list->items, new_cap * sizeof(Release));
        if (!tmp) {
            fprintf(stderr, "Out of memory\n");
            return -1;
        }
        list->items = tmp;
        list->cap = new_cap;
    }
    list->items[list->count++] = *r;
    memset(r, 0, sizeof(*r));
    return 0;
}

static Release *release_list_find_by_tag(ReleaseList *list, const char *tag) {
    for (size_t i = 0; i < list->count; i++) {
        if (strcmp(list->items[i].tag_name, tag) == 0)
            return &list->items[i];
    }
    return NULL;
}

static cJSON *parse_json_buf(const StrBuf *sb) {
    if (!sb->data || sb->len == 0)
        return NULL;
    if (memchr(sb->data, '\0', sb->len) != NULL)
        return NULL;
    return cJSON_Parse(sb->data);
}

static bool json_get_u64(const cJSON *obj, const char *key, uint64_t *out) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsNumber(item))
        return false;
    double d = item->valuedouble;
    /* 2^53 is the exact integer ceiling of IEEE-754 double. */
    if (!(d >= 0.0 && d < 9007199254740992.0))
        return false;
    uint64_t v = (uint64_t)d;
    if ((double)v != d)
        return false;
    *out = v;
    return true;
}

static bool json_get_bool(const cJSON *obj, const char *key) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsBool(item) && cJSON_IsTrue(item);
}

static int json_dup_str_or_empty(const cJSON *obj, const char *key,
                                 char **out) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    const char *s = (cJSON_IsString(item) && item->valuestring)
                        ? item->valuestring
                        : "";
    *out = xstrdup(s);
    return *out ? 0 : -1;
}

static int json_dup_nonempty_str(const cJSON *obj, const char *key,
                                 char **out) {
    *out = NULL;
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsString(item) || !item->valuestring ||
        item->valuestring[0] == '\0') {
        return 0;
    }
    *out = xstrdup(item->valuestring);
    return *out ? 1 : -1;
}

static char *build_release_payload(const Release *r) {
    cJSON *obj = cJSON_CreateObject();
    if (!obj) {
        fprintf(stderr, "Out of memory\n");
        return NULL;
    }
    if (!cJSON_AddStringToObject(obj, "tag_name", r->tag_name) ||
        !cJSON_AddStringToObject(obj, "name", r->name ? r->name : "") ||
        !cJSON_AddStringToObject(obj, "body", r->body ? r->body : "") ||
        !cJSON_AddBoolToObject(obj, "prerelease", r->prerelease ? 1 : 0) ||
        !cJSON_AddBoolToObject(obj, "draft", r->draft ? 1 : 0)) {
        fprintf(stderr, "Out of memory\n");
        cJSON_Delete(obj);
        return NULL;
    }
    char *json = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (!json) {
        fprintf(stderr, "Out of memory\n");
        return NULL;
    }
    return json;
}

static int parse_and_add_asset(const cJSON *obj, bool is_github_src,
                               Release *rel) {
    if (!cJSON_IsObject(obj))
        return 0;

    ReleaseAsset a;
    memset(&a, 0, sizeof(a));

    int nrc = json_dup_nonempty_str(obj, "name", &a.name);
    if (nrc < 0)
        return -1;
    if (nrc == 0)
        return 0;

    if (json_dup_nonempty_str(obj, "label", &a.label) < 0) {
        release_asset_free(&a);
        return -1;
    }

    a.has_id = json_get_u64(obj, "id", &a.id);
    a.has_size = json_get_u64(obj, "size", &a.size);

    /* For GitHub sources, prefer the API asset URL so private repos work;
     * libcurl omits Authorization on cross-origin redirects. */
    if (is_github_src) {
        int urc = json_dup_nonempty_str(obj, "url", &a.download_url);
        if (urc < 0) {
            release_asset_free(&a);
            return -1;
        }
        if (urc == 1)
            a.use_github_auth = true;
    }
    if (!a.download_url) {
        if (json_dup_nonempty_str(obj, "browser_download_url",
                                  &a.download_url) < 0) {
            release_asset_free(&a);
            return -1;
        }
        a.use_github_auth = false;
    }

    if (release_add_asset(rel, &a) != 0) {
        release_asset_free(&a);
        return -1;
    }
    return 0;
}

static int fetch_github_release_assets(const char *pat, const char *user,
                                       const char *repo, uint64_t rel_id,
                                       bool is_github_src, Release *rel) {
    const int per_page = 100;
    for (unsigned int page = 1; page <= MAX_RELEASE_PAGES; page++) {
        StrBuf url;
        sb_init(&url);
        char query[96];
        snprintf(query, sizeof(query), "/releases/%" PRIu64 "/assets?page=%u&per_page=%d",
                 rel_id, page, per_page);
        if (sb_append_cstr(&url, "https://api.github.com/repos/") != 0 ||
            sb_append_cstr(&url, user) != 0 || sb_append_cstr(&url, "/") != 0 ||
            sb_append_cstr(&url, repo) != 0 || sb_append_cstr(&url, query) != 0) {
            sb_free(&url);
            return 1;
        }

        HttpResponse resp = {0, {0}};
        int hrc = http_request("GET", url.data, pat, NULL, true, &resp);
        sb_free(&url);
        if (hrc != 0)
            return hrc;

        if (resp.status != 200) {
            fprintf(stderr,
                    "Failed to fetch GitHub release assets for %s/%s "
                    "release %" PRIu64 " (HTTP %ld)\n",
                    user, repo, rel_id, resp.status);
            log_http_body(&resp);
            sb_free(&resp.body);
            return is_transient_http_status(resp.status) ? EXIT_TEMPFAIL : 1;
        }

        cJSON *arr = parse_json_buf(&resp.body);
        sb_free(&resp.body);
        if (!cJSON_IsArray(arr)) {
            cJSON_Delete(arr);
            fprintf(stderr, "Invalid JSON array in GitHub release assets\n");
            return 1;
        }

        int count = cJSON_GetArraySize(arr);
        const cJSON *el = NULL;
        cJSON_ArrayForEach(el, arr) {
            if (parse_and_add_asset(el, is_github_src, rel) != 0) {
                cJSON_Delete(arr);
                return 1;
            }
        }
        cJSON_Delete(arr);

        if (count < per_page)
            return 0;
    }

    fprintf(stderr, "Exceeded asset pagination limit for release %" PRIu64 "\n",
            rel_id);
    return 1;
}

static int fetch_releases_all(const char *origin, const char *user,
                              const char *repo, const char *bearer_token,
                              bool is_github, bool is_github_src,
                              ReleaseList *out) {
    /* Older Forgejo/Gitea instances cap limit at 50 even if 100 is requested. */
    const int per_page = is_github ? 100 : 50;

    for (unsigned int page = 1; page <= MAX_RELEASE_PAGES; page++) {
        StrBuf url;
        sb_init(&url);
        char query[64];
        if (is_github) {
            snprintf(query, sizeof(query), "/releases?page=%u&per_page=%d",
                     page, per_page);
            if (sb_append_cstr(&url, "https://api.github.com/repos/") != 0 ||
                sb_append_cstr(&url, user) != 0 ||
                sb_append_cstr(&url, "/") != 0 ||
                sb_append_cstr(&url, repo) != 0 ||
                sb_append_cstr(&url, query) != 0) {
                sb_free(&url);
                return 1;
            }
        } else {
            snprintf(query, sizeof(query), "/releases?page=%u&limit=%d", page,
                     per_page);
            if (sb_append_cstr(&url, origin) != 0 ||
                sb_append_cstr(&url, "/api/v1/repos/") != 0 ||
                sb_append_cstr(&url, user) != 0 ||
                sb_append_cstr(&url, "/") != 0 ||
                sb_append_cstr(&url, repo) != 0 ||
                sb_append_cstr(&url, query) != 0) {
                sb_free(&url);
                return 1;
            }
        }

        HttpResponse resp = {0, {0}};
        int hrc = http_request("GET", url.data, bearer_token, NULL, is_github,
                               &resp);
        sb_free(&url);
        if (hrc != 0)
            return hrc;

        if (resp.status != 200) {
            fprintf(stderr, "Failed to fetch releases for %s/%s (HTTP %ld)\n",
                    user, repo, resp.status);
            log_http_body(&resp);
            sb_free(&resp.body);
            return is_transient_http_status(resp.status) ? EXIT_TEMPFAIL : 1;
        }

        cJSON *arr = parse_json_buf(&resp.body);
        sb_free(&resp.body);
        if (!cJSON_IsArray(arr)) {
            cJSON_Delete(arr);
            fprintf(stderr, "Invalid JSON array in releases response\n");
            return 1;
        }

        int count = cJSON_GetArraySize(arr);
        const cJSON *el = NULL;
        cJSON_ArrayForEach(el, arr) {
            if (!cJSON_IsObject(el))
                continue;

            Release rel;
            memset(&rel, 0, sizeof(rel));

            int trc = json_dup_nonempty_str(el, "tag_name", &rel.tag_name);
            if (trc < 0) {
                cJSON_Delete(arr);
                return 1;
            }
            if (trc == 0)
                continue;

            if (release_list_find_by_tag(out, rel.tag_name) != NULL) {
                release_free(&rel);
                continue;
            }

            rel.has_id = json_get_u64(el, "id", &rel.id);
            rel.prerelease = json_get_bool(el, "prerelease");
            rel.draft = json_get_bool(el, "draft");

            if (json_dup_str_or_empty(el, "name", &rel.name) != 0 ||
                json_dup_str_or_empty(el, "body", &rel.body) != 0) {
                release_free(&rel);
                cJSON_Delete(arr);
                return 1;
            }

            const cJSON *assets = cJSON_GetObjectItemCaseSensitive(el, "assets");
            if (is_github && rel.has_id && cJSON_IsArray(assets) &&
                cJSON_GetArraySize(assets) >= per_page) {
                int arc = fetch_github_release_assets(
                    bearer_token, user, repo, rel.id, is_github_src, &rel);
                if (arc != 0) {
                    release_free(&rel);
                    cJSON_Delete(arr);
                    return arc;
                }
            } else if (cJSON_IsArray(assets)) {
                const cJSON *a = NULL;
                cJSON_ArrayForEach(a, assets) {
                    if (parse_and_add_asset(a, is_github_src, &rel) != 0) {
                        release_free(&rel);
                        cJSON_Delete(arr);
                        return 1;
                    }
                }
            }

            if (release_list_push(out, &rel) != 0) {
                release_free(&rel);
                cJSON_Delete(arr);
                return 1;
            }
        }
        cJSON_Delete(arr);

        if (count < per_page)
            return 0;
    }

    fprintf(stderr, "Exceeded release pagination limit for %s/%s\n", user,
            repo);
    return 1;
}

/* Matches GitHub destination assets by label first (preserving original source
 * names that GitHub normalizes in `name`), falling back to `name` only when
 * `label` is absent/empty. */
static const ReleaseAsset *find_matching_dst_asset(const Release *dst_rel,
                                                   const char *src_name) {
    for (size_t i = 0; i < dst_rel->asset_count; i++) {
        const ReleaseAsset *da = &dst_rel->assets[i];
        if (da->label && da->label[0] != '\0' &&
            strcmp(da->label, src_name) == 0) {
            return da;
        }
    }
    for (size_t i = 0; i < dst_rel->asset_count; i++) {
        const ReleaseAsset *da = &dst_rel->assets[i];
        if ((!da->label || da->label[0] == '\0') &&
            strcmp(da->name, src_name) == 0) {
            return da;
        }
    }
    return NULL;
}

static int sync_release_asset(CURL *esc_curl, const char *pat,
                              const char *gh_user, const char *gh_repo,
                              const char *tag_name, uint64_t dst_rel_id,
                              const ReleaseAsset *sa, const ReleaseAsset *da) {
    if (sa->has_size && sa->size >= MAX_ASSET_BYTES) {
        fprintf(stderr,
                "warning: skipping oversized asset '%s' in release '%s' "
                "(%" PRIu64 " bytes)\n",
                sa->name, tag_name, sa->size);
        return 0;
    }

    if (da && sa->has_size && da->has_size && da->size == sa->size) {
        printf("  Asset '%s' already up to date (%" PRIu64 " bytes).\n",
               sa->name, sa->size);
        return 0;
    }

    if (!sa->download_url ||
        (!starts_with(sa->download_url, "https://") &&
         !starts_with(sa->download_url, "http://"))) {
        fprintf(stderr,
                "warning: skipping asset '%s' in release '%s' (missing or "
                "unsupported download URL)\n",
                sa->name, tag_name);
        return 0;
    }

    size_t name_len = strlen(sa->name);
    if (name_len > (size_t)INT_MAX) {
        fprintf(stderr, "Asset name too long in release '%s'\n", tag_name);
        return 1;
    }

    int rc = 1;
    FILE *fp = NULL;
    char *enc = NULL;
    StrBuf del_url, upload_url;
    sb_init(&del_url);
    sb_init(&upload_url);
    HttpResponse resp = {0, {0}};

    char tmp_tmpl[] = "/tmp/mirror-asset-XXXXXX";
    int fd = mkstemp(tmp_tmpl);
    if (fd < 0) {
        fprintf(stderr, "mkstemp failed: %s\n", strerror(errno));
        goto cleanup;
    }
    /* Unlink immediately so storage is reclaimed even on abrupt termination. */
    if (unlink(tmp_tmpl) != 0) {
        fprintf(stderr, "unlink(%s) failed: %s\n", tmp_tmpl, strerror(errno));
        close(fd);
        goto cleanup;
    }
    fp = fdopen(fd, "w+b");
    if (!fp) {
        fprintf(stderr, "fdopen failed: %s\n", strerror(errno));
        close(fd);
        goto cleanup;
    }

    uint64_t dl_bytes = 0;
    const char *dl_token = sa->use_github_auth ? pat : NULL;
    const char *dl_accept =
        sa->use_github_auth ? "Accept: application/octet-stream" : NULL;

    int drc = http_download_to_fp(sa->download_url, dl_token, dl_accept, fp,
                                  MAX_ASSET_BYTES - 1ULL, &dl_bytes, &resp);
    if (drc == ERR_TOO_LARGE) {
        fprintf(stderr,
                "warning: skipping oversized asset '%s' in release '%s'\n",
                sa->name, tag_name);
        rc = 0;
        goto cleanup;
    }
    if (drc != 0) {
        rc = drc;
        goto cleanup;
    }
    if (resp.status < 200 || resp.status >= 300) {
        fprintf(stderr,
                "Failed to download asset '%s' for release '%s' (HTTP %ld)\n",
                sa->name, tag_name, resp.status);
        log_http_body(&resp);
        rc = is_transient_http_status(resp.status) ? EXIT_TEMPFAIL : 1;
        goto cleanup;
    }
    sb_free(&resp.body);

    /* Guard against stale source metadata reporting a different size. */
    if (da && da->has_size && da->size == dl_bytes) {
        printf("  Asset '%s' already up to date (%" PRIu64 " bytes).\n",
               sa->name, dl_bytes);
        rc = 0;
        goto cleanup;
    }

    /* Delete the existing destination asset only after downloading the new one. */
    if (da) {
        if (!da->has_id) {
            fprintf(stderr,
                    "Destination asset '%s' in release '%s' missing ID\n",
                    sa->name, tag_name);
            goto cleanup;
        }
        char id_buf[32];
        snprintf(id_buf, sizeof(id_buf), "%" PRIu64, da->id);
        if (sb_append_cstr(&del_url, "https://api.github.com/repos/") != 0 ||
            sb_append_cstr(&del_url, gh_user) != 0 ||
            sb_append_cstr(&del_url, "/") != 0 ||
            sb_append_cstr(&del_url, gh_repo) != 0 ||
            sb_append_cstr(&del_url, "/releases/assets/") != 0 ||
            sb_append_cstr(&del_url, id_buf) != 0) {
            goto cleanup;
        }

        int hrc = http_request("DELETE", del_url.data, pat, NULL, true, &resp);
        if (hrc != 0) {
            rc = hrc;
            goto cleanup;
        }
        if (resp.status != 204 && resp.status != 200) {
            fprintf(stderr,
                    "Failed to delete stale asset '%s' in release '%s' "
                    "(HTTP %ld)\n",
                    sa->name, tag_name, resp.status);
            log_http_body(&resp);
            rc = is_transient_http_status(resp.status) ? EXIT_TEMPFAIL : 1;
            goto cleanup;
        }
        sb_free(&resp.body);
    }

    if (fseeko(fp, 0, SEEK_SET) != 0) {
        fprintf(stderr, "fseeko failed: %s\n", strerror(errno));
        goto cleanup;
    }

    enc = curl_easy_escape(esc_curl, sa->name, (int)name_len);
    if (!enc) {
        fprintf(stderr, "Out of memory\n");
        goto cleanup;
    }

    char rel_id_buf[32];
    snprintf(rel_id_buf, sizeof(rel_id_buf), "%" PRIu64, dst_rel_id);
    if (sb_append_cstr(&upload_url, "https://uploads.github.com/repos/") != 0 ||
        sb_append_cstr(&upload_url, gh_user) != 0 ||
        sb_append_cstr(&upload_url, "/") != 0 ||
        sb_append_cstr(&upload_url, gh_repo) != 0 ||
        sb_append_cstr(&upload_url, "/releases/") != 0 ||
        sb_append_cstr(&upload_url, rel_id_buf) != 0 ||
        sb_append_cstr(&upload_url, "/assets?name=") != 0 ||
        sb_append_cstr(&upload_url, enc) != 0 ||
        sb_append_cstr(&upload_url, "&label=") != 0 ||
        sb_append_cstr(&upload_url, enc) != 0) {
        goto cleanup;
    }

    int urc = http_upload_from_fp(upload_url.data, pat, fp, dl_bytes, &resp);
    if (urc == ERR_TOO_LARGE) {
        fprintf(stderr,
                "warning: skipping oversized asset '%s' in release '%s'\n",
                sa->name, tag_name);
        rc = 0;
        goto cleanup;
    }
    if (urc != 0) {
        rc = urc;
        goto cleanup;
    }
    if (resp.status != 200 && resp.status != 201) {
        fprintf(stderr,
                "Failed to upload asset '%s' for release '%s' (HTTP %ld)\n",
                sa->name, tag_name, resp.status);
        log_http_body(&resp);
        rc = is_transient_http_status(resp.status) ? EXIT_TEMPFAIL : 1;
        goto cleanup;
    }

    printf("  Uploaded asset '%s' (%" PRIu64 " bytes).\n", sa->name, dl_bytes);
    rc = 0;

cleanup:
    sb_free(&resp.body);
    sb_free(&upload_url);
    sb_free(&del_url);
    if (enc)
        curl_free(enc);
    if (fp)
        fclose(fp);
    return rc;
}

static int cmd_push_releases(int argc, char **argv) {
    const char *src_url = NULL;
    const char *platform = NULL;
    const char *user_opt = NULL;
    const char *repo_opt = NULL;

    for (int i = 0; i < argc; i++) {
        const char *val = NULL;
        if (match_opt(argc, argv, &i, "--source", &val)) {
            if (!val)
                return 1;
            src_url = val;
        } else if (match_opt(argc, argv, &i, "--platform", &val)) {
            if (!val)
                return 1;
            platform = val;
        } else if (match_opt(argc, argv, &i, "--user", &val)) {
            if (!val)
                return 1;
            user_opt = val;
        } else if (match_opt(argc, argv, &i, "--repo", &val) ||
                   match_opt(argc, argv, &i, "--repository", &val) ||
                   match_opt(argc, argv, &i, "--project", &val)) {
            if (!val)
                return 1;
            repo_opt = val;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return 1;
        } else if (!src_url) {
            src_url = argv[i];
        } else {
            usage();
            return 1;
        }
    }

    if (!src_url || !platform) {
        usage();
        return 1;
    }

    if (strcmp(platform, "git") == 0) {
        printf("Platform 'git' does not support releases; skipping.\n");
        return 0;
    }

    bool is_github_src = (strcmp(platform, "github") == 0);
    if (!is_github_src && strcmp(platform, "forgejo") != 0 &&
        strcmp(platform, "gitea") != 0) {
        fprintf(stderr,
                "Unsupported platform '%s' (expected: forgejo, gitea, github, "
                "git)\n",
                platform);
        return 1;
    }

    const char *pat = getenv("GH_PAT");
    if (!pat || pat[0] == '\0') {
        fprintf(stderr, "GH_PAT must be set\n");
        return 1;
    }

    char *stdin_user = NULL;
    char *stdin_repo = NULL;
    if ((!user_opt || !repo_opt) && !isatty(STDIN_FILENO)) {
        if (parse_kv_stdin(&stdin_user, &stdin_repo, NULL) != 0) {
            free(stdin_user);
            free(stdin_repo);
            return 1;
        }
    }

    ParsedUrl parsed = {0};
    int prc = parse_git_url(src_url, &parsed);
    if (prc == ERR_OOM) {
        free(stdin_user);
        free(stdin_repo);
        return 1;
    }
    if (prc != 0) {
        fprintf(stderr, "Invalid source URL for %s API: %s\n", platform,
                src_url);
        free(stdin_user);
        free(stdin_repo);
        return 1;
    }

    const char *gh_user =
        user_opt ? user_opt : (stdin_user ? stdin_user : parsed.user);
    const char *gh_repo =
        repo_opt ? repo_opt : (stdin_repo ? stdin_repo : parsed.repo);

    int rc = 1;
    bool curl_inited = false;
    CURL *esc_curl = NULL;
    ReleaseList src_rels = {0};
    ReleaseList dst_rels = {0};

    if (!is_valid_segment(gh_user) || !is_valid_segment(gh_repo)) {
        fprintf(stderr, "Missing or invalid target GitHub user/repository\n");
        goto cleanup;
    }

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != 0) {
        fprintf(stderr, "curl_global_init failed\n");
        goto cleanup;
    }
    curl_inited = true;

    esc_curl = curl_easy_init();
    if (!esc_curl) {
        fprintf(stderr, "curl_easy_init failed\n");
        goto cleanup;
    }

    rc = fetch_releases_all(parsed.origin, parsed.user, parsed.repo,
                            is_github_src ? pat : NULL, is_github_src,
                            is_github_src, &src_rels);
    if (rc != 0)
        goto cleanup;

    if (src_rels.count == 0) {
        printf("No releases found on source.\n");
        rc = 0;
        goto cleanup;
    }

    rc = fetch_releases_all(NULL, gh_user, gh_repo, pat, true, false, &dst_rels);
    if (rc != 0)
        goto cleanup;

    /* Iterate oldest-to-newest so created releases preserve chronological order. */
    for (size_t i = src_rels.count; i-- > 0;) {
        const Release *sr = &src_rels.items[i];
        const Release *dr = release_list_find_by_tag(&dst_rels, sr->tag_name);
        uint64_t dst_rel_id = 0;

        if (!dr) {
            printf("Creating release %s on GitHub...\n", sr->tag_name);
            fflush(stdout);

            char *payload = build_release_payload(sr);
            if (!payload) {
                rc = 1;
                goto cleanup;
            }

            StrBuf create_url;
            sb_init(&create_url);
            if (sb_append_cstr(&create_url, "https://api.github.com/repos/") !=
                    0 ||
                sb_append_cstr(&create_url, gh_user) != 0 ||
                sb_append_cstr(&create_url, "/") != 0 ||
                sb_append_cstr(&create_url, gh_repo) != 0 ||
                sb_append_cstr(&create_url, "/releases") != 0) {
                sb_free(&create_url);
                cJSON_free(payload);
                rc = 1;
                goto cleanup;
            }

            HttpResponse resp = {0, {0}};
            int hrc = http_request("POST", create_url.data, pat, payload, true,
                                   &resp);
            sb_free(&create_url);
            cJSON_free(payload);
            if (hrc != 0) {
                rc = hrc;
                goto cleanup;
            }
            if (resp.status != 200 && resp.status != 201) {
                fprintf(stderr, "Failed to create release '%s' (HTTP %ld)\n",
                        sr->tag_name, resp.status);
                log_http_body(&resp);
                sb_free(&resp.body);
                rc = is_transient_http_status(resp.status) ? EXIT_TEMPFAIL : 1;
                goto cleanup;
            }

            cJSON *created = parse_json_buf(&resp.body);
            sb_free(&resp.body);
            if (!cJSON_IsObject(created) ||
                !json_get_u64(created, "id", &dst_rel_id)) {
                cJSON_Delete(created);
                fprintf(stderr,
                        "Failed to read ID of newly created release '%s'\n",
                        sr->tag_name);
                rc = 1;
                goto cleanup;
            }
            cJSON_Delete(created);
        } else {
            if (!dr->has_id) {
                fprintf(stderr,
                        "warning: skipping destination release '%s' (missing ID)\n",
                        sr->tag_name);
                continue;
            }
            dst_rel_id = dr->id;

            bool needs_patch = (strcmp(sr->name, dr->name) != 0 ||
                                strcmp(sr->body, dr->body) != 0 ||
                                sr->prerelease != dr->prerelease ||
                                sr->draft != dr->draft);
            if (needs_patch) {
                printf("Updating release %s metadata on GitHub...\n",
                       sr->tag_name);
                fflush(stdout);

                char *payload = build_release_payload(sr);
                if (!payload) {
                    rc = 1;
                    goto cleanup;
                }

                char id_buf[32];
                snprintf(id_buf, sizeof(id_buf), "%" PRIu64, dst_rel_id);
                StrBuf patch_url;
                sb_init(&patch_url);
                if (sb_append_cstr(&patch_url,
                                   "https://api.github.com/repos/") != 0 ||
                    sb_append_cstr(&patch_url, gh_user) != 0 ||
                    sb_append_cstr(&patch_url, "/") != 0 ||
                    sb_append_cstr(&patch_url, gh_repo) != 0 ||
                    sb_append_cstr(&patch_url, "/releases/") != 0 ||
                    sb_append_cstr(&patch_url, id_buf) != 0) {
                    sb_free(&patch_url);
                    cJSON_free(payload);
                    rc = 1;
                    goto cleanup;
                }

                HttpResponse resp = {0, {0}};
                int hrc = http_request("PATCH", patch_url.data, pat, payload,
                                       true, &resp);
                sb_free(&patch_url);
                cJSON_free(payload);
                if (hrc != 0) {
                    rc = hrc;
                    goto cleanup;
                }
                if (resp.status != 200) {
                    fprintf(stderr,
                            "Failed to update release '%s' (HTTP %ld)\n",
                            sr->tag_name, resp.status);
                    log_http_body(&resp);
                    sb_free(&resp.body);
                    rc = is_transient_http_status(resp.status) ? EXIT_TEMPFAIL
                                                               : 1;
                    goto cleanup;
                }
                sb_free(&resp.body);
            } else {
                printf("Release %s metadata up to date.\n", sr->tag_name);
            }
        }

        for (size_t j = 0; j < sr->asset_count; j++) {
            const ReleaseAsset *sa = &sr->assets[j];
            const ReleaseAsset *da =
                dr ? find_matching_dst_asset(dr, sa->name) : NULL;
            fflush(stdout);
            int arc = sync_release_asset(esc_curl, pat, gh_user, gh_repo,
                                         sr->tag_name, dst_rel_id, sa, da);
            if (arc != 0) {
                rc = arc;
                goto cleanup;
            }
        }
    }

    printf("Releases synced (%zu checked)!\n", src_rels.count);
    rc = 0;

cleanup:
    release_list_free(&dst_rels);
    release_list_free(&src_rels);
    if (esc_curl)
        curl_easy_cleanup(esc_curl);
    if (curl_inited)
        curl_global_cleanup();
    free_parsed_url(&parsed);
    free(stdin_user);
    free(stdin_repo);
    return rc;
}

static int cmd_mirror(void) {
    glob_t g;
    memset(&g, 0, sizeof(g));

    int grc = glob("mirrors/*.sh", 0, NULL, &g);
    if (grc == GLOB_NOMATCH || g.gl_pathc == 0) {
        globfree(&g);
        printf("No mirror scripts found in mirrors/\n");
        return 0;
    }
    if (grc != 0) {
        globfree(&g);
        fprintf(stderr, "Failed to scan mirrors/*.sh\n");
        return 1;
    }

    int failed = 0;
    for (size_t i = 0; i < g.gl_pathc; i++) {
        char *script = g.gl_pathv[i];
        printf("==> Running %s\n", script);
        fflush(stdout);

        char *bash_argv[] = {(char *)"bash", script, NULL};
        int rc = run_cmd_env(bash_argv, environ);
        if (rc == 0) {
            printf("==> Finished %s\n", script);
        } else {
            printf("::error::Failed %s\n", script);
            failed = 1;
        }
        fflush(stdout);
    }

    globfree(&g);
    return failed;
}

/* ------------------------------------------------------------------------- */
/* Entry point                                                               */
/* ------------------------------------------------------------------------- */

int main(int argc, char **argv) {
    if (argc < 1 || !argv[0]) {
        usage();
        return 1;
    }

    const char *cmd = prog_basename(argv[0]);

    if (strcmp(cmd, "mirror") == 0) {
        return cmd_mirror();
    }

    if (strcmp(cmd, "github") == 0) {
        if (argc < 2) {
            usage();
            return 1;
        }
        if (strcmp(argv[1], "repo") == 0) {
            return cmd_github_repo(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "create") == 0) {
            return cmd_github_create(argc - 2, argv + 2);
        }
        usage();
        return 1;
    }

    if (strcmp(cmd, "push") == 0) {
        if (argc < 2) {
            usage();
            return 1;
        }
        if (strcmp(argv[1], "repo") == 0) {
            return cmd_push_repo(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "metadata") == 0) {
            return cmd_push_metadata(argc - 2, argv + 2);
        }
        if (strcmp(argv[1], "releases") == 0) {
            return cmd_push_releases(argc - 2, argv + 2);
        }
        usage();
        return 1;
    }

    usage();
    return 1;
}
