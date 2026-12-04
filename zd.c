/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 zakomi (zakomi TECH)
 *
 * zakomi-dlp (command: zd) - a terminal front-end for yt-dlp, organised for Jellyfin.
 * Runs on Linux, Android (Termux) and Windows (WSL).
 *
 * Credits: all downloading, extraction and post-processing is done by yt-dlp
 * (https://github.com/yt-dlp/yt-dlp, The Unlicense) and FFmpeg (https://ffmpeg.org).
 * zd only asks the questions, builds the yt-dlp command line, names the files for Jellyfin
 * and runs a small background queue. It contains no code from yt-dlp. See README "Credits".
 *
 *   zd                       interactive menu: paste one or more links, answer questions
 *   zd <url> [options]       same questions for this link (options skip them)
 *   zd <name> update         queue only NEW videos of a saved playlist/channel
 *   zd update                queue an update of every saved playlist/channel
 *   zd list                  show saved playlists/channels
 *   zd status | log          background downloads: queue / follow the worker log
 *   zd retry | cancel <n>    re-queue failed jobs / remove queued job n (f<n>: failed job)
 *   zd worker                run the queue (normally started by systemd: zd-worker.service)
 *   zd config                show the media root and the folders
 *   zd init                  create the folders under the media root
 *   zd md <folder>           (re)build transcript .md files in a folder
 *
 * Downloads never run in the terminal: confirmed items become job files in
 * MEDIA_ROOT/.zd/queue/ and the user service zd-worker runs them one by one.
 *
 * Options: -v mp4 | -a mp3 | -t text only     -q 1080|720|480 (mp4 quality)
 *          -e educational | -E entertainment  -r raw (media file only)   (-f = -e)
 *          -x en,ar,thumb,nfo,desc,md          choose the extra files yourself
 *          -c movies|shows|youtube|tiktok|videos|music|text
 *          -n "name"                           -y  accept every default (no questions)
 *
 * Build: cc -O2 -Wall -Wextra -std=c11 -o zd zd.c
 */

/* =====================================================================
 *  SETTINGS  (CHANGE HERE)
 *
 *  ZD_MEDIA_ROOT is the disk/folder where everything is downloaded.
 *  Each category is a sub-folder of it; point one Jellyfin library at each.
 *
 *  You can also change them WITHOUT recompiling, in this order of priority:
 *    1. env var        ZD_MEDIA_ROOT=/mnt/disk/Media
 *    2. ~/.config/zd/zd.conf
 *    3. /etc/zd.conf
 *  with lines like:   MEDIA_ROOT=/srv/media   DIR_MOVIES=Movies   DIR_SHOWS=Shows ...
 * ===================================================================== */
#define ZD_MEDIA_ROOT ""        /* "" = $HOME/Media */

#define ZD_DIR_MOVIES  "Movies"   /* Jellyfin library type: Movies               */
#define ZD_DIR_SHOWS   "Shows"    /* Jellyfin library type: Shows                */
#define ZD_DIR_YOUTUBE "YouTube"  /* Jellyfin library type: Movies (NFO inside)  */
#define ZD_DIR_TIKTOK  "TikTok"   /* Jellyfin library type: Movies (NFO inside)  */
#define ZD_DIR_VIDEOS  "Videos"   /* other sites (Instagram, X, Facebook...)     */
#define ZD_DIR_MUSIC   "Music"    /* Jellyfin library type: Music                */
#define ZD_DIR_TEXT    "Text"     /* transcripts only - not a Jellyfin library   */
/* ===================================================================== */

#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ZD_VERSION "2.9"
#define QUEUE_DIR  "queue"          /* MEDIA_ROOT/.zd/queue/<time>-<pid>-<n>.job */
#define WORKER_UNIT "zd-worker.service"
#define FOLLOW_FIRST_DAYS 7         /* "from now on": first run takes the last 7 days  */
#define FOLLOW_OVERLAP_DAYS 2       /* later runs re-check 2 days (archive skips dups) */
#define MAX_LINKS 20
#define MAX_HEIGHT 1080             /* video limit: 1080p ... */
#define MAX_FPS 60                  /* ... at most 60 fps */
#define MAX_TRIES 3                 /* a failing job is retried later this many times, then failed/ */
#define BOT_PAUSE_MIN 30            /* after a YouTube bot check, wait before the next job */
#define STATE_DIR  ".zd"            /* inside MEDIA_ROOT; Jellyfin ignores dot-folders */
#define WORKER_NICE 19              /* worker + yt-dlp + ffmpeg: lowest CPU priority (Jellyfin first) */

typedef enum { K_MP4 = 1, K_MP3, K_TEXT } kind_t;

/* extra files written next to the media file (2.9: chosen per download, saved in the job / library) */
enum { X_SUB_EN = 1, X_SUB_AR = 2, X_THUMB = 4, X_NFO = 8, X_DESC = 16, X_MD = 32, X_ALL = 63 };
#define X_ENT (X_SUB_EN | X_SUB_AR | X_THUMB | X_NFO)   /* entertainment (suggested) */
#define X_EDU (X_ENT | X_MD)                            /* educational (suggested)   */
static const struct { int bit; const char *key, *label; } XTRA[] = {
    {X_SUB_EN, "en",    "English subtitles (.en.srt)"},
    {X_SUB_AR, "ar",    "Arabic subtitles (.ar.srt)"},
    {X_THUMB,  "thumb", "Thumbnail / poster image (.jpg)"},
    {X_NFO,    "nfo",   "Jellyfin info file (.nfo: title, date, description)"},
    {X_DESC,   "desc",  "Description as its own file (.description)"},
    {X_MD,     "md",    "Transcript (.md, made from the subtitles)"},
};
#define NXTRA ((int)(sizeof XTRA / sizeof *XTRA))
typedef enum { CAT_MOVIES, CAT_SHOWS, CAT_YOUTUBE, CAT_TIKTOK, CAT_VIDEOS, CAT_MUSIC, CAT_TEXT, CAT_CUSTOM, CAT_COUNT } cat_t;

static const char *CAT_KEY[CAT_COUNT]   = {"movies", "shows", "youtube", "tiktok", "videos", "music", "text", "custom"};
static const char *CAT_CONF[CAT_COUNT]  = {"DIR_MOVIES", "DIR_SHOWS", "DIR_YOUTUBE", "DIR_TIKTOK", "DIR_VIDEOS", "DIR_MUSIC", "DIR_TEXT", ""};
static const char *CAT_LABEL[CAT_COUNT] = {"Movies", "Shows (series / courses)", "YouTube", "TikTok",
                                           "Videos (Instagram, X, Facebook...)", "Music", "Text only", "Custom path"};
static const char *CAT_JF[CAT_COUNT]    = {"Movies", "Shows", "Movies", "Movies", "Movies", "Music", "-", "-"};

static struct {
    char root[PATH_MAX];
    char dir[CAT_COUNT][128];
    char conf_used[PATH_MAX];
} S = {ZD_MEDIA_ROOT, {ZD_DIR_MOVIES, ZD_DIR_SHOWS, ZD_DIR_YOUTUBE, ZD_DIR_TIKTOK, ZD_DIR_VIDEOS, ZD_DIR_MUSIC, ZD_DIR_TEXT, ""}, ""};

typedef struct {
    char url[4096];
    kind_t kind;
    int quality;            /* 0 = best */
    int raw;                /* 1 = media only */
    cat_t cat;
    int playlist;
    char name[256];         /* folder / series / movie / album name */
    char year[8];           /* movies */
    int season, episode;    /* shows */
    char custom[PATH_MAX];  /* custom path */
    char lib[256];          /* library name (collections only) */
    int edu;                /* 1 = educational (+ transcript .md), 0 = entertainment */
    int follow;             /* channel: only new videos "from now on" */
    char since[16];         /* follow: YYYYMMDD, download videos uploaded on/after it */
    int inc_shorts, inc_live; /* follow: also the /shorts and /streams tabs */
    int tries;              /* queue job: failed attempts */
    int extras;             /* X_* bits; -1 = not set (old files: from edu/raw) */
    long long size;         /* queue job: estimated bytes (0 = unknown) - the worker takes the smallest first */
} job_t;

static void job_init(job_t *j) {
    memset(j, 0, sizeof *j);
    j->season = 1;
    j->edu = 1;             /* default (and old .conf files): educational */
    j->extras = -1;
}

/* the extra files of a job: the saved choice, or (old files / CLI flags) from edu/raw */
static int job_extras(const job_t *j) {
    if (j->kind == K_TEXT) return X_SUB_EN | X_SUB_AR | X_MD;
    if (j->extras >= 0) return j->extras & X_ALL;
    return j->raw ? 0 : j->edu ? X_EDU : X_ENT;
}

/* "en,ar,thumb" <-> bits */
static int extras_parse(const char *s) {
    int x = 0;
    char buf[128];
    snprintf(buf, sizeof buf, "%s", s);
    for (char *t = strtok(buf, ", "); t; t = strtok(NULL, ", "))
        for (int i = 0; i < NXTRA; i++) if (!strcasecmp(t, XTRA[i].key)) x |= XTRA[i].bit;
    return x;
}
static void extras_str(int x, char *out, size_t sz) {
    out[0] = 0;
    for (int i = 0; i < NXTRA; i++)
        if (x & XTRA[i].bit) { size_t l = strlen(out); snprintf(out + l, sz - l, "%s%s", l ? "," : "", XTRA[i].key); }
}

/* set extras and keep the old content=/mode= keys meaningful for older zd versions */
static void set_extras(job_t *j, int x) {
    if ((x & X_MD) && !(x & (X_SUB_EN | X_SUB_AR))) x |= X_SUB_EN | X_SUB_AR;   /* .md is made from subtitles */
    j->extras = x;
    j->edu = (x & X_MD) != 0;
    j->raw = x == 0;
}

/* ---------- output ---------- */
static int color = 0, assume_yes = 0;
#define C(code) (color ? "\033[" code "m" : "")
#define say(...)  (printf("%s==>%s ", C("1;36"), C("0")), printf(__VA_ARGS__), putchar('\n'))
#define good(...) (printf("%s[OK]%s ", C("1;32"), C("0")), printf(__VA_ARGS__), putchar('\n'))
#define warn(...) (fprintf(stderr, "%s[!]%s ", C("1;33"), C("0")), fprintf(stderr, __VA_ARGS__), fputc('\n', stderr))
#define fail(...) (fprintf(stderr, "%s[X]%s ", C("1;31"), C("0")), fprintf(stderr, __VA_ARGS__), fputc('\n', stderr))
#define die(...)  (fail(__VA_ARGS__), exit(1))

static void banner(void) {
    if (color) printf("\033[H\033[2J");
    printf("%s"
           "  ███████╗ █████╗ ██╗  ██╗ ██████╗ ███╗   ███╗██╗\n"
           "  ╚══███╔╝██╔══██╗██║ ██╔╝██╔═══██╗████╗ ████║██║\n"
           "    ███╔╝ ███████║█████╔╝ ██║   ██║██╔████╔██║██║\n"
           "   ███╔╝  ██╔══██║██╔═██╗ ██║   ██║██║╚██╔╝██║██║\n"
           "  ███████╗██║  ██║██║  ██╗╚██████╔╝██║ ╚═╝ ██║██║\n"
           "  ╚══════╝╚═╝  ╚═╝╚═╝  ╚═╝ ╚═════╝ ╚═╝     ╚═╝╚═╝%s\n"
           "  %szakomi-dlp%s (zd) v%s - zakomi TECH   %smedia: %s%s\n\n",
           C("1;36"), C("0"), C("1;35"), C("0"), ZD_VERSION, C("2"), S.root, C("0"));
}
static void hr(void) { printf("%s----------------------------------------------%s\n", C("2"), C("0")); }

/* ---------- small utilities ---------- */
static int exists(const char *p) { struct stat st; return stat(p, &st) == 0; }
static int is_dir(const char *p) { struct stat st; return stat(p, &st) == 0 && S_ISDIR(st.st_mode); }
static int ends_with(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && strcmp(s + a - b, suf) == 0;
}
static int ci_contains(const char *hay, const char *needle) {
    size_t n = strlen(needle);
    for (; *hay; hay++) if (strncasecmp(hay, needle, n) == 0) return 1;
    return n == 0;
}
static void cpy(char *d, size_t sz, const char *s) { /* truncating strcpy that never splits UTF-8 */
    size_t n = s ? strlen(s) : 0;
    if (n >= sz) { n = sz - 1; while (n && ((unsigned char)s[n] & 0xC0) == 0x80) n--; }
    if (n) memmove(d, s, n);
    d[n] = 0;
}
static void pjoin(char *out, size_t sz, const char *a, const char *b) {
    if ((size_t)snprintf(out, sz, "%s/%s", a, b) >= sz) die("path too long: %s", a);
}
static void trim(char *s) {
    char *p = s;
    while (isspace((unsigned char)*p)) p++;
    memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1])) s[--n] = 0;
}

static int mkdir_p(const char *path) {
    char tmp[PATH_MAX];
    if (strlen(path) >= sizeof tmp) return -1;
    strcpy(tmp, path);
    for (char *p = tmp + 1; *p; p++)
        if (*p == '/') { *p = 0; if (mkdir(tmp, 0755) && errno != EEXIST) return -1; *p = '/'; }
    return (mkdir(tmp, 0755) && errno != EEXIST) ? -1 : 0;
}

static int in_path(const char *prog) {
    const char *path = getenv("PATH");
    char buf[PATH_MAX];
    while (path && *path) {
        const char *end = strchr(path, ':');
        size_t len = end ? (size_t)(end - path) : strlen(path);
        if (len && len + strlen(prog) + 2 < sizeof buf) {
            memcpy(buf, path, len); buf[len] = '/'; strcpy(buf + len + 1, prog);
            if (access(buf, X_OK) == 0) return 1;
        }
        path = end ? end + 1 : NULL;
    }
    return 0;
}

/* Safe file/folder name (keeps Arabic/UTF-8). */
static void sanitize(char *s) {
    for (unsigned char *p = (unsigned char *)s; *p; p++)
        if (*p < 0x20 || strchr("/\\:*?\"<>|", *p)) *p = '_';
    trim(s);
    while (*s == '.') memmove(s, s + 1, strlen(s));
    size_t n = strlen(s);
    if (n > 150) { n = 150; while (n && ((unsigned char)s[n] & 0xC0) == 0x80) n--; s[n] = 0; }
    while (n && (s[n - 1] == ' ' || s[n - 1] == '.')) s[--n] = 0;
}

/* Literal text inside a yt-dlp template: % -> %% */
static void tesc(char *out, size_t sz, const char *in) {
    size_t o = 0;
    for (; *in && o + 2 < sz; in++) { if (*in == '%') out[o++] = '%'; out[o++] = *in; }
    out[o] = 0;
}
/* XML escape (+ optional % escape for templates) */
static void xesc(char *out, size_t sz, const char *in, int for_tmpl) {
    size_t o = 0;
    for (; *in && o + 8 < sz; in++) {
        const char *r = NULL;
        switch (*in) {
        case '&': r = "&amp;"; break; case '<': r = "&lt;"; break; case '>': r = "&gt;"; break;
        case '"': r = "&quot;"; break; case '%': r = for_tmpl ? "%%" : "%"; break;
        }
        if (r) { strcpy(out + o, r); o += strlen(r); } else out[o++] = *in;
    }
    out[o] = 0;
}

/* ---------- settings ---------- */
static void load_conf_file(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[PATH_MAX + 64];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq) continue;
        *eq = 0;
        char *k = line, *v = eq + 1;
        trim(k); trim(v);
        if (strlen(v) >= 2 && (*v == '"' || *v == '\'') && v[strlen(v) - 1] == *v) { v[strlen(v) - 1] = 0; v++; }
        if (!strcmp(k, "MEDIA_ROOT") && *v) cpy(S.root, sizeof S.root, v);
        for (int c = 0; c < CAT_CUSTOM; c++)
            if (!strcmp(k, CAT_CONF[c]) && *v) cpy(S.dir[c], sizeof S.dir[c], v);
    }
    fclose(f);
    cpy(S.conf_used, sizeof S.conf_used, path);
}

static void load_settings(void) {
    load_conf_file("/etc/zd.conf");
    const char *home = getenv("HOME");
    if (home) {
        char p[PATH_MAX];
        snprintf(p, sizeof p, "%s/.config/zd/zd.conf", home);
        load_conf_file(p);
    }
    if (!S.root[0]) {   /* no setting anywhere: ~/Media */
        const char *h = getenv("HOME");
        snprintf(S.root, sizeof S.root, "%s/Media", h && *h ? h : ".");
    }
    const char *env = getenv("ZD_MEDIA_ROOT");
    if (env && *env) { cpy(S.root, sizeof S.root, env); cpy(S.conf_used, sizeof S.conf_used, "environment variable ZD_MEDIA_ROOT"); }
    size_t n = strlen(S.root);
    while (n > 1 && S.root[n - 1] == '/') S.root[--n] = 0;
}

static void state_path(char *out, size_t sz, const char *lib, const char *ext) {
    char d[PATH_MAX];
    pjoin(d, sizeof d, S.root, STATE_DIR);
    if (lib) { if ((size_t)snprintf(out, sz, "%s/%s%s", d, lib, ext) >= sz) die("path too long"); }
    else cpy(out, sz, d);
}

static void cat_dir(const job_t *j, char *out, size_t sz) {
    if (j->cat == CAT_CUSTOM) {
        if (j->custom[0] == '/') cpy(out, sz, j->custom);
        else pjoin(out, sz, S.root, j->custom);
    } else pjoin(out, sz, S.root, S.dir[j->cat]);
}

/* $TMPDIR (Termux, macOS) or /tmp */
static void tmp_path(char *out, size_t sz, const char *name) {
    const char *t = getenv("TMPDIR");
    if ((size_t)snprintf(out, sz, "%s/%s", t && *t ? t : "/tmp", name) >= sz) die("TMPDIR path too long");
}

/* ---------- processes (no shell, so links with & ; etc are safe) ---------- */
static int watch_stderr = 0;        /* worker: copy the child's stderr and look for the bot check */
static int bot_blocked = 0;
static int run(char *const argv[]) {
    fflush(stdout);
    int pfd[2] = {-1, -1};
    if (watch_stderr && pipe(pfd)) pfd[0] = pfd[1] = -1;
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return -1; }
    if (pid == 0) {
        signal(SIGINT, SIG_DFL);
        if (pfd[1] >= 0) { dup2(pfd[1], 2); close(pfd[0]); close(pfd[1]); }
        execvp(argv[0], argv);
        fprintf(stderr, "zd: cannot run %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    void (*old)(int) = signal(SIGINT, SIG_IGN); /* finish post-processing after Ctrl-C */
    if (pfd[0] >= 0) {
        close(pfd[1]);
        char buf[8192];
        for (;;) {
            ssize_t r = read(pfd[0], buf, sizeof buf - 1);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) break;
            for (ssize_t o = 0; o < r;) { ssize_t w = write(2, buf + o, (size_t)(r - o)); if (w <= 0) break; o += w; }
            buf[r] = 0;
            if (strstr(buf, "Sign in to confirm")) bot_blocked = 1;
        }
        close(pfd[0]);
    }
    int st;
    while (waitpid(pid, &st, 0) < 0) if (errno != EINTR) { signal(SIGINT, old); return -1; }
    signal(SIGINT, old);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

/* stdout first line -> out, stderr last line -> err */
static int run_capture(char *const argv[], char *out, size_t sz, char *err, size_t esz) {
    int fd[2];
    char etmp[PATH_MAX];
    tmp_path(etmp, sizeof etmp, "zd-err-XXXXXX");
    int efd = mkstemp(etmp);
    if (pipe(fd)) return -1;
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        dup2(fd[1], 1);
        if (efd >= 0) dup2(efd, 2);
        close(fd[0]); close(fd[1]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(fd[1]);
    size_t len = 0;
    ssize_t r;
    char junk[4096];
    while ((r = read(fd[0], len < sz - 1 ? out + len : junk, len < sz - 1 ? sz - 1 - len : sizeof junk)) > 0)
        if (len < sz - 1) len += (size_t)r;
    close(fd[0]);
    out[len] = 0;
    out[strcspn(out, "\n")] = 0;
    int st;
    waitpid(pid, &st, 0);
    if (err) {
        err[0] = 0;
        FILE *f = efd >= 0 ? fopen(etmp, "r") : NULL;
        char line[1024];
        while (f && fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = 0;
            if (*line) cpy(err, esz, line);
        }
        if (f) fclose(f);
    }
    if (efd >= 0) { close(efd); unlink(etmp); }
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* ---------- questions ---------- */
/* Remove terminal junk from pasted text (arrow keys, bracketed-paste markers). */
static void clean_input(char *s) {
    char *w = s;
    for (char *r = s; *r;) {
        if (*r == 0x1b) {
            r++;
            if (*r == '[') { r++; while (*r && !(*r >= 0x40 && *r <= 0x7e)) r++; if (*r) r++; }
            else if (*r) r++;
            continue;
        }
        if (r[0] == '^' && r[1] == '[') {
            r += 2;
            if (*r == '[') { r++; while (*r && !(*r >= 0x40 && *r <= 0x7e)) r++; if (*r) r++; }
            continue;
        }
        *w++ = *r++;
    }
    *w = 0;
    trim(s);
}

static void read_line(const char *prompt, char *out, size_t sz) {
    printf("%s", prompt);
    fflush(stdout);
    if (!fgets(out, (int)sz, stdin)) { putchar('\n'); exit(0); }
    out[strcspn(out, "\r\n")] = 0;
    clean_input(out);
}

static int ask(const char *title, const char **opts, int n, int def) {
    if (assume_yes) return def;
    printf("\n%s%s%s\n", C("1"), title, C("0"));
    for (int i = 0; i < n; i++)
        printf("  %s%d%s) %s%s%s\n", C("1;36"), i + 1, C("0"), opts[i], i + 1 == def ? C("2") : "", i + 1 == def ? " (default)" : "");
    if (color) printf("%s", C("0"));
    char buf[64];
    for (;;) {
        read_line(color ? "\033[1;35m> \033[0m" : "> ", buf, sizeof buf);
        if (!*buf) return def;
        if (n == 2 && !strcmp(opts[0], "Yes") && (*buf == 'y' || *buf == 'Y' || *buf == 'n' || *buf == 'N'))
            return (*buf == 'y' || *buf == 'Y') ? 1 : 2;
        int v = atoi(buf);
        if (v >= 1 && v <= n) return v;
        printf("Type a number from 1 to %d (Enter = default)\n", n);
    }
}

static int yesno(const char *q, int def_yes) {
    const char *o[] = {"Yes", "No"};
    return ask(q, o, 2, def_yes ? 1 : 2) == 1;
}

static void ask_text(const char *q, const char *def, char *out, size_t sz) {
    if (assume_yes) { cpy(out, sz, def); return; }
    char prompt[1024], buf[1024];
    if (def && *def) snprintf(prompt, sizeof prompt, "\n%s%s%s\n  %s[Enter = %s]%s\n> ", C("1"), q, C("0"), C("2"), def, C("0"));
    else snprintf(prompt, sizeof prompt, "\n%s%s%s\n> ", C("1"), q, C("0"));
    read_line(prompt, buf, sizeof buf);
    cpy(out, sz, *buf ? buf : def);
}

/* ---------- job files: library state (.zd/<lib>.conf) and queue jobs (.zd/queue/NAME.job) ---------- */
/* key=value lines; unknown keys are ignored, missing keys keep the defaults of job_read_file() */
static void job_fields(FILE *f, const job_t *j) {
    fprintf(f, "url=%s\nkind=%s\nquality=%d\nmode=%s\ncontent=%s\ncategory=%s\nname=%s\nyear=%s\nseason=%d\ncustom=%s\n",
            j->url, j->kind == K_MP3 ? "mp3" : j->kind == K_TEXT ? "text" : "mp4", j->quality,
            j->raw ? "raw" : "full", j->edu ? "educational" : "entertainment", CAT_KEY[j->cat], j->name, j->year,
            j->season, j->custom);
    if (j->extras >= 0) { char x[96]; extras_str(j->extras & X_ALL, x, sizeof x); fprintf(f, "extras=%s\n", *x ? x : "none"); }
    if (j->follow) fprintf(f, "follow=1\nsince=%s\nshorts=%d\nlive=%d\n", j->since, j->inc_shorts, j->inc_live);
}

static int lib_write(const job_t *j) {
    char d[PATH_MAX], p[PATH_MAX];
    state_path(d, sizeof d, NULL, NULL);
    if (mkdir_p(d)) return -1;
    state_path(p, sizeof p, j->lib, ".conf");
    FILE *f = fopen(p, "w");
    if (!f) return -1;
    fprintf(f, "# zd library - update with: zd \"%s\" update\n", j->lib);
    job_fields(f, j);
    return fclose(f) ? -1 : 0;
}

static cat_t cat_from_key(const char *k) {
    for (int c = 0; c < CAT_COUNT; c++) if (!strcasecmp(k, CAT_KEY[c])) return (cat_t)c;
    return CAT_COUNT;
}

static int job_read_file(const char *p, job_t *j) {
    char line[4400];
    FILE *f = fopen(p, "r");
    if (!f) return -1;
    job_init(j);
    j->kind = K_MP4; j->cat = CAT_YOUTUBE; j->playlist = 1;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq) continue;
        *eq = 0;
        const char *k = line, *v = eq + 1;
        if (!strcmp(k, "url")) cpy(j->url, sizeof j->url, v);
        else if (!strcmp(k, "kind")) j->kind = !strcmp(v, "mp3") ? K_MP3 : !strcmp(v, "text") ? K_TEXT : K_MP4;
        else if (!strcmp(k, "quality")) j->quality = atoi(v);
        else if (!strcmp(k, "mode")) j->raw = !strcmp(v, "raw");
        else if (!strcmp(k, "category")) { cat_t c = cat_from_key(v); if (c != CAT_COUNT) j->cat = c; }
        else if (!strcmp(k, "name")) cpy(j->name, sizeof j->name, v);
        else if (!strcmp(k, "year")) cpy(j->year, sizeof j->year, v);
        else if (!strcmp(k, "season")) j->season = atoi(v) > 0 ? atoi(v) : 1;
        else if (!strcmp(k, "custom")) cpy(j->custom, sizeof j->custom, v);
        else if (!strcmp(k, "content")) j->edu = strcmp(v, "entertainment") != 0;
        else if (!strcmp(k, "follow")) j->follow = atoi(v) == 1;
        else if (!strcmp(k, "since")) cpy(j->since, sizeof j->since, v);
        else if (!strcmp(k, "shorts")) j->inc_shorts = atoi(v) == 1;
        else if (!strcmp(k, "live")) j->inc_live = atoi(v) == 1;
        else if (!strcmp(k, "extras")) j->extras = extras_parse(v);   /* "none" -> 0 */
        /* queue job files only */
        else if (!strcmp(k, "playlist")) j->playlist = atoi(v) == 1;
        else if (!strcmp(k, "episode")) j->episode = atoi(v);
        else if (!strcmp(k, "lib")) cpy(j->lib, sizeof j->lib, v);
        else if (!strcmp(k, "tries")) j->tries = atoi(v);
        else if (!strcmp(k, "size")) j->size = atoll(v) > 0 ? atoll(v) : 0;
    }
    fclose(f);
    if (j->follow && strlen(j->since) != 8) j->follow = 0;   /* broken date: behave like a normal channel */
    return j->url[0] ? 0 : -1;
}

static int lib_read(const char *lib, job_t *j) {
    char p[PATH_MAX];
    state_path(p, sizeof p, lib, ".conf");
    if (job_read_file(p, j)) return -1;
    cpy(j->lib, sizeof j->lib, lib);
    j->playlist = 1;
    return 0;
}

/* YYYYMMDD of today minus days (local time) */
static void date_minus(char *out, size_t sz, int days) {
    time_t t = time(NULL) - (time_t)days * 86400;
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(out, sz, "%Y%m%d", &tm);
}

static long count_lines(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    long n = 0;
    int c;
    while ((c = fgetc(f)) != EOF) if (c == '\n') n++;
    fclose(f);
    return n;
}

/* ---------- transcript: subtitles -> Markdown with timestamps ---------- */
static void strip_markup(char *s) {
    static const struct { const char *e; char c; } ents[] = {
        {"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&#39;", '\''}, {"&apos;", '\''}, {"&nbsp;", ' '}};
    char *w = s;
    for (char *r = s; *r;) {
        if (*r == '<') { char *e = strchr(r, '>'); if (e) { r = e + 1; continue; } }
        if (*r == '{' && r[1] == '\\') { char *e = strchr(r, '}'); if (e) { r = e + 1; continue; } }
        if (*r == '&') {
            int hit = 0;
            for (size_t i = 0; i < sizeof ents / sizeof *ents && !hit; i++) {
                size_t l = strlen(ents[i].e);
                if (!strncmp(r, ents[i].e, l)) { *w++ = ents[i].c; r += l; hit = 1; }
            }
            if (hit) continue;
        }
        *w++ = *r++;
    }
    *w = 0;
    w = s;
    int sp = 1;
    for (char *r = s; *r; r++) {
        if (isspace((unsigned char)*r)) { if (!sp) *w++ = ' '; sp = 1; }
        else { *w++ = *r; sp = 0; }
    }
    if (w > s && w[-1] == ' ') w--;
    *w = 0;
}

static int is_header_noise(const char *s) {
    if (!strncmp(s, "WEBVTT", 6) || !strncmp(s, "Kind:", 5) || !strncmp(s, "Language:", 9) ||
        !strncmp(s, "NOTE", 4) || !strncmp(s, "STYLE", 5) || !strncmp(s, "REGION", 6)) return 1;
    const char *p = s;
    while (isdigit((unsigned char)*p)) p++;
    return *p == 0; /* SRT cue number */
}

static double parse_ts(const char *s) { /* "01:02:03,500" or "02:03.500" */
    double part[3] = {0, 0, 0};
    int n = 0;
    while (n < 3) {
        char *end;
        part[n++] = strtod(s, &end);
        if (end == s) break;
        s = end;
        if (*s == ',') { part[n - 1] += strtod(s + 1, &end) / 1000.0; s = end; }
        if (*s != ':') break;
        s++;
    }
    if (n == 3) return part[0] * 3600 + part[1] * 60 + part[2];
    if (n == 2) return part[0] * 60 + part[1];
    return part[0];
}

static void fmt_ts(char *out, size_t sz, double t) {
    int s = (int)t, h = s / 3600, m = s % 3600 / 60;
    s %= 60;
    if (h) snprintf(out, sz, "%02d:%02d:%02d", h, m, s);
    else snprintf(out, sz, "%02d:%02d", m, s);
}

static int sub_to_md(const char *sub, const char *md, const char *base, const char *lang) {
    FILE *in = fopen(sub, "r");
    if (!in) return -1;
    FILE *out = fopen(md, "w");
    if (!out) { fclose(in); return -1; }

    char title[NAME_MAX + 1], id[64] = "";
    cpy(title, sizeof title, base);
    char *br = strrchr(title, '[');
    if (br && br > title && br[-1] == ' ' && ends_with(title, "]")) {
        size_t il = strlen(br + 1) - 1;
        if (il < sizeof id) { memcpy(id, br + 1, il); id[il] = 0; br[-1] = 0; }
    }
    fprintf(out, "# %s\n\n", title);
    if (strlen(id) == 11) fprintf(out, "- **Link:** https://www.youtube.com/watch?v=%s\n", id);
    fprintf(out, "- **Transcript:** %s%s\n\n---\n\n", lang, ends_with(lang, "-orig") ? " (auto, original language)" : "");

    enum { RECENT = 6 };
    char recent[RECENT][1024] = {{0}}, last[1024] = "", line[4096];
    int ri = 0, bucket = -1;
    double start = 0;
    size_t para = 0;
    long words = 0;
    while (fgets(line, sizeof line, in)) {
        line[strcspn(line, "\r\n")] = 0;
        if (strstr(line, "-->")) { char *p = line; while (isspace((unsigned char)*p)) p++; start = parse_ts(p); continue; }
        if (!*line || is_header_noise(line)) continue;
        strip_markup(line);
        if (!*line) continue;
        int dup = 0; /* auto-captions repeat lines from the previous cue */
        for (int i = 0; i < RECENT && !dup; i++) dup = !strcmp(recent[i], line);
        if (dup) continue;
        snprintf(recent[ri], sizeof recent[ri], "%.1023s", line);
        ri = (ri + 1) % RECENT;
        char *text = line;
        size_t ll = strlen(last);
        if (ll && !strncmp(text, last, ll)) { text += ll; while (*text == ' ') text++; }
        snprintf(last, sizeof last, "%.1023s", line);
        if (!*text) continue;

        int b = (int)(start / 60);
        if (b != bucket || para > 1200) {
            char ts[16];
            fmt_ts(ts, sizeof ts, start);
            fprintf(out, "%s**[%s]** ", para ? "\n\n" : "", ts);
            bucket = b;
            para = 0;
        } else fputc(' ', out);
        fputs(text, out);
        para += strlen(text) + 1;
        words++;
        for (char *p = text; *p; p++) if (*p == ' ') words++;
    }
    fputc('\n', out);
    fclose(in);
    fclose(out);
    if (words == 0) { unlink(md); return 1; }
    return 0;
}

typedef struct { char base[NAME_MAX + 1]; char file[NAME_MAX + 1]; char lang[64]; int score; } pick_t;

static int lang_score(const char *lang, int is_srt) {
    int s = 0;
    if (ends_with(lang, "-orig")) s = 30;   /* spoken language */
    else if (!strncmp(lang, "en", 2)) s = 20;
    else if (!strncmp(lang, "ar", 2)) s = 10;
    return s + is_srt;
}

/* Build "<base>.md" for subtitles in dir. only_base = NULL means every video in dir. */
static int make_transcripts(const char *dir, const char *only_base) {
    DIR *d = opendir(dir);
    if (!d) return 0;
    pick_t *picks = NULL;
    size_t np = 0, cap = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        const char *n = e->d_name;
        int srt = ends_with(n, ".srt");
        if (!srt && !ends_with(n, ".vtt")) continue;
        char stem[NAME_MAX + 1];
        cpy(stem, sizeof stem, n);
        stem[strlen(stem) - 4] = 0;
        char *dot = strrchr(stem, '.');
        if (!dot || strlen(dot + 1) >= 64 || strchr(dot + 1, ' ')) continue;
        *dot = 0;
        if (only_base && strcmp(stem, only_base)) continue;
        const char *lang = dot + 1;
        size_t i;
        for (i = 0; i < np; i++) if (!strcmp(picks[i].base, stem)) break;
        if (i == np) {
            if (np == cap) {
                cap = cap ? cap * 2 : 32;
                pick_t *t = realloc(picks, cap * sizeof *picks);
                if (!t) break;
                picks = t;
            }
            np++;
            picks[i].score = -1;
            cpy(picks[i].base, sizeof picks[i].base, stem);
        }
        int sc = lang_score(lang, srt);
        if (sc > picks[i].score) {
            picks[i].score = sc;
            cpy(picks[i].file, sizeof picks[i].file, n);
            cpy(picks[i].lang, sizeof picks[i].lang, lang);
        }
    }
    closedir(d);
    int made = 0;
    for (size_t i = 0; i < np; i++) {
        char md[PATH_MAX], sub[PATH_MAX], name[NAME_MAX + 4];
        snprintf(name, sizeof name, "%s.md", picks[i].base);
        pjoin(md, sizeof md, dir, name);
        if (exists(md)) continue;
        pjoin(sub, sizeof sub, dir, picks[i].file);
        if (sub_to_md(sub, md, picks[i].base, picks[i].lang) == 0) made++;
    }
    free(picks);
    return made;
}

/* ---------- building the yt-dlp command ---------- */

/* Output path template without extension. */
static void build_base(const job_t *j, char *out, size_t sz) {
    char dir[PATH_MAX], n[600], rel[1400];
    cat_dir(j, dir, sizeof dir);
    tesc(n, sizeof n, j->name);
    switch (j->cat) {
    case CAT_MOVIES:
        if (j->playlist) snprintf(rel, sizeof rel, "%%(title).120B/%%(title).120B");
        else if (j->year[0]) snprintf(rel, sizeof rel, "%s (%s)/%s (%s)", n, j->year, n, j->year);
        else snprintf(rel, sizeof rel, "%s/%s", n, n);
        break;
    case CAT_SHOWS:
        if (j->playlist)
            snprintf(rel, sizeof rel, "%s/Season %02d/%s S%02dE%%(playlist_index)03d - %%(title).120B", n, j->season, n, j->season);
        else
            snprintf(rel, sizeof rel, "%s/Season %02d/%s S%02dE%03d - %%(title).120B", n, j->season, n, j->season, j->episode);
        break;
    case CAT_MUSIC:
        snprintf(rel, sizeof rel, "%s/%%(title).150B", n);
        break;
    default: { /* YouTube, TikTok, Videos, Text, Custom */
        /* a playlist (course) gets its own folder, items numbered in playlist order */
        const char *ix = (j->playlist && strstr(j->url, "list=")) ? "%(playlist_index)03d - " : "";
        if (j->cat == CAT_CUSTOM && !j->playlist) snprintf(rel, sizeof rel, "%%(title).150B [%%(id)s]");
        else snprintf(rel, sizeof rel, "%s/%s%%(title).150B [%%(id)s]", n, ix);
        break;
    }
    }
    char edir[PATH_MAX + 64];
    tesc(edir, sizeof edir, dir);
    if ((size_t)snprintf(out, sz, "%s/%s", edir, rel) >= sz) die("path too long");
}

/* --- tiny JSON value decoder for the records yt-dlp prints with %(field)j --- */
static void put_utf8(char **w, char *end, unsigned cp) {
    char b[4]; int n;
    if (cp < 0x80) { b[0] = (char)cp; n = 1; }
    else if (cp < 0x800) { b[0] = (char)(0xC0 | cp >> 6); b[1] = (char)(0x80 | (cp & 0x3F)); n = 2; }
    else if (cp < 0x10000) { b[0] = (char)(0xE0 | cp >> 12); b[1] = (char)(0x80 | (cp >> 6 & 0x3F)); b[2] = (char)(0x80 | (cp & 0x3F)); n = 3; }
    else { b[0] = (char)(0xF0 | cp >> 18); b[1] = (char)(0x80 | (cp >> 12 & 0x3F)); b[2] = (char)(0x80 | (cp >> 6 & 0x3F)); b[3] = (char)(0x80 | (cp & 0x3F)); n = 4; }
    if (*w + n < end) { memcpy(*w, b, (size_t)n); *w += n; }
}
static void json_value(const char *in, char *out, size_t sz) {
    char *w = out, *end = out + sz - 1;
    if (*in != '"') { /* number / null */
        if (!strncmp(in, "null", 4)) { *out = 0; return; }
        while (*in && w < end) *w++ = *in++;
        *w = 0; return;
    }
    for (in++; *in && *in != '"'; in++) {
        if (*in != '\\') { if (w < end) *w++ = *in; continue; }
        in++;
        switch (*in) {
        case 'n': if (w < end) *w++ = '\n'; break;
        case 't': if (w < end) *w++ = ' '; break;
        case 'r': break;
        case 'u': {
            unsigned cp = (unsigned)strtoul((char[5]){in[1], in[2], in[3], in[4], 0}, NULL, 16);
            in += 4;
            if (cp >= 0xD800 && cp < 0xDC00 && in[1] == '\\' && in[2] == 'u') {
                unsigned lo = (unsigned)strtoul((char[5]){in[3], in[4], in[5], in[6], 0}, NULL, 16);
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                in += 6;
            }
            put_utf8(&w, end, cp);
            break;
        }
        case 0: in--; break;
        default: if (w < end) *w++ = *in; break; /* \" \\ \/ */
        }
    }
    *w = 0;
}

/* one record per finished file (tab separated, every field JSON-encoded) */
#define REC_FIELDS 7
static const char *REC_TMPL =
    "after_move:%(filepath)j\t%(title|)j\t%(description|)j\t%(uploader,channel|)j\t"
    "%(upload_date|)j\t%(playlist_index|)j\t%(id|)j";
enum { R_PATH, R_TITLE, R_DESC, R_UPLOADER, R_DATE, R_INDEX, R_ID };

static void write_nfo(const job_t *j, const char *nfo, char rec[REC_FIELDS][8192]) {
    FILE *f = fopen(nfo, "w");
    if (!f) return;
    static char t[16384], d[24576], u[2048], id[256];
    const char *title = (j->cat == CAT_MOVIES && !j->playlist) ? j->name : rec[R_TITLE];
    xesc(t, sizeof t, title, 0);
    xesc(d, sizeof d, rec[R_DESC], 0);
    xesc(u, sizeof u, rec[R_UPLOADER], 0);
    xesc(id, sizeof id, rec[R_ID], 0);
    char date[16] = "", year[8] = "";
    const char *dt = rec[R_DATE];
    if (strlen(dt) == 8) { snprintf(date, sizeof date, "%.4s-%.2s-%.2s", dt, dt + 4, dt + 6); snprintf(year, sizeof year, "%.4s", dt); }
    if (j->year[0]) cpy(year, sizeof year, j->year);
    fprintf(f, "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n");
    if (j->cat == CAT_SHOWS) {
        int ep = j->playlist ? atoi(rec[R_INDEX]) : j->episode;
        fprintf(f, "<episodedetails>\n  <title>%s</title>\n  <season>%d</season>\n  <episode>%d</episode>\n", t, j->season, ep > 0 ? ep : 1);
        if (*date) fprintf(f, "  <aired>%s</aired>\n", date);
    } else {
        fprintf(f, "<movie>\n  <title>%s</title>\n", t);
        if (*year) fprintf(f, "  <year>%s</year>\n", year);
        if (*date) fprintf(f, "  <premiered>%s</premiered>\n", date);
    }
    if (*d) fprintf(f, "  <plot>%s</plot>\n", d);
    if (*u) fprintf(f, "  <studio>%s</studio>\n", u);
    if (*id) fprintf(f, "  <uniqueid type=\"zd\" default=\"true\">%s</uniqueid>\n", id);
    fprintf(f, "%s\n", j->cat == CAT_SHOWS ? "</episodedetails>" : "</movie>");
    fclose(f);
}

static void write_tvshow_nfo(const job_t *j) {
    char dir[PATH_MAX], show[PATH_MAX], p[PATH_MAX], t[800];
    cat_dir(j, dir, sizeof dir);
    pjoin(show, sizeof show, dir, j->name);
    pjoin(p, sizeof p, show, "tvshow.nfo");
    if (exists(p) || mkdir_p(show)) return;
    FILE *f = fopen(p, "w");
    if (!f) return;
    xesc(t, sizeof t, j->name, 0);
    fprintf(f, "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n<tvshow>\n  <title>%s</title>\n</tvshow>\n", t);
    fclose(f);
}

static int worker_mode = 0;        /* 1 inside "zd worker": progress as plain lines for the journal */

/* YouTube channel link (not a playlist)? */
static int url_is_channel(const char *u) {
    if (!strstr(u, "youtube.com/") || strstr(u, "list=")) return 0;
    return strstr(u, "/@") || strstr(u, "/channel/") || strstr(u, "/c/") || strstr(u, "/user/");
}

/* https://www.youtube.com/@name/featured?x=1 -> https://www.youtube.com/@name */
static void channel_base(const char *u, char *out, size_t sz) {
    static const char *mk[] = {"/@", "/channel/", "/c/", "/user/"};
    cpy(out, sz, u);
    for (size_t i = 0; i < sizeof mk / sizeof *mk; i++) {
        char *p = strstr(out, mk[i]);
        if (!p) continue;
        p += strlen(mk[i]);
        p += strcspn(p, "/?#");
        *p = 0;
        return;
    }
}

/* yt-dlp -f for MP4.
   H.264 (avc1) first: plays directly on every client and even old Intel GPUs (VA-API) can
   decode/encode it. AV1/VP9 (what YouTube gives by default) made Jellyfin stutter.
   Hard limit: never above MAX_HEIGHT / MAX_FPS (1080p60 - what most TVs/boxes can output),
   also in the fallbacks; the very last resort is the smallest format, never a bigger one. */
static void video_format(const job_t *j, char *fmt, size_t sz) {
    int qh = j->quality > 0 && j->quality < MAX_HEIGHT ? j->quality : MAX_HEIGHT;
    snprintf(fmt, sz,
             "bv*[vcodec^=avc1][height<=%d][fps<=?%d]+ba[ext=m4a]/b[vcodec^=avc1][height<=%d][fps<=?%d]/"
             "bv*[height<=%d][fps<=?%d][ext=mp4]+ba[ext=m4a]/bv*[height<=%d][fps<=?%d]+ba/"
             "b[height<=%d][fps<=?%d]/wv*+ba/w",
             qh, MAX_FPS, qh, MAX_FPS, qh, MAX_FPS, qh, MAX_FPS, qh, MAX_FPS);
}

/* Run the download. Returns yt-dlp exit code. */
static int download(const job_t *j) {
    char base[PATH_MAX], otmpl[PATH_MAX + 16], thumb[PATH_MAX + 32];
    char archive[PATH_MAX], fmt[640], dirbuf[PATH_MAX], album[700], track[64];
    char tabs[3][4200], brk[48], subl[48];
    char listfile[PATH_MAX];
    const int x = job_extras(j);
    tmp_path(listfile, sizeof listfile, "zd-files-XXXXXX");
    int lfd = mkstemp(listfile);
    if (lfd >= 0) close(lfd);

    cat_dir(j, dirbuf, sizeof dirbuf);
    if (mkdir_p(dirbuf)) die("cannot create folder: %s (check MEDIA_ROOT / permissions)", dirbuf);
    build_base(j, base, sizeof base);
    if ((size_t)snprintf(otmpl, sizeof otmpl, "%s.%%(ext)s", base) >= sizeof otmpl) die("path too long");

    char *av[96];
    int n = 0;
#define A(x) (av[n++] = (char *)(x))
    A("yt-dlp");
    A("--ignore-errors"); A("--no-overwrites"); A("--continue"); A("--no-mtime");
    A(j->playlist ? "--yes-playlist" : "--no-playlist");
    if (j->lib[0]) {
        state_path(archive, sizeof archive, j->lib, ".archive");
        A("--download-archive"); A(archive);
    }
    A("-o"); A(otmpl);
    A("--embed-metadata");
    A("--no-write-playlist-metafiles");   /* no empty "<channel> [id].jpg" in the folder */

    if (j->kind == K_TEXT) {
        A("--skip-download"); A("--force-write-archive");
    } else if (j->kind == K_MP3) {
        A("-f"); A("ba/b"); A("-x"); A("--audio-format"); A("mp3"); A("--audio-quality"); A("0");
        A("--parse-metadata"); A("%(artist,uploader,channel|)s:%(meta_artist)s");
        if (j->playlist) {
            char e[600];
            tesc(e, sizeof e, j->name);
            snprintf(album, sizeof album, "%s:%%(meta_album)s", e);
            A("--parse-metadata"); A(album);
            cpy(track, sizeof track, "%(playlist_index|)s:%(meta_track)s");
            A("--parse-metadata"); A(track);
        }
    } else {
        video_format(j, fmt, sizeof fmt);
        A("-f"); A(fmt); A("--merge-output-format"); A("mp4");
    }

    if ((x & X_THUMB) && j->kind != K_TEXT) {
        if (j->kind == K_MP3) { A("--embed-thumbnail"); A("--convert-thumbnails"); A("jpg"); }
        else {
            /* MP4: only the -poster/-thumb.jpg next to the video (what Jellyfin reads). No --embed-thumbnail:
               it rewrites the whole video file once more - pure disk and CPU work on this small server. */
            snprintf(thumb, sizeof thumb, "thumbnail:%s%s.%%(ext)s", base, j->cat == CAT_SHOWS ? "-thumb" : "-poster");
            A("--write-thumbnail"); A("--convert-thumbnails"); A("jpg"); A("-o"); A(thumb);
        }
    }
    if (x & (X_SUB_EN | X_SUB_AR)) {
        snprintf(subl, sizeof subl, "%s%s-live_chat", (x & X_SUB_EN) ? "en.*," : "", (x & X_SUB_AR) ? "ar.*," : "");
        A("--write-subs"); A("--write-auto-subs"); A("--sub-langs"); A(subl);
        A("--convert-subs"); A("srt"); A("--sleep-subtitles"); A("1");
    }
    if ((x & X_DESC) && j->kind != K_TEXT) A("--write-description");
    if (lfd >= 0 && j->kind != K_TEXT) { A("--print-to-file"); A(REC_TMPL); A(listfile); }
    if (worker_mode) {
        A("--newline"); A("--progress-delta"); A("5");
        /* go slower so YouTube does not answer "Sign in to confirm you're not a bot" */
        A("--sleep-requests"); A("2"); A("--sleep-interval"); A("15"); A("--max-sleep-interval"); A("40");
    }
    /* YouTube needs a JavaScript runtime: yt-dlp uses deno by default; on Android (Termux) there is no
       deno, so use Node.js when that is what is installed */
    if (!in_path("deno") && in_path("node")) { A("--js-runtimes"); A("node"); }
    char cookies[PATH_MAX];   /* optional: browser cookies exported to ~/.config/zd/cookies.txt */
    const char *home = getenv("HOME");
    if (home && (size_t)snprintf(cookies, sizeof cookies, "%s/.config/zd/cookies.txt", home) < sizeof cookies && exists(cookies)) {
        A("--cookies"); A(cookies);
    }

    /* channel "from now on": the tabs are newest-first, so stop at the first video older than "since"
       instead of scanning the whole channel (the archive skips the 2-day overlap without extracting it) */
    int ntabs = 0;
    if (j->follow) {
        char cb[4096];
        channel_base(j->url, cb, sizeof cb);
        snprintf(tabs[ntabs++], sizeof tabs[0], "%s/videos", cb);
        if (j->inc_shorts) snprintf(tabs[ntabs++], sizeof tabs[0], "%s/shorts", cb);
        if (j->inc_live) snprintf(tabs[ntabs++], sizeof tabs[0], "%s/streams", cb);
        /* NOT --dateafter: its rejection happens before the break check, so yt-dlp would scan the
           whole channel. The break filter alone both filters and stops at the first older video. */
        snprintf(brk, sizeof brk, "upload_date>=?%s", j->since);
        A("--break-match-filters"); A(brk);
        A("--break-per-input");                                    /* each tab stops on its own */
        A("--lazy-playlist");
    }

    char extrabuf[1024];
    const char *extra = getenv("ZD_EXTRA"); /* e.g. ZD_EXTRA="--cookies-from-browser firefox" */
    if (extra && *extra) {
        cpy(extrabuf, sizeof extrabuf, extra);
        for (char *t = strtok(extrabuf, " "); t && n < 88; t = strtok(NULL, " ")) A(t);
    }
    A("--");
    if (ntabs) for (int t = 0; t < ntabs; t++) A(tabs[t]);
    else A(j->url);
    av[n] = NULL;
#undef A

    if (j->cat == CAT_SHOWS && j->kind != K_TEXT) write_tvshow_nfo(j);
    int rc = run(av);

    /* post-processing: transcripts + nfo cleanup for every finished file */
    int made = 0, files = 0;
    if (j->kind == K_TEXT) {
        char d[PATH_MAX];
        pjoin(d, sizeof d, dirbuf, j->name);
        made = make_transcripts(d, NULL);
    } else {
        FILE *lf = fopen(listfile, "r");
        static char line[65536], rec[REC_FIELDS][8192];
        while (lf && fgets(line, sizeof line, lf)) {
            line[strcspn(line, "\r\n")] = 0;
            char *p = line;
            for (int i = 0; i < REC_FIELDS; i++) {
                char *tab = p ? strchr(p, '\t') : NULL;
                if (tab) *tab = 0;
                if (p) json_value(p, rec[i], sizeof rec[i]); else rec[i][0] = 0;
                p = tab ? tab + 1 : NULL;
            }
            char *path = rec[R_PATH];
            if (!*path) continue;
            files++;
            char *slash = strrchr(path, '/'), *dot = strrchr(path, '.');
            if (!slash || !dot || dot < slash || !(x & (X_NFO | X_MD))) continue;
            *dot = 0;
            if (j->kind == K_MP4 && (x & X_NFO)) {
                char nfop[8200];
                snprintf(nfop, sizeof nfop, "%s.nfo", path);
                write_nfo(j, nfop, rec);
            }
            *slash = 0;
            if (x & X_MD) made += make_transcripts(path, slash + 1);   /* only when chosen */
        }
        if (lf) fclose(lf);
    }
    unlink(listfile);

    hr();
    if (j->kind != K_TEXT) good("%d file(s) saved", files);
    if (made) good("%d transcript .md file(s) written", made);
    if (rc == 1) warn("some items failed (private / removed / blocked). Run the same command again to retry.");
    else if (rc == 130) warn("stopped. Run the same command again to resume.");
    else if (rc) fail("yt-dlp error (see above). Try: zd selfupdate");
    return rc;
}

/* ---------- libraries ---------- */
static int resolve_library(const char *name, char *out, size_t sz) {
    char d[PATH_MAX], p[PATH_MAX];
    state_path(p, sizeof p, name, ".conf");
    if (exists(p)) { cpy(out, sz, name); return 0; }
    state_path(d, sizeof d, NULL, NULL);
    DIR *dd = opendir(d);
    if (!dd) return -1;
    struct dirent *e;
    int hits = 0;
    while ((e = readdir(dd))) {
        if (!ends_with(e->d_name, ".conf")) continue;
        char lib[NAME_MAX + 1];
        cpy(lib, sizeof lib, e->d_name);
        lib[strlen(lib) - 5] = 0;
        if (!ci_contains(lib, name)) continue;
        if (hits++ == 0) cpy(out, sz, lib);
        else { if (hits == 2) fprintf(stderr, "Several match \"%s\":\n  %s\n", name, out); fprintf(stderr, "  %s\n", lib); }
    }
    closedir(dd);
    return hits == 1 ? 0 : hits > 1 ? -2 : -1;
}

/* ---------- background queue (MEDIA_ROOT/.zd/queue) ---------- */
static void queue_path(char *out, size_t sz, const char *name) {
    char d[PATH_MAX], q[PATH_MAX];
    state_path(d, sizeof d, NULL, NULL);
    pjoin(q, sizeof q, d, QUEUE_DIR);
    if (name) pjoin(out, sz, q, name); else cpy(out, sz, q);
}

static int cmp_str(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

/* Queue order (2.9) - the order the worker runs and zd status shows:
   1. the job downloading now (queue/.current) - also resumes a half-done job after a restart
   2. jobs that never failed, SMALLEST estimated size first (text-only jobs are tiny);
      jobs of unknown size (playlists, channels, updates) after them, oldest first
   3. jobs waiting for another try (tries > 0), oldest first - "failed jobs go to the back" (2.4) */
typedef struct { char name[NAME_MAX + 1]; int cur, retry, unknown; long long size; } qkey_t;
static int cmp_qkey(const void *a, const void *b) {
    const qkey_t *x = a, *y = b;
    if (x->cur != y->cur) return y->cur - x->cur;
    if (x->retry != y->retry) return x->retry - y->retry;
    if (x->unknown != y->unknown) return x->unknown - y->unknown;
    if (x->size != y->size) return x->size < y->size ? -1 : 1;
    return strcmp(x->name, y->name);
}
static void current_job_name(char *out, size_t sz);
static void order_queue(char names[][NAME_MAX + 1], int n) {
    if (n < 2) return;
    qkey_t *k = malloc((size_t)n * sizeof *k);
    if (!k) return;
    char cur[NAME_MAX + 1];
    current_job_name(cur, sizeof cur);
    for (int i = 0; i < n; i++) {
        char p[PATH_MAX];
        job_t j;
        cpy(k[i].name, sizeof k[i].name, names[i]);
        queue_path(p, sizeof p, names[i]);
        k[i].cur = *cur && !strcmp(cur, names[i]);
        if (job_read_file(p, &j)) { k[i].retry = 1; k[i].unknown = 1; k[i].size = 0; continue; }
        k[i].retry = j.tries > 0;
        k[i].size = j.kind == K_TEXT ? 1 : j.size;
        k[i].unknown = k[i].size <= 0;
    }
    qsort(k, (size_t)n, sizeof *k, cmp_qkey);
    for (int i = 0; i < n; i++) cpy(names[i], NAME_MAX + 1, k[i].name);
    free(k);
}

/* *.job names of queue/ (run order, see order_queue) or queue/failed/ (oldest first) */
#define MAX_JOBS 512
static int list_jobs(int failed, char names[][NAME_MAX + 1], int max) {
    char d[PATH_MAX];
    queue_path(d, sizeof d, failed ? "failed" : NULL);
    DIR *dd = opendir(d);
    if (!dd) return 0;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(dd)) && n < max)
        if (e->d_name[0] != '.' && ends_with(e->d_name, ".job")) cpy(names[n++], NAME_MAX + 1, e->d_name);
    closedir(dd);
    qsort(names, (size_t)n, NAME_MAX + 1, cmp_str);
    if (!failed) order_queue(names, n);
    return n;
}

/* name of the job being downloaded (first field of queue/.current), "" if none */
static void current_job_name(char *out, size_t sz) {
    char p[PATH_MAX], line[NAME_MAX + 64] = "";
    out[0] = 0;
    queue_path(p, sizeof p, ".current");
    FILE *f = fopen(p, "r");
    if (!f) return;
    if (fgets(line, sizeof line, f)) { line[strcspn(line, "\t\n")] = 0; cpy(out, sz, line); }
    fclose(f);
}

static void job_file(int failed, const char *name, char *out, size_t sz) {
    char rel[NAME_MAX + 16];
    if ((size_t)snprintf(rel, sizeof rel, "%s%s", failed ? "failed/" : "", name) >= sizeof rel) die("name too long: %s", name);
    queue_path(out, sz, rel);
}

/* write a job file atomically: <dir>/.tmp-XXXXXX, fsync, rename to <dir>/<name> */
static int job_write_atomic(const char *dir, const char *name, const job_t *j, const char *error) {
    char tmp[PATH_MAX], dst[PATH_MAX];
    if (mkdir_p(dir)) return -1;
    pjoin(tmp, sizeof tmp, dir, ".tmp-XXXXXX");
    pjoin(dst, sizeof dst, dir, name);
    int fd = mkstemp(tmp);
    if (fd < 0) return -1;
    fchmod(fd, 0644);
    FILE *f = fdopen(fd, "w");
    if (!f) { close(fd); unlink(tmp); return -1; }
    fprintf(f, "# zd queue job\n");
    job_fields(f, j);
    fprintf(f, "playlist=%d\nepisode=%d\nlib=%s\ntries=%d\n", j->playlist, j->episode, j->lib, j->tries);
    if (j->size > 0) fprintf(f, "size=%lld\n", j->size);
    if (error && *error) fprintf(f, "error=%s\n", error);
    int bad = fflush(f) != 0 || fsync(fd) != 0;
    if (fclose(f) || bad || rename(tmp, dst)) { unlink(tmp); return -1; }
    return 0;
}

static int queue_has_lib(const char *lib) {
    static char names[MAX_JOBS][NAME_MAX + 1];
    int n = list_jobs(0, names, MAX_JOBS);
    for (int i = 0; i < n; i++) {
        char p[PATH_MAX];
        job_t q;
        job_file(0, names[i], p, sizeof p);
        if (job_read_file(p, &q) == 0 && !strcmp(q.lib, lib)) return 1;
    }
    return 0;
}

static void new_job_name(char *out, size_t sz) {   /* sorts by time = back of the queue */
    static int seq = 0;
    snprintf(out, sz, "%010lld-%06d-%03d.job", (long long)time(NULL), (int)getpid(), seq++);
}

static int enqueue(const job_t *j) {
    char d[PATH_MAX], name[96];
    queue_path(d, sizeof d, NULL);
    new_job_name(name, sizeof name);
    if (job_write_atomic(d, name, j, NULL)) { fail("cannot write the job file in %s: %s", d, strerror(errno)); return -1; }
    return 0;
}

static int worker_stopped(char *why, size_t sz) {
    char p[PATH_MAX];
    queue_path(p, sizeof p, ".stopped");
    FILE *f = fopen(p, "r");
    if (!f) return 0;
    if (why) { if (!fgets(why, (int)sz, f)) why[0] = 0; why[strcspn(why, "\n")] = 0; }
    fclose(f);
    return 1;
}

/* The worker runs as the systemd user service when it is installed (Linux / WSL with systemd),
   otherwise (Android Termux, WSL without systemd, ...) as a detached process logging to queue/worker.log. */
static int use_systemd(void) {
    static int v = -1;
    if (v >= 0) return v;
    const char *h = getenv("HOME");
    char u[PATH_MAX];
    v = 0;
    if (getenv("ZD_NO_SYSTEMD") || !in_path("systemctl") || !h) return v;
    snprintf(u, sizeof u, "%s/.config/systemd/user/%s", h, WORKER_UNIT);
    v = exists(u) || exists("/etc/systemd/user/" WORKER_UNIT) || exists("/usr/lib/systemd/user/" WORKER_UNIT);
    return v;
}

static char self_exe[PATH_MAX];      /* this program, to start "zd worker" */

static int spawn_worker(void) {
    char logp[PATH_MAX], qd[PATH_MAX];
    queue_path(qd, sizeof qd, NULL);
    queue_path(logp, sizeof logp, "worker.log");
    if (mkdir_p(qd)) return -1;
    struct stat st;
    if (stat(logp, &st) == 0 && st.st_size > 5L * 1024 * 1024) { char old[PATH_MAX + 8]; snprintf(old, sizeof old, "%s.1", logp); rename(logp, old); }
    fflush(stdout); fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {                      /* child: new session, then fork again so it is fully detached */
        setsid();
        if (fork() != 0) _exit(0);
        int in = open("/dev/null", O_RDONLY), lf = open(logp, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (in >= 0) dup2(in, 0);
        if (lf >= 0) { dup2(lf, 1); dup2(lf, 2); }
        execl(self_exe, self_exe, "worker", (char *)NULL);
        _exit(127);
    }
    int stt;
    waitpid(pid, &stt, 0);
    return 0;
}

static void start_worker(void) {
    int ok;
    char err[512] = "";
    if (use_systemd()) {
        char *argv[] = {"systemctl", "--user", "--no-block", "start", WORKER_UNIT, NULL};
        char out[256];
        ok = run_capture(argv, out, sizeof out, err, sizeof err) == 0;
    } else {
        ok = spawn_worker() == 0;
        if (!ok) cpy(err, sizeof err, strerror(errno));
    }
    if (!ok) {
        warn("could not start the background worker (%s)", *err ? err : "failed");
        warn("you can run it by hand: zd worker");
    } else say("Downloads run in the background (safe to close the terminal). Check: %szd status%s   log: %szd log%s",
               C("1"), C("0"), C("1"), C("0"));
}

/* zd update / menu Update: only queue the library; the worker downloads only new items */
static int enqueue_lib(const char *lib) {
    job_t j;
    if (lib_read(lib, &j)) { warn("cannot read library %s", lib); return -1; }
    if (queue_has_lib(lib)) { printf("  %s%s%s: already in the queue\n", C("1"), lib, C("0")); return 0; }
    char arch[PATH_MAX];
    state_path(arch, sizeof arch, lib, ".archive");
    if (enqueue(&j)) return -1;
    printf("  %s[queued]%s %s%s%s  (%s, %s, %ld already downloaded%s%s)\n", C("1;35"), C("0"), C("1"), lib, C("0"),
           CAT_KEY[j.cat], j.kind == K_MP3 ? "mp3" : j.kind == K_TEXT ? "text" : "mp4", count_lines(arch),
           j.follow ? ", new since " : "", j.follow ? j.since : "");
    return 0;
}

/* "from now on": after a good run, next time start FOLLOW_OVERLAP_DAYS before today */
static void follow_advance(const char *lib) {
    job_t cur;
    if (lib_read(lib, &cur) || !cur.follow) return;
    date_minus(cur.since, sizeof cur.since, FOLLOW_OVERLAP_DAYS);
    if (lib_write(&cur)) warn("could not save the new date in %s.conf", lib);
    else good("%s: next update starts from %s", lib, cur.since);
}

static volatile sig_atomic_t got_term = 0;
static void on_term(int sig) { (void)sig; got_term = 1; }

/* wait (forever) until youtube.com resolves: after boot or when the internet is down */
static int wait_for_network(void) {
    int said = 0;
    while (!got_term) {
        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof hints);
        hints.ai_socktype = SOCK_STREAM;
        if (getaddrinfo("youtube.com", "443", &hints, &res) == 0) { freeaddrinfo(res); return 0; }
        if (!said++) warn("no network yet (youtube.com does not resolve) - waiting...");
        for (int i = 0; i < 30 && !got_term; i++) sleep(1);
    }
    return -1;
}

/* zd worker: run queued jobs one at a time, oldest first. Only one worker (flock).
   Policy (2.4): a failed job goes to the back of the queue and the worker moves on; after MAX_TRIES
   it goes to queue/failed/ ("zd retry"). After a YouTube bot check it pauses BOT_PAUSE_MIN minutes. */
static int worker(void) {
    char qd[PATH_MAX], lockp[PATH_MAX], curp[PATH_MAX], stopp[PATH_MAX], faild[PATH_MAX];
    queue_path(qd, sizeof qd, NULL);
    queue_path(lockp, sizeof lockp, ".worker.lock");
    queue_path(curp, sizeof curp, ".current");
    queue_path(stopp, sizeof stopp, ".stopped");
    queue_path(faild, sizeof faild, "failed");
    if (mkdir_p(qd)) die("cannot create %s", qd);
    int lfd = open(lockp, O_CREAT | O_RDWR, 0644);
    if (lfd < 0) die("cannot open %s: %s", lockp, strerror(errno));
    if (flock(lfd, LOCK_EX | LOCK_NB)) { say("another zd worker is already running"); return 0; }
    {
        char pp[PATH_MAX];
        queue_path(pp, sizeof pp, ".worker.pid");
        FILE *pf = fopen(pp, "w");
        if (pf) { fprintf(pf, "%ld\n", (long)getpid()); fclose(pf); }
    }
    if (!isatty(0)) setpgid(0, 0);       /* detached: own process group, so "zd stop" also stops yt-dlp */
    /* Be light on the server (2.9): lowest CPU priority and lowest disk priority for the worker; yt-dlp,
       deno and ffmpeg inherit it. Jellyfin, Pi-hole and the rest always go first. Also set in
       zd-worker.service; here so it works without systemd too (Termux, WSL). Errors are harmless. */
    if (getpriority(PRIO_PROCESS, 0) < WORKER_NICE) setpriority(PRIO_PROCESS, 0, WORKER_NICE);
#ifdef SYS_ioprio_set
    syscall(SYS_ioprio_set, 1 /* IOPRIO_WHO_PROCESS */, 0, (2 << 13) | 7 /* best-effort, lowest level */);
#endif

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;          /* no SA_RESTART: sleep/waitpid return, then we exit cleanly */
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    worker_mode = 1;
    watch_stderr = 1;

    static char names[MAX_JOBS][NAME_MAX + 1];
    char pausep[PATH_MAX];
    queue_path(pausep, sizeof pausep, ".pause");
    unlink(stopp);                    /* old (2.1-2.3) "stop at first failure" marker */
    int done = 0;
    for (;;) {
        int n = list_jobs(0, names, MAX_JOBS);
        if (!n) { good("queue empty (%d job(s) done) - worker exits", done); break; }
        if (wait_for_network()) break;

        char jp[PATH_MAX], err[256] = "";
        job_file(0, names[0], jp, sizeof jp);
        job_t j;
        job_init(&j);
        int rc;
        if (job_read_file(jp, &j)) {
            char to[PATH_MAX];
            job_file(1, names[0], to, sizeof to);
            mkdir_p(faild);
            if (rename(jp, to)) unlink(jp);   /* never loop on a broken file */
            fail("job %s is unreadable - moved to queue/failed/", names[0]);
            continue;
        } else {
            if (j.follow && j.lib[0]) { job_t cur; if (lib_read(j.lib, &cur) == 0 && cur.follow) cpy(j.since, sizeof j.since, cur.since); }
            char dir[PATH_MAX];
            cat_dir(&j, dir, sizeof dir);
            if (mkdir_p(dir)) { rc = -1; snprintf(err, sizeof err, "cannot create folder %.200s", dir); }
            else {
                FILE *c = fopen(curp, "w");
                if (c) { fprintf(c, "%s\t%s\t%s\n", names[0], j.name, j.url); fclose(c); }
                printf("\n==> job %s: %s  %s%s%s\n", names[0], j.name, j.url, j.follow ? "  since " : "", j.follow ? j.since : "");
                bot_blocked = 0;
                rc = download(&j);
                unlink(curp);
            }
        }
        if (got_term) { say("stopping (job kept in the queue, it resumes next time)"); break; }
        /* 1 = some items failed: fine for a playlist (the archive retries them on the next update),
           but for a single video it means the video itself failed */
        if (bot_blocked)   /* items were skipped: try again later, the archive keeps what is done */
            cpy(err, sizeof err, "YouTube bot check (\"confirm you are not a bot\")");
        else if (rc == 0 || (rc == 1 && j.playlist)) {
            if (rc == 0 && j.follow && j.lib[0]) follow_advance(j.lib);   /* keep the date after a partial run */
            unlink(jp);
            done++;
            continue;
        }
        /* failure: skip to the next job. The failed one goes to the back of the queue;
           after MAX_TRIES it moves to failed/ (zd retry puts it back). */
        if (!*err) snprintf(err, sizeof err, "yt-dlp exit code %d", rc);
        j.tries++;
        if (j.tries < MAX_TRIES) {
            char nn[96];
            new_job_name(nn, sizeof nn);
            if (job_write_atomic(qd, nn, &j, err) == 0) unlink(jp);
            warn("job %s (%s) failed: %s - try %d/%d later, moving on to the next job", names[0], j.name, err, j.tries, MAX_TRIES);
        } else {
            if (job_write_atomic(faild, names[0], &j, err) == 0) unlink(jp);
            fail("job %s (%s) failed %d times: %s - moved to failed/ (zd retry)", names[0], j.name, j.tries, err);
        }
        if (bot_blocked && list_jobs(0, names, MAX_JOBS)) {   /* let YouTube calm down before the next job */
            time_t until = time(NULL) + BOT_PAUSE_MIN * 60;
            struct tm tm;
            char hm[16];
            localtime_r(&until, &tm);
            strftime(hm, sizeof hm, "%H:%M", &tm);
            FILE *ps = fopen(pausep, "w");
            if (ps) { fprintf(ps, "YouTube bot check - pausing until %s, then the next job\n", hm); fclose(ps); }
            warn("YouTube bot check: pausing %d minutes (until %s)", BOT_PAUSE_MIN, hm);
            while (!got_term && time(NULL) < until) sleep(5);
            unlink(pausep);
            if (got_term) break;
        }
    }
    close(lfd);
    return 0;
}

/* running = somebody holds the worker lock (works with or without systemd) */
static int worker_active(void) {
    char lockp[PATH_MAX];
    queue_path(lockp, sizeof lockp, ".worker.lock");
    int fd = open(lockp, O_RDONLY);
    if (fd < 0) return 0;
    int busy = flock(fd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK;
    close(fd);
    return busy;
}

/* last non-empty line of a file */
static void last_line(const char *path, char *out, size_t sz) {
    out[0] = 0;
    FILE *f = fopen(path, "r");
    if (!f) return;
    char buf[4096];
    if (fseek(f, -(long)(sizeof buf - 1), SEEK_END)) rewind(f);
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = 0;
    char *l = strrchr(buf, '\n');
    cpy(out, sz, l ? l + 1 : buf);
}

static void print_job_line(int failed, int idx, const char *name) {
    char p[PATH_MAX], line[4400], err[300] = "";
    job_t j;
    job_file(failed, name, p, sizeof p);
    if (job_read_file(p, &j)) { printf("  %2d) %s (unreadable)\n", idx, name); return; }
    FILE *f = (failed || j.tries) ? fopen(p, "r") : NULL;
    while (f && fgets(line, sizeof line, f))
        if (!strncmp(line, "error=", 6)) { line[strcspn(line, "\n")] = 0; cpy(err, sizeof err, line + 6); }
    if (f) fclose(f);
    char num[16];
    snprintf(num, sizeof num, "%s%d", failed ? "f" : "", idx);
    char sz[24];
    if (j.kind == K_TEXT) cpy(sz, sizeof sz, "tiny");
    else if (j.size >= 1024LL * 1024 * 1024) snprintf(sz, sizeof sz, "~%.1f GB", (double)j.size / (1024.0 * 1024 * 1024));
    else if (j.size > 0) snprintf(sz, sizeof sz, "~%lld MB", (j.size + 1024 * 1024 - 1) / (1024 * 1024));
    else cpy(sz, sizeof sz, "size ?");
    printf("  %s%3s%s) %s%-28s%s %-4s %-9s %s%s%s", C("1;36"), num, C("0"), C("1"), j.name, C("0"),
           j.kind == K_MP3 ? "mp3" : j.kind == K_TEXT ? "text" : "mp4", sz, C("2"), j.url, C("0"));
    if (failed || j.tries) printf("  %s(tries %d: %s)%s", failed ? C("1;31") : C("1;33"), j.tries, err, C("0"));
    putchar('\n');
}

static int show_status(void) {
    static char names[MAX_JOBS][NAME_MAX + 1];
    int active = worker_active();
    char why[512], cur[PATH_MAX], line[4400] = "";
    printf("\n%sWorker:%s %s\n", C("1"), C("0"), active ? "running" : "not running");
    char pp[PATH_MAX];
    queue_path(pp, sizeof pp, ".pause");
    FILE *pf = active ? fopen(pp, "r") : NULL;
    if (pf) { if (fgets(why, sizeof why, pf)) printf("  %s%s%s", C("1;33"), why, C("0")); fclose(pf); }
    queue_path(cur, sizeof cur, ".current");
    FILE *c = active ? fopen(cur, "r") : NULL;
    if (c && fgets(line, sizeof line, c)) {
        line[strcspn(line, "\n")] = 0;
        char *t1 = strchr(line, '\t'), *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
        if (t1) *t1 = 0;
        if (t2) *t2 = 0;
        printf("%sNow:%s %s  %s%s%s\n", C("1"), C("0"), t1 ? t1 + 1 : line, C("2"), t2 ? t2 + 1 : "", C("0"));
        char last[1024] = "";
        if (use_systemd()) {
            char *jv[] = {"journalctl", "--user", "-u", WORKER_UNIT, "-n", "1", "--no-pager", "-o", "cat", NULL};
            if (run_capture(jv, last, sizeof last, NULL, 0) != 0) last[0] = 0;
        } else {
            char lp[PATH_MAX];
            queue_path(lp, sizeof lp, "worker.log");
            last_line(lp, last, sizeof last);
        }
        if (*last) printf("     %s\n", last);
    }
    if (c) fclose(c);
    int n = list_jobs(0, names, MAX_JOBS);
    printf("\n%sQueued (%d)%s  - run order: current job, then smallest first (size ? = playlist/channel), retries last\n",
           C("1"), n, C("0"));
    for (int i = 0; i < n; i++) print_job_line(0, i + 1, names[i]);
    int nf = list_jobs(1, names, MAX_JOBS);
    printf("\n%sFailed (%d)%s%s\n", C("1"), nf, C("0"), nf ? "  - zd retry puts them back in the queue, zd cancel f<n> deletes one" : "");
    for (int i = 0; i < nf; i++) print_job_line(1, i + 1, names[i]);
    return 0;
}

static int retry_failed(void) {
    static char names[MAX_JOBS][NAME_MAX + 1];
    char stopp[PATH_MAX];
    int nf = list_jobs(1, names, MAX_JOBS), moved = 0;
    for (int i = 0; i < nf; i++) {
        char from[PATH_MAX], to[PATH_MAX];
        job_file(1, names[i], from, sizeof from);
        job_file(0, names[i], to, sizeof to);   /* same name: keeps its place (oldest first) */
        job_t j;
        char qd[PATH_MAX];
        queue_path(qd, sizeof qd, NULL);
        if (job_read_file(from, &j) == 0) { j.tries = 0; if (job_write_atomic(qd, names[i], &j, NULL) == 0) { unlink(from); moved++; continue; } }
        if (rename(from, to) == 0) moved++; else warn("cannot move %s: %s", names[i], strerror(errno));
    }
    queue_path(stopp, sizeof stopp, ".stopped");
    unlink(stopp);
    good("%d failed job(s) back in the queue", moved);
    start_worker();
    return 0;
}

static int cancel_job(const char *arg) {
    static char names[MAX_JOBS][NAME_MAX + 1];
    if (arg[0] == 'f' || arg[0] == 'F') {   /* f<n>: delete a failed job */
        int nf = list_jobs(1, names, MAX_JOBS), v = atoi(arg + 1);
        if (v < 1 || v > nf) { fail("no failed job %s (see: zd status)", arg); return 1; }
        char p[PATH_MAX], stopp[PATH_MAX];
        job_file(1, names[v - 1], p, sizeof p);
        print_job_line(1, v, names[v - 1]);
        if (unlink(p)) { fail("cannot remove %s: %s", p, strerror(errno)); return 1; }
        good("failed job deleted");
        if (nf == 1 && worker_stopped(NULL, 0)) {   /* nothing failed any more: let the queue continue */
            queue_path(stopp, sizeof stopp, ".stopped");
            unlink(stopp);
            if (list_jobs(0, names, MAX_JOBS)) start_worker();
        }
        return 0;
    }
    int n = list_jobs(0, names, MAX_JOBS), v = atoi(arg);
    if (v < 1 || v > n) { fail("no queued job %s (see: zd status)", arg); return 1; }
    char cur[NAME_MAX + 1];
    current_job_name(cur, sizeof cur);
    if (worker_active() && !strcmp(cur, names[v - 1])) {
        fail("job %d is downloading now.", v);
        fail("Stop it first:  zd stop   then: zd status   and: zd cancel <its new number>");
        return 1;
    }
    char p[PATH_MAX];
    job_file(0, names[v - 1], p, sizeof p);
    print_job_line(0, v, names[v - 1]);
    if (unlink(p)) { fail("cannot remove %s: %s", p, strerror(errno)); return 1; }
    good("removed from the queue (files already downloaded stay)");
    return 0;
}

/* run a log viewer; on a terminal, "q" + Enter (or Ctrl-C) closes it */
static int view_log(char *const argv[]) {
    if (!isatty(0)) return run(argv);
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) { signal(SIGINT, SIG_DFL); execvp(argv[0], argv); _exit(127); }
    void (*old)(int) = signal(SIGINT, SIG_IGN);
    int st = 0;
    for (;;) {
        if (waitpid(pid, &st, WNOHANG) == pid) break;
        struct pollfd pf = {0, POLLIN, 0};
        if (poll(&pf, 1, 500) > 0) {
            char b[64];
            if (!fgets(b, sizeof b, stdin) || b[0] == 'q' || b[0] == 'Q') {
                kill(pid, SIGTERM);
                while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
                break;
            }
        }
    }
    signal(SIGINT, old);
    return 0;
}

static int follow_log(void) {
    printf("%s(type q + Enter, or Ctrl-C, to stop watching - the download keeps going)%s\n", C("2"), C("0"));
    if (use_systemd()) {
        char *argv[] = {"journalctl", "--user", "-u", WORKER_UNIT, "-f", "-n", "30", NULL};
        return view_log(argv);
    }
    char lp[PATH_MAX];
    queue_path(lp, sizeof lp, "worker.log");
    char *argv[] = {"tail", "-n", "30", "-F", lp, NULL};
    return view_log(argv);
}

/* close every "zd log" viewer of this user (journalctl -f / tail -F on the worker log) */
static int close_log_viewers(void) {
    DIR *d = opendir("/proc");
    if (!d) return 0;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!isdigit((unsigned char)e->d_name[0])) continue;
        char p[300], cmd[4096];
        struct stat st;
        snprintf(p, sizeof p, "/proc/%s", e->d_name);
        if (stat(p, &st) || st.st_uid != getuid()) continue;
        snprintf(p, sizeof p, "/proc/%s/cmdline", e->d_name);
        int fd = open(p, O_RDONLY);
        if (fd < 0) continue;
        ssize_t r = read(fd, cmd, sizeof cmd - 1);
        close(fd);
        if (r <= 0) continue;
        int has_f = 0;
        for (ssize_t i = 0; i < r; i++) if (!cmd[i]) cmd[i] = ' ';
        cmd[r] = 0;
        has_f = strstr(cmd, " -f ") || strstr(cmd, " -F ");
        const char *prog = strrchr(cmd, '/');
        int jc = !strncmp(cmd, "journalctl ", 11) || (prog && !strncmp(prog, "/journalctl ", 12));
        int tl = !strncmp(cmd, "tail ", 5) || (prog && !strncmp(prog, "/tail ", 6));
        if (has_f && ((jc && strstr(cmd, WORKER_UNIT)) || (tl && strstr(cmd, "/.zd/queue/worker.log")))) {
            if (kill((pid_t)atol(e->d_name), SIGTERM) == 0) n++;
        }
    }
    closedir(d);
    return n;
}

/* zd stop: stop the worker; the current job stays queued and resumes next time */
static int stop_worker(void) {
    if (!worker_active()) { say("the worker is not running"); return 0; }
    if (use_systemd()) {
        char *argv[] = {"systemctl", "--user", "stop", WORKER_UNIT, NULL};
        return run(argv) ? 1 : 0;
    }
    char pp[PATH_MAX], buf[32] = "";
    queue_path(pp, sizeof pp, ".worker.pid");
    FILE *f = fopen(pp, "r");
    if (f) { if (!fgets(buf, sizeof buf, f)) buf[0] = 0; fclose(f); }
    long pid = atol(buf);
    if (pid <= 1) { fail("cannot find the worker process"); return 1; }
    kill((pid_t)-pid, SIGTERM);          /* its process group: zd worker + yt-dlp + ffmpeg */
    kill((pid_t)pid, SIGTERM);
    good("worker stopped (the current job stays in the queue)");
    return 0;
}

static int each_library(int do_update) {
    char d[PATH_MAX];
    state_path(d, sizeof d, NULL, NULL);
    DIR *dd = opendir(d);
    int count = 0, rc = 0;
    struct dirent *e;
    if (!do_update) printf("\n%sSaved playlists / channels%s  (%s)\n", C("1"), C("0"), d);
    while (dd && (e = readdir(dd))) {
        if (!ends_with(e->d_name, ".conf")) continue;
        char lib[NAME_MAX + 1], arch[PATH_MAX];
        cpy(lib, sizeof lib, e->d_name);
        lib[strlen(lib) - 5] = 0;
        count++;
        if (do_update) {
            if (enqueue_lib(lib)) rc = 1;
        } else {
            job_t j;
            if (lib_read(lib, &j)) continue;
            state_path(arch, sizeof arch, lib, ".archive");
            char from[32] = "";
            if (j.follow) snprintf(from, sizeof from, "from %.4s-%.2s-%.2s ", j.since, j.since + 4, j.since + 6);
            printf("  %s%-32s%s %-8s %-4s %4ld items  %s%s%s%s%s\n", C("1"), lib, C("0"), CAT_KEY[j.cat],
                   j.kind == K_MP3 ? "mp3" : j.kind == K_TEXT ? "text" : "mp4", count_lines(arch),
                   C("1;32"), from, C("2"), j.url, C("0"));
        }
    }
    if (dd) closedir(dd);
    if (!count) printf("  (none yet - download a playlist or channel first)\n");
    else if (do_update) start_worker();
    return rc;
}

static void show_config(void) {
    printf("\n%sMedia root:%s %s %s\n", C("1"), C("0"), S.root, is_dir(S.root) ? "" : "(does not exist - run: zd init)");
    printf("%sSettings from:%s %s\n\n", C("1"), C("0"), S.conf_used[0] ? S.conf_used : "built-in defaults (zd.c)");
    printf("  %-10s %-42s %s\n", "Category", "Folder", "Jellyfin library type");
    for (int c = 0; c < CAT_CUSTOM; c++) {
        char p[PATH_MAX];
        pjoin(p, sizeof p, S.root, S.dir[c]);
        printf("  %-10s %-42s %s%s\n", CAT_KEY[c], p, CAT_JF[c], is_dir(p) ? "" : "  (missing)");
    }
    printf("\n  Libraries state: %s/%s\n", S.root, STATE_DIR);
}

static int init_folders(void) {
    int bad = 0;
    for (int c = 0; c < CAT_CUSTOM; c++) {
        char p[PATH_MAX];
        pjoin(p, sizeof p, S.root, S.dir[c]);
        if (mkdir_p(p)) { fail("cannot create %s: %s", p, strerror(errno)); bad = 1; }
        else good("%s", p);
    }
    return bad;
}

/* ---------- interactive flow ---------- */
static int url_is_collection(const char *u) {
    return strstr(u, "list=") || strstr(u, "/playlist") || strstr(u, "/@") || strstr(u, "/channel/") ||
           strstr(u, "/c/") || strstr(u, "/user/") || strstr(u, "/sets/") || strstr(u, "/album");
}
static int looks_like_url(const char *s) { return !strncmp(s, "http://", 7) || !strncmp(s, "https://", 8); }

/* pull the first http(s) link out of pasted text */
static int extract_url(const char *in, char *out, size_t sz) {
    const char *p = strstr(in, "https://");
    const char *q = strstr(in, "http://");
    if (!p || (q && q < p)) p = q;
    if (!p) return 0;
    size_t n = 0;
    while (p[n] && !isspace((unsigned char)p[n]) && p[n] != '"' && p[n] != '\'') n++;
    if (n >= sz) return 0;
    memcpy(out, p, n);
    out[n] = 0;
    return 1;
}

typedef struct { char ptitle[512]; long pcount; char title[512]; char uploader[256]; char duration[32]; double secs; } linkinfo_t;

static int probe(const job_t *j, linkinfo_t *li) {
    char *argv[] = {"yt-dlp", "--flat-playlist", "--playlist-items", "1",
                    (char *)(j->playlist ? "--yes-playlist" : "--no-playlist"), "--print",
                    "%(playlist_title|)s\t%(playlist_count|)s\t%(title|)s\t%(playlist_uploader,channel,uploader|)s\t%(duration_string|)s\t%(duration|)s",
                    "--", (char *)j->url, NULL};
    char out[2048], err[1024];
    memset(li, 0, sizeof *li);
    int rc = run_capture(argv, out, sizeof out, err, sizeof err);
    if (rc != 0 && !*out) {
        fail("could not read the link: %s", *err ? err : "unknown error");
        if (strstr(err, "Sign in") || strstr(err, "cookies") || strstr(err, "login"))
            warn("needs a login. Try:  ZD_EXTRA=\"--cookies-from-browser firefox\" zd");
        else warn("if the site worked before, update yt-dlp: zd selfupdate");
        return -1;
    }
    char *f[6] = {0};
    char *s = out;
    for (int i = 0; i < 6; i++) { f[i] = s; s = s ? strchr(s, '\t') : NULL; if (s) *s++ = 0; }
    cpy(li->ptitle, sizeof li->ptitle, f[0]);
    li->pcount = f[1] ? atol(f[1]) : 0;
    cpy(li->title, sizeof li->title, f[2]);
    cpy(li->uploader, sizeof li->uploader, f[3]);
    cpy(li->duration, sizeof li->duration, f[4]);
    li->secs = f[5] && *f[5] != 'N' ? atof(f[5]) : 0;
    if (!strcmp(li->ptitle, "NA")) li->ptitle[0] = 0;
    if (!strcmp(li->uploader, "NA")) li->uploader[0] = 0;
    return 0;
}

static cat_t default_cat(const job_t *j) {
    if (j->kind == K_TEXT) return CAT_TEXT;
    if (j->kind == K_MP3) return CAT_MUSIC;
    if (strstr(j->url, "tiktok.com")) return CAT_TIKTOK;
    if (strstr(j->url, "youtube.com") || strstr(j->url, "youtu.be")) return CAT_YOUTUBE;
    return CAT_VIDEOS;
}

static void name_or(char *out, size_t sz, const char *a, const char *b, const char *c) {
    cpy(out, sz, (a && *a) ? a : (b && *b) ? b : c);
    sanitize(out);
}

/* readable preview of an output template */
static void pretty(char *out, size_t sz, const char *t) {
    static const struct { const char *from, *to; } R[] = {
        {"%(playlist_index)03d", "001"}, {"%(title).120B", "<title>"}, {"%(title).150B", "<title>"},
        {"%(id)s", "id"}, {"%%", "%"}};
    size_t o = 0;
    while (*t && o + 1 < sz) {
        int hit = 0;
        for (size_t i = 0; i < sizeof R / sizeof *R && !hit; i++) {
            size_t l = strlen(R[i].from);
            if (!strncmp(t, R[i].from, l)) {
                size_t tl = strlen(R[i].to);
                if (o + tl < sz) { memcpy(out + o, R[i].to, tl); o += tl; }
                t += l; hit = 1;
            }
        }
        if (!hit) out[o++] = *t++;
    }
    out[o] = 0;
}

/* "Which files with the video?" - the two suggested sets, a custom checklist, or the media file only */
static int ask_extras(const char *title, kind_t kind, int def_x) {
    if (assume_yes) return def_x;
    const char *o[] = {"Educational (suggested):   thumbnail + .nfo + EN/AR subtitles + transcript .md",
                       "Entertainment (suggested): thumbnail + .nfo + EN/AR subtitles",
                       "Custom - choose the files myself",
                       "Nothing - only the video / audio file"};
    int c = ask(title, o, 4, def_x == X_ENT ? 2 : 1);
    if (c == 1) return X_EDU;
    if (c == 2) return X_ENT;
    if (c == 4) return 0;
    int x = def_x >= 0 ? def_x : X_EDU;
    for (;;) {
        printf("\n%sFiles to save with it%s  %s(type numbers to switch on/off, e.g. 1 5 - Enter = done)%s\n",
               C("1"), C("0"), C("2"), C("0"));
        for (int i = 0; i < NXTRA; i++) {
            int na = kind == K_MP3 && (XTRA[i].bit == X_NFO);
            printf("  %s%d%s) [%s] %s%s%s\n", C("1;36"), i + 1, C("0"), (x & XTRA[i].bit) ? "x" : " ", XTRA[i].label,
                   na ? "  - video only" : XTRA[i].bit == X_THUMB && kind == K_MP3 ? "  - as the cover inside the mp3" : "",
                   XTRA[i].bit == X_MD ? "  - needs subtitles" : "");
        }
        char buf[128];
        read_line(color ? "\033[1;35m> \033[0m" : "> ", buf, sizeof buf);
        if (!*buf) break;
        int any = 0;
        for (char *t = strtok(buf, " ,"); t; t = strtok(NULL, " ,")) {
            int v = atoi(t);
            if (v >= 1 && v <= NXTRA) { x ^= XTRA[v - 1].bit; any = 1; }
        }
        if (!any) printf("Type numbers from 1 to %d (Enter = done)\n", NXTRA);
    }
    if ((x & X_MD) && !(x & (X_SUB_EN | X_SUB_AR))) say("the transcript is made from subtitles: EN + AR subtitles added");
    return x;
}

/* rough size, so the worker can take the lightest job first: duration x a typical bitrate.
   No extra request to YouTube (the duration comes from the link check). 0 = unknown (playlists, channels). */
static long long estimate_size(const job_t *j, const linkinfo_t *li) {
    if (j->kind == K_TEXT) return 1;
    if (j->playlist || li->secs <= 0) return 0;
    double bps;   /* bytes per second */
    if (j->kind == K_MP3) bps = 256000 / 8.0;
    else {
        int q = j->quality > 0 && j->quality < MAX_HEIGHT ? j->quality : MAX_HEIGHT;
        bps = (q >= 1080 ? 3000000 : q >= 720 ? 1600000 : q >= 480 ? 800000 : 500000) / 8.0 + 128000 / 8.0;
    }
    return (long long)(li->secs * bps) + 1;
}

/* questions that can be shared by several links: type, quality, extra files, folder */
static void ask_settings(job_t *j, int have_kind, int have_mode, int have_cat, int have_quality) {
    if (!have_kind) {
        const char *o[] = {"Video (MP4)", "Audio (MP3)", "Text only (.md transcript)"};
        j->kind = (kind_t)ask("What do you want?", o, 3, 1);
    }
    if (j->kind == K_MP4 && !have_quality) {
        const char *o[] = {"Best (H.264 up to 1080p - plays everywhere)", "1080p", "720p", "480p (small)"};
        static const int q[] = {0, 1080, 720, 480};
        j->quality = q[ask("Quality", o, 4, 1) - 1];
    }
    if (j->kind == K_TEXT) { j->raw = 0; j->edu = 1; j->extras = -1; }
    else if (!have_mode)
        set_extras(j, ask_extras("Which files do you want with it?", j->kind, X_EDU));

    /* folder / category */
    if (j->kind == K_TEXT) j->cat = CAT_TEXT;
    else if (!have_cat) {
        const char *o[CAT_COUNT - 1];
        char lab[CAT_COUNT][PATH_MAX + 200];
        int map[CAT_COUNT], k = 0, def = 1;
        cat_t dc = default_cat(j);
        for (int c = 0; c < CAT_COUNT; c++) {
            if (c == CAT_TEXT) continue;
            if (c == CAT_CUSTOM) snprintf(lab[k], sizeof lab[k], "%-28s %s(type any path)%s", "Custom path", C("2"), C("0"));
            else snprintf(lab[k], sizeof lab[k], "%-28s %s%s/%s%s", CAT_LABEL[c], C("2"), S.root, S.dir[c], C("0"));
            o[k] = lab[k];
            map[k] = c;
            if ((cat_t)c == dc) def = k + 1;
            k++;
        }
        j->cat = (cat_t)map[ask("Where to save it?", o, k, def) - 1];
    }
    if (j->cat == CAT_CUSTOM) {
        char p[PATH_MAX];
        do ask_text("Folder path (absolute, or relative to the media root)", assume_yes ? "Custom" : "", p, sizeof p);
        while (!*p);
        cpy(j->custom, sizeof j->custom, p);
    }
}

static void copy_settings(job_t *dst, const job_t *src) {
    dst->kind = src->kind; dst->quality = src->quality; dst->raw = src->raw; dst->edu = src->edu;
    dst->extras = src->extras;
    dst->cat = src->cat;
    cpy(dst->custom, sizeof dst->custom, src->custom);
}

/* per link: whole playlist or one video, then read the link. 0 = ok */
static int prep_link(job_t *j, linkinfo_t *li) {
    j->playlist = url_is_collection(j->url);
    if (j->playlist && strstr(j->url, "v=") && strstr(j->url, "list=")) {
        const char *o[] = {"The whole playlist", "Only this video"};
        j->playlist = ask("This video is inside a playlist. Download:", o, 2, 2) == 1;
    }
    say("Checking link...");
    if (probe(j, li)) return -1;
    if (j->playlist) {
        char cnt[48] = "";
        if (li->pcount > 0) snprintf(cnt, sizeof cnt, " (%ld videos)", li->pcount);
        good("Playlist: %s%s%s%s%s%s", C("1"), li->ptitle[0] ? li->ptitle : "?", C("0"), cnt,
             li->uploader[0] ? " - " : "", li->uploader);
    }
    else good("%s%s%s%s%s  %s", C("1"), li->title, C("0"), li->uploader[0] ? " - " : "", li->uploader, li->duration);
    return 0;
}

/* per link: channel "from now on", names, library */
static void ask_names(job_t *j, const linkinfo_t *li, int have_name) {
    if (j->playlist && url_is_channel(j->url) && j->kind != K_TEXT) {
        const char *o[] = {"The whole channel",
                           "Only new videos from now on (starts with the last 7 days)"};
        j->follow = ask("Download the whole channel, or only new videos from now on?", o, 2, 1) == 2;
        if (j->follow) {
            date_minus(j->since, sizeof j->since, FOLLOW_FIRST_DAYS);
            j->inc_shorts = yesno("Also include Shorts?", 0);
            j->inc_live = yesno("Also include live streams?", 0);
        }
    }

    char def[512];
    switch (j->cat) {
    case CAT_MOVIES:
        if (!j->playlist) {
            name_or(def, sizeof def, have_name ? j->name : NULL, li->title, "Movie");
            if (!have_name) ask_text("Movie name (Jellyfin uses it to find the poster)", def, j->name, sizeof j->name);
            else cpy(j->name, sizeof j->name, def);
            char y[16] = "";
            ask_text("Year (optional, e.g. 2010 - helps Jellyfin match the film)", "", y, sizeof y);
            if (strlen(y) == 4 && isdigit((unsigned char)y[0])) cpy(j->year, sizeof j->year, y);
        } else name_or(j->name, sizeof j->name, j->name, li->ptitle, "Movies playlist");
        break;
    case CAT_SHOWS: {
        name_or(def, sizeof def, j->name, j->playlist ? li->ptitle : li->uploader, "Series");
        if (!have_name) ask_text("Series name", def, j->name, sizeof j->name); else cpy(j->name, sizeof j->name, def);
        char s[16];
        ask_text("Season number", "1", s, sizeof s);
        j->season = atoi(s) > 0 ? atoi(s) : 1;
        if (!j->playlist) { ask_text("Episode number", "1", s, sizeof s); j->episode = atoi(s) > 0 ? atoi(s) : 1; }
        break;
    }
    case CAT_CUSTOM:
        name_or(j->name, sizeof j->name, j->name, j->playlist ? li->ptitle : li->title, "custom");
        break;
    default: { /* YouTube, TikTok, Videos, Music, Text */
        const char *q = j->cat == CAT_MUSIC ? (j->playlist ? "Album / folder name" : "Artist folder")
                                            : (j->playlist ? "Folder name" : "Folder (channel) name");
        const char *alt = j->playlist ? (strstr(j->url, "/@") && li->uploader[0] ? li->uploader : li->ptitle)
                                      : (j->cat == CAT_TEXT ? li->title : li->uploader);
        name_or(def, sizeof def, j->name, alt, j->cat == CAT_MUSIC ? "Unknown Artist" : "Misc");
        if (!have_name) ask_text(q, def, j->name, sizeof j->name); else cpy(j->name, sizeof j->name, def);
        break;
    }
    }
    sanitize(j->name);
    if (!*j->name) cpy(j->name, sizeof j->name, "Misc");

    /* collections become libraries that "update" can refresh */
    if (j->playlist) {
        cpy(j->lib, sizeof j->lib, j->name);
        sanitize(j->lib);
        job_t old;
        if (lib_read(j->lib, &old) == 0 && strcmp(old.url, j->url)) {
            warn("a library named \"%s\" already follows another link (%s)", j->lib, old.url);
            if (!yesno("Replace it with this link?", 0)) { size_t L = strlen(j->lib); snprintf(j->lib + (L > 240 ? 240 : L), 16, " (2)"); }
        }
    }
}

static void print_summary(const job_t *j, const linkinfo_t *li, int idx, int total) {
    char base[PATH_MAX], nice[PATH_MAX];
    build_base(j, base, sizeof base);
    pretty(nice, sizeof nice, base);
    if (total > 1) printf("%s%d)%s ", C("1;36"), idx, C("0"));
    printf("  Type:    %s%s%s", C("1;36"), j->kind == K_MP3 ? "MP3" : j->kind == K_TEXT ? "Text (.md)" : "MP4", C("0"));
    if (j->kind == K_MP4) printf("  %s", j->quality ? (j->quality == 1080 ? "1080p" : j->quality == 720 ? "720p" : "480p") : "best");
    if (j->size > 1) {
        if (j->size >= 1024LL * 1024 * 1024) printf("   Size: %s~%.1f GB%s", C("1;36"), (double)j->size / (1024.0 * 1024 * 1024), C("0"));
        else printf("   Size: %s~%lld MB%s", C("1;36"), (j->size + 1024 * 1024 - 1) / (1024 * 1024), C("0"));
    }
    putchar('\n');
    if (j->kind != K_TEXT) {
        int x = job_extras(j);
        char xs[96] = "";
        extras_str(x, xs, sizeof xs);
        printf("  Files:   %s%s%s%s%s\n", C("1;36"), j->kind == K_MP3 ? "mp3" : "mp4", *xs ? " + " : " only", xs, C("0"));
    }
    if (j->follow)
        printf("  Items:   %snew videos from %.4s-%.2s-%.2s on (videos%s%s)%s\n", C("1;36"), j->since, j->since + 4,
               j->since + 6, j->inc_shorts ? " + shorts" : "", j->inc_live ? " + live" : "", C("0"));
    else if (j->playlist && li->pcount) printf("  Items:   %s%ld videos%s\n", C("1;36"), li->pcount, C("0"));
    else printf("  Items:   %s%s%s\n", C("1;36"), j->playlist ? "playlist / channel" : "1 video", C("0"));
    printf("  Saved as: %s%s.%s%s\n", C("2"), nice, j->kind == K_MP3 ? "mp3" : j->kind == K_TEXT ? "md" : "mp4", C("0"));
    if (j->lib[0]) printf("  Later:   %szd \"%s\" update%s  (new videos only)\n", C("1;32"), j->lib, C("0"));
}

/* Download flow: first link in *first (flags already set from the command line).
   allow_more: offer "Add another link?". Confirmed items go to the background queue. */
static int download_flow(const job_t *first, int have_kind, int have_mode, int have_cat, int have_name, int have_quality,
                         int allow_more) {
    static job_t jobs[MAX_LINKS];
    static linkinfo_t info[MAX_LINKS];
    int nj = 1;
    jobs[0] = *first;
    while (allow_more && !assume_yes && nj < MAX_LINKS && yesno("Add another link?", 0)) {
        char link[4096];
        read_line(color ? "\n\033[1mPaste the link:\033[0m " : "\nPaste the link: ", link, sizeof link);
        if (!*link) break;
        jobs[nj] = *first;
        if (!extract_url(link, jobs[nj].url, sizeof jobs[nj].url)) { warn("that is not a link (it must start with http)"); continue; }
        nj++;
    }
    if (nj == MAX_LINKS) warn("at most %d links at once", MAX_LINKS);

    int same = nj > 1 && yesno("Use the same settings for all links?", 1);
    if (same) {
        ask_settings(&jobs[0], have_kind, have_mode, have_cat, have_quality);
        for (int i = 1; i < nj; i++) copy_settings(&jobs[i], &jobs[0]);
    }
    int ok = 0;
    for (int i = 0; i < nj; i++) {
        job_t *j = &jobs[i];
        if (nj > 1) { hr(); printf("%sLink %d of %d:%s %s\n", C("1"), i + 1, nj, C("0"), j->url); }
        if (prep_link(j, &info[i])) { warn("skipping this link"); j->url[0] = 0; continue; }
        if (!same) ask_settings(j, have_kind, have_mode, have_cat, have_quality);
        ask_names(j, &info[i], have_name);
        j->size = estimate_size(j, &info[i]);
        ok++;
    }
    if (!ok) return 1;

    hr();
    printf("%sSummary%s  (%d item%s)\n", C("1"), C("0"), ok, ok == 1 ? "" : "s");
    for (int i = 0, k = 0; i < nj; i++) if (jobs[i].url[0]) print_summary(&jobs[i], &info[i], ++k, ok);
    hr();
    if (!yesno("Start?", 1)) return 0;

    int queued = 0;
    for (int i = 0; i < nj; i++) {
        job_t *j = &jobs[i];
        if (!j->url[0]) continue;
        if (j->lib[0] && lib_write(j)) warn("could not save library info (update will not work)");
        if (enqueue(j) == 0) { queued++; good("queued: %s", j->name); }
    }
    if (queued) start_worker();
    return queued == ok ? 0 : 1;
}

/* zd follow [-e|-E] [-q N] <channel link | text file with links>...
   Follow YouTube channels "from now on": the starting point is the upload date of each channel's
   NEWEST video, so the first run downloads only that video and every later update only newer ones. */
static int follow_one(const char *raw, int extras, int quality) {
    char url[4096], base[4096], tab[4200], out[1024], err[1024], cookies[PATH_MAX];
    if (!extract_url(raw, url, sizeof url)) return 0;            /* blank line / comment */
    if (!url_is_channel(url)) { warn("not a YouTube channel link, skipped: %s", url); return 1; }
    channel_base(url, base, sizeof base);
    snprintf(tab, sizeof tab, "%s/videos", base);
    char *av[20];
    int n = 0;
    av[n++] = "yt-dlp"; av[n++] = "--playlist-items"; av[n++] = "1"; av[n++] = "--no-warnings";
    av[n++] = "--print"; av[n++] = "%(upload_date)s\t%(channel,uploader)s";
    const char *home = getenv("HOME");
    if (home && (size_t)snprintf(cookies, sizeof cookies, "%s/.config/zd/cookies.txt", home) < sizeof cookies && exists(cookies)) {
        av[n++] = "--cookies"; av[n++] = cookies;
    }
    if (!in_path("deno") && in_path("node")) { av[n++] = "--js-runtimes"; av[n++] = "node"; }
    av[n++] = "--"; av[n++] = tab; av[n] = NULL;
    printf("  %s%s%s ... ", C("1"), base, C("0"));
    fflush(stdout);
    int rc = run_capture(av, out, sizeof out, err, sizeof err);
    char *t = strchr(out, '\t');
    if (!t || t - out != 8 || !isdigit((unsigned char)out[0])) {
        printf("%sfailed%s\n", C("1;31"), C("0"));
        warn("%s", *err ? err : rc ? "yt-dlp error" : "could not read the newest video");
        return 1;
    }
    *t = 0;
    job_t j;
    job_init(&j);
    cpy(j.url, sizeof j.url, base);
    j.kind = K_MP4; j.quality = quality; j.cat = CAT_YOUTUBE; j.playlist = 1;
    set_extras(&j, extras);
    j.follow = 1;
    cpy(j.since, sizeof j.since, out);                            /* newest video's date */
    const char *at = strstr(base, "/@");
    name_or(j.name, sizeof j.name, t + 1, at ? at + 2 : NULL, "channel");
    cpy(j.lib, sizeof j.lib, j.name);
    sanitize(j.lib);
    job_t old;
    if (lib_read(j.lib, &old) == 0) {
        char ob[4096];
        channel_base(old.url, ob, sizeof ob);
        if (!strcmp(ob, base)) { printf("%salready saved as \"%s\"%s\n", C("2"), j.lib, C("0")); return 0; }
        size_t L = strlen(j.lib);
        snprintf(j.lib + (L > 240 ? 240 : L), 16, " (2)");
    }
    if (lib_write(&j) || enqueue(&j)) { printf("%sfailed%s\n", C("1;31"), C("0")); return 1; }
    printf("%s%s%s  (newest video %.4s-%.2s-%.2s)\n", C("1;32"), j.name, C("0"), j.since, j.since + 4, j.since + 6);
    return 0;
}

static int follow_cmd(int argc, char **argv) {
    int extras = X_EDU, quality = 0, bad = 0, any = 0, queued_before = 0;
    static char names[MAX_JOBS][NAME_MAX + 1];
    queued_before = list_jobs(0, names, MAX_JOBS);
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-e") || !strcmp(a, "-f")) { extras = X_EDU; continue; }
        if (!strcmp(a, "-E")) { extras = X_ENT; continue; }
        if (!strcmp(a, "-r")) { extras = 0; continue; }
        if (!strcmp(a, "-x") && i + 1 < argc) { extras = extras_parse(argv[++i]); continue; }
        if (!strcmp(a, "-q") && i + 1 < argc) { quality = atoi(argv[++i]); continue; }
        any = 1;
        if (looks_like_url(a)) { bad += follow_one(a, extras, quality); continue; }
        FILE *f = fopen(a, "r");
        if (!f) { warn("not a link or a readable file: %s", a); bad++; continue; }
        char line[4400];
        while (fgets(line, sizeof line, f)) bad += follow_one(line, extras, quality);
        fclose(f);
    }
    if (!any) die("usage: zd follow [-e|-E|-r|-x en,ar,thumb,nfo,desc,md] [-q 1080|720|480] <channel link | file with links>...");
    if (list_jobs(0, names, MAX_JOBS) > queued_before) {
        say("First run downloads only the newest video of each channel; later \"zd update\" gets only newer ones.");
        start_worker();
    }
    if (bad) warn("%d link(s) failed - run the same command again for them (already saved channels are skipped)", bad);
    return bad ? 1 : 0;
}

/* menu: paste channel links, follow them from their newest video on */
static void menu_add_channel(void) {
    static char links[MAX_LINKS][4096];
    int n = 0;
    printf("\n%sAdd YouTube channels%s - they are followed from their NEWEST video on\n", C("1"), C("0"));
    printf("%s(paste one link per line, Enter on an empty line to finish)%s\n", C("2"), C("0"));
    while (n < MAX_LINKS) {
        char buf[4096];
        read_line(color ? "\033[1;35mchannel link> \033[0m" : "channel link> ", buf, sizeof buf);
        if (!*buf) break;
        if (!extract_url(buf, links[n], sizeof links[n]) || !url_is_channel(links[n])) {
            warn("that is not a YouTube channel link (example: https://youtube.com/@name)");
            continue;
        }
        n++;
    }
    if (!n) return;
    int extras = ask_extras("Which files do you want with each video?", K_MP4, X_EDU);
    static char names[MAX_JOBS][NAME_MAX + 1];
    int before = list_jobs(0, names, MAX_JOBS), bad = 0;
    say("Reading the newest video of each channel...");
    for (int i = 0; i < n; i++) bad += follow_one(links[i], extras, 0);
    if (list_jobs(0, names, MAX_JOBS) > before) {
        say("First run downloads only the newest video of each channel; later \"Update\" gets only newer ones.");
        start_worker();
    }
    if (bad) warn("%d link(s) failed - try them again later", bad);
}

/* zd kill: close log windows and stop the download now (the job stays queued; zd start resumes) */
static int kill_all(void) {
    int n = close_log_viewers();
    if (n) good("closed %d log window(s)", n);
    int rc = stop_worker();
    say("resume later with: %szd start%s", C("1"), C("0"));
    return rc;
}

static int selfupdate(void) {
    char *a[] = {"yt-dlp", "-U", NULL};
    int rc = run(a);
    if (rc) warn("if yt-dlp was installed with pip:  pip install -U yt-dlp   (apt versions are too old)");
    return rc;
}

static void usage(void) {
    printf(
        "zakomi-dlp (zd) %s - zakomi TECH downloader (yt-dlp, organised for Jellyfin)\n\n"
        "  zd                      interactive menu (one or more links)\n"
        "  zd <url> [options]      download (asks what it needs)\n"
        "  zd <name> update        queue only NEW videos of a saved playlist/channel\n"
        "  zd update               queue an update of all saved playlists/channels\n"
        "  zd status               background downloads: current job, queue, failed\n"
        "  zd log                  follow the worker log (Ctrl-C stops watching only)\n"
        "  zd retry | cancel <n>   re-queue failed jobs | remove queued job n (f<n> = failed job n)\n"
        "  zd stop | start         stop the background worker (the current job resumes later) | start it again\n"
        "  zd kill                 close all zd log windows and stop the download now\n"
        "  zd follow <links|file>  follow YouTube channels from their newest video on\n"
        "  zd list | config | init | selfupdate | md <folder> | worker\n\n"
        "  options: -v mp4  -a mp3  -t text   -q 1080|720|480\n"
        "           -e educational (+ .md)  -E entertainment (no .md)  -r raw (media only)\n"
        "           -x en,ar,thumb,nfo,desc,md   choose the extra files (subtitles, thumbnail, .nfo,\n"
        "                                        description, transcript)\n"
        "           -c movies|shows|youtube|tiktok|videos|music|text   -n \"name\"   -y no questions\n\n"
        "  downloads run in the background (systemd user service %s), lightest job first,\n"
        "  at the lowest CPU/disk priority so the server stays fast\n"
        "  media root: %s   (change in /etc/zd.conf, ~/.config/zd/zd.conf or $ZD_MEDIA_ROOT)\n\n"
        "  zd is a front-end for yt-dlp (https://github.com/yt-dlp/yt-dlp) and FFmpeg;\n"
        "  they do all the downloading. Use it only for content you are allowed to download.\n",
        ZD_VERSION, WORKER_UNIT, S.root);
}

/* interactive picker for option 2: choose one saved playlist/channel, or all */
static void menu_update(void) {
    char d[PATH_MAX];
    state_path(d, sizeof d, NULL, NULL);
    DIR *dd = opendir(d);
    if (!dd) { printf("\n  (none yet - download a playlist or channel first)\n"); return; }
    static char names[256][NAME_MAX + 1];
    int nn = 0;
    struct dirent *e;
    printf("\n%sUpdate which playlist / channel?%s\n", C("1"), C("0"));
    while ((e = readdir(dd)) && nn < 256) {
        if (!ends_with(e->d_name, ".conf")) continue;
        char lib[NAME_MAX + 1];
        cpy(lib, sizeof lib, e->d_name);
        lib[strlen(lib) - 5] = 0;
        job_t j;
        if (lib_read(lib, &j)) continue;
        char arch[PATH_MAX];
        state_path(arch, sizeof arch, lib, ".archive");
        cpy(names[nn], sizeof names[nn], lib);
        printf("  %s%2d%s) %s%-30s%s %-8s %4ld items\n", C("1;36"), nn + 1, C("0"), C("1"), lib, C("0"),
               CAT_KEY[j.cat], count_lines(arch));
        nn++;
    }
    closedir(dd);
    if (!nn) { printf("  (none yet - download a playlist or channel first)\n"); return; }
    printf("  %sa%s) All\n", C("1;36"), C("0"));
    char buf[64];
    read_line(color ? "\033[1;35m> \033[0m" : "> ", buf, sizeof buf);
    if (!*buf) return;
    if (*buf == 'a' || *buf == 'A') { each_library(1); return; }
    int v = atoi(buf);
    if (v < 1 || v > nn) { warn("type a number from 1 to %d, or a", nn); return; }
    if (enqueue_lib(names[v - 1]) == 0) start_worker();
}

static void menu_cancel(void) {
    show_status();
    char buf[64];
    read_line(color ? "\n\033[1mCancel which job (number, f<n> = failed one, Enter = none)?\033[0m " : "\nCancel which job (number, f<n> = failed one, Enter = none)? ",
              buf, sizeof buf);
    if (*buf) cancel_job(buf);
}

static int menu(void) {
    for (;;) {
        banner();
        printf("  %s1%s) Download (paste one or more links)\n", C("1;36"), C("0"));
        printf("  %s2%s) Update saved playlists / channels\n", C("1;36"), C("0"));
        printf("  %s3%s) Show saved playlists\n", C("1;36"), C("0"));
        printf("  %s4%s) Show folders\n", C("1;36"), C("0"));
        printf("  %s5%s) Download status (queue)\n", C("1;36"), C("0"));
        printf("  %s6%s) Follow the download log\n", C("1;36"), C("0"));
        printf("  %s7%s) Retry failed downloads\n", C("1;36"), C("0"));
        printf("  %s8%s) Cancel a queued download\n", C("1;36"), C("0"));
        printf("  %s9%s) Add a channel (from its newest video)\n", C("1;36"), C("0"));
        printf("  %sq%s) Quit\n", C("1;36"), C("0"));
        char in[4096];
        read_line(color ? "\033[1;35m> \033[0m" : "> ", in, sizeof in);
        if (!*in) continue;
        if (!strcasecmp(in, "q")) return 0;
        else if (!strcmp(in, "1") || looks_like_url(in)) {   /* a link pasted at the menu still works directly */
            char link[4096];
            if (!strcmp(in, "1")) read_line(color ? "\n\033[1mPaste the link:\033[0m " : "\nPaste the link: ", link, sizeof link);
            else cpy(link, sizeof link, in);
            if (!*link) continue;
            job_t j;
            job_init(&j);
            if (!extract_url(link, j.url, sizeof j.url)) warn("that is not a link (it must start with http)");
            else download_flow(&j, 0, 0, 0, 0, 0, 1);
        }
        else if (!strcmp(in, "2")) menu_update();
        else if (!strcmp(in, "3")) each_library(0);
        else if (!strcmp(in, "4")) show_config();
        else if (!strcmp(in, "5")) show_status();
        else if (!strcmp(in, "6")) follow_log();
        else if (!strcmp(in, "7")) retry_failed();
        else if (!strcmp(in, "8")) menu_cancel();
        else if (!strcmp(in, "9")) menu_add_channel();
        else { warn("type a number from 1 to 9, or q"); continue; }
        if (!yesno("Back to the menu?", 1)) return 0;
    }
}

int main(int argc, char **argv) {
    {
        ssize_t n = readlink("/proc/self/exe", self_exe, sizeof self_exe - 1);
        if (n > 0) self_exe[n] = 0;
        else cpy(self_exe, sizeof self_exe, argv[0]);
    }
    color = isatty(1) && !getenv("NO_COLOR");
    setvbuf(stdout, NULL, _IOLBF, 0);
    load_settings();

    if (argc >= 2 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help") || !strcmp(argv[1], "help"))) { usage(); return 0; }
    if (argc >= 2 && !strcmp(argv[1], "--version")) { printf("zakomi-dlp (zd) %s\n", ZD_VERSION); return 0; }
    if (argc >= 2 && !strcmp(argv[1], "config")) { show_config(); return 0; }
    if (argc >= 2 && !strcmp(argv[1], "init")) return init_folders();
    if (argc >= 2 && !strcmp(argv[1], "list")) { each_library(0); return 0; }
    if (argc == 2 && !strcmp(argv[1], "status")) return show_status();
    if (argc == 2 && !strcmp(argv[1], "log")) return follow_log() ? 1 : 0;
    if (argc == 2 && !strcmp(argv[1], "retry")) return retry_failed();
    if (argc == 2 && !strcmp(argv[1], "stop")) return stop_worker();
    if (argc == 2 && !strcmp(argv[1], "kill")) return kill_all();
    if (argc == 2 && !strcmp(argv[1], "start")) {
        static char names[MAX_JOBS][NAME_MAX + 1];
        if (!list_jobs(0, names, MAX_JOBS)) { say("the queue is empty - nothing to start"); return 0; }
        if (worker_active()) { say("the worker is already running"); return 0; }
        start_worker();
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "cancel")) {
        if (argc != 3) die("usage: zd cancel <n>   (numbers from: zd status)");
        return cancel_job(argv[2]);
    }
    if (argc >= 2 && !strcmp(argv[1], "md")) {
        if (argc < 3) die("usage: zd md <folder>");
        int m = make_transcripts(argv[2], NULL);
        printf("%d transcript file(s) written\n", m);
        return 0;
    }

    if (!in_path("yt-dlp")) die("yt-dlp is not installed (see README).");
    if (!in_path("ffmpeg")) warn("ffmpeg not found: merging, MP3, thumbnails and subtitles will fail.");
    if (argc >= 2 && !strcmp(argv[1], "selfupdate")) return selfupdate() ? 1 : 0;
    if (argc >= 2 && !strcmp(argv[1], "follow")) return follow_cmd(argc - 2, argv + 2);
    if (argc == 2 && !strcmp(argv[1], "worker")) return worker();

    if (argc == 1) return menu();
    if (argc == 2 && !strcmp(argv[1], "update")) return each_library(1) ? 1 : 0;
    if (argc == 3 && (!strcmp(argv[2], "update") || !strcmp(argv[1], "update"))) {
        const char *name = !strcmp(argv[2], "update") ? argv[1] : argv[2];
        char lib[256];
        int r = resolve_library(name, lib, sizeof lib);
        if (r == -2) return 1;
        if (r) die("no saved playlist/channel matching \"%s\" (see: zd list)", name);
        if (enqueue_lib(lib)) return 1;
        start_worker();
        return 0;
    }

    job_t j;
    job_init(&j);
    if (!looks_like_url(argv[1]) || !extract_url(argv[1], j.url, sizeof j.url)) {
        fail("\"%s\" is not a link or a command", argv[1]);
        usage();
        return 1;
    }
    int hk = 0, hm = 0, hc = 0, hn = 0, hq = 0;
    for (int i = 2; i < argc; i++) {
        const char *o = argv[i];
        if (!strcmp(o, "-v")) { j.kind = K_MP4; hk = 1; }
        else if (!strcmp(o, "-a")) { j.kind = K_MP3; hk = 1; }
        else if (!strcmp(o, "-t")) { j.kind = K_TEXT; hk = 1; }
        else if (!strcmp(o, "-e") || !strcmp(o, "-f")) { set_extras(&j, X_EDU); hm = 1; }   /* -f: old name */
        else if (!strcmp(o, "-E")) { set_extras(&j, X_ENT); hm = 1; }
        else if (!strcmp(o, "-r")) { set_extras(&j, 0); hm = 1; }
        else if (!strcmp(o, "-x") && i + 1 < argc) { set_extras(&j, extras_parse(argv[++i])); hm = 1; }
        else if (!strcmp(o, "-y")) assume_yes = 1;
        else if (!strcmp(o, "-q") && i + 1 < argc) { j.quality = atoi(argv[++i]); hq = 1; }
        else if (!strcmp(o, "-n") && i + 1 < argc) { cpy(j.name, sizeof j.name, argv[++i]); hn = 1; }
        else if (!strcmp(o, "-c") && i + 1 < argc) {
            j.cat = cat_from_key(argv[++i]);
            if (j.cat == CAT_COUNT || j.cat == CAT_CUSTOM) die("unknown category: %s", argv[i]);
            hc = 1;
        } else die("unknown option: %s", o);
    }
    if (!hk) j.kind = K_MP4;
    if (!hk && !assume_yes) j.kind = 0;
    if (assume_yes) hk = 1;
    return download_flow(&j, hk, hm, hc, hn, hq, 0) ? 1 : 0;
}
