#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "youtube.h"
#include "pumpy.h"
#include "movie.h"

#include <SDL.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
    #include <windows.h>
    #include <direct.h>
    #define yt_mkdir(p) _mkdir(p)
#else
    #include <dirent.h>
    #include <errno.h>
    #include <fcntl.h>
    #include <signal.h>
    #include <sys/stat.h>
    #include <sys/types.h>
    #include <sys/wait.h>
    #include <unistd.h>
    #define yt_mkdir(p) mkdir((p), 0755)
#endif

/* ---------------------------------------------------------------------------
 * Constants & global state
 * ------------------------------------------------------------------------- */
#define YT_RING_FRAMES 6
#define YT_FRAME_BYTES (YT_VIDEO_W * YT_VIDEO_H * 3)

static const char* const k_modeNames[5] = {
    "NORMAL", "HARD", "CRAZY", "DOUBLE", "NIGHTMARE"
};
static const char* const k_modeLabels[5] = {
    "NORMAL (1P)", "HARD (1P)", "CRAZY (1P)", "FREESTYLE (Double)", "NIGHTMARE (Double)"
};

static char g_ytDlpPath[512];
static char g_ffmpegPath[512];
static bool g_toolsChecked = false;
static bool g_hasYtDlp = false;
static bool g_hasFfmpeg = false;

static YTEntry g_entries[YT_MAX_ENTRIES];
static int     g_entryCount = 0;

/* Menu UI state */
static bool         g_menuActive = false;
static int          g_focusRow = 0; /* 0=URL, 1=Step Source, 2=Mode, 3=List */
static char         g_urlInput[YT_URL_MAX];
static int          g_urlCursor = 0;
static int          g_listSel = 0;
static int          g_listScroll = 0;
static YTStepSource g_selSource = YT_STEP_AUTO_BEST; /* Default option 1 */
static int          g_selMode = 1;                   /* 0=NORMAL, 1=HARD, 2=CRAZY, 3=DOUBLE, 4=NIGHTMARE */
static int          g_returnState = STATE_CREDIT;
static char         g_uiMessage[256];
static bool         g_uiIsError = false;
static int          g_blinkTick = 0;

/* CLI pending launch */
static bool         g_cliPending = false;
static char         g_cliUrl[YT_URL_MAX];
static char         g_cliMode[32];
static YTStepSource g_cliSource = YT_STEP_AUTO_BEST;

/* Background loader state */
typedef struct {
    char         input[YT_URL_MAX];
    char         videoId[YT_ID_LEN];
    char         modeName[32];
    char         explicitStepPath[512];
    int          explicitZeroId;
    YTStepSource source;
} YTLoadRequest;

static SDL_mutex*  g_loadMutex = NULL;
static SDL_Thread* g_loadThread = NULL;
static volatile int g_loadCancel = 0;
static bool        g_isLoading = false;
static bool        g_loadDone = false;
static bool        g_loadOk = false;
static char        g_loadStatus[256];
static char        g_loadError[256];
static char        g_loadedVideoId[YT_ID_LEN];
static char        g_loadedTitle[160];
static char        g_loadedAudioPath[512];
static char        g_loadedVideoPath[512];
static char        g_loadedModeName[32];
static StepSong    g_loadedSong;
static YTStepResult g_loadedStepRes;

/* Active gameplay session state */
static bool         g_sessionActive = false;
static bool         g_sessionSongPending = false;
static StepSong     g_sessionSong;
static YTStepResult g_sessionStepRes;
static char         g_sessionVideoId[YT_ID_LEN];
static char         g_sessionTitle[160];
static char         g_sessionBadge[96];

/* Video decoder state (ffmpeg raw RGB24 pipe -> ring buffer -> GL texture) */
typedef struct {
    uint8_t* data;
    int64_t  frameIdx;
    bool     valid;
} YTVidSlot;

static struct {
    SDL_mutex*  mu;
    SDL_cond*   notEmpty;
    SDL_cond*   notFull;
    SDL_Thread* thread;
    bool        open;
    volatile int stopReq;
    bool        eof;
    bool        hasFrame;
    bool        dirty;
    int64_t     displayedIdx;
    int         head;
    int         tail;
    int         count;
    YTVidSlot   slots[YT_RING_FRAMES];
    uint8_t*    displayBuf;
    GLuint      tex;
    char        path[512];
#if defined(_WIN32)
    HANDLE      proc;
    HANDLE      stdoutRead;
#else
    pid_t       pid;
    int         stdoutFd;
#endif
} g_vid;

/* ---------------------------------------------------------------------------
 * String / path helpers
 * ------------------------------------------------------------------------- */
static void yt_trim(char* s) {
    if (!s) return;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) s[--len] = '\0';
    size_t start = 0;
    while (s[start] && isspace((unsigned char)s[start])) start++;
    if (start > 0) memmove(s, s + start, len - start + 1);
}

static void yt_strip_crlf(char* s) {
    if (!s) return;
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\r' || s[len - 1] == '\n')) s[--len] = '\0';
}

static bool yt_file_exists(const char* path) {
    if (!path || !*path) return false;
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    fclose(f);
    return true;
}

static void yt_ensure_dirs(void) {
    char p[512];
    snprintf(p, sizeof(p), "%s/YOUTUBE", g_game.currentDirectory);
    yt_mkdir(p);
    snprintf(p, sizeof(p), "%s/YOUTUBE/cache", g_game.currentDirectory);
    yt_mkdir(p);
    snprintf(p, sizeof(p), "%s/YOUTUBE/steps", g_game.currentDirectory);
    yt_mkdir(p);
    snprintf(p, sizeof(p), "%s/YOUTUBE/tools", g_game.currentDirectory);
    yt_mkdir(p);

    snprintf(p, sizeof(p), "%s/YOUTUBE/playlist.txt", g_game.currentDirectory);
    if (!yt_file_exists(p)) {
        FILE* f = fopen(p, "w");
        if (f) {
            fprintf(f, "# youtube-it-up-Zero playlist\n");
            fprintf(f, "# Format per line:\n");
            fprintf(f, "#   URL_OR_VIDEO_ID | Optional Title | Optional Step Source (1-4) | Optional Step Path or Hex Zero ID\n");
            fprintf(f, "# Step Sources:\n");
            fprintf(f, "#   1 = AUTO (default: local .stx/.ssc/.sm/.ucs if found, else audio auto-gen)\n");
            fprintf(f, "#   2 = AUDIO GEN (always auto-generate steps from video audio)\n");
            fprintf(f, "#   3 = LOCAL FILE (require matching local step file)\n");
            fprintf(f, "#   4 = ZERO MAP (match Pump It Up Zero .STX chart by ID/title)\n");
            fclose(f);
        }
    }

    snprintf(p, sizeof(p), "%s/YOUTUBE/zero_map.txt", g_game.currentDirectory);
    if (!yt_file_exists(p)) {
        FILE* f = fopen(p, "w");
        if (f) {
            fprintf(f, "# Map YouTube video IDs or title substrings to Pump It Up Zero hex song IDs\n");
            fprintf(f, "# Examples:\n");
            fprintf(f, "#   dQw4w9WgXcQ = 505\n");
            fprintf(f, "#   Beethoven Virus = 505\n");
            fprintf(f, "#   Canon-D = B19\n");
            fprintf(f, "#   Witch Doctor = C03\n");
            fclose(f);
        }
    }
}

/* ---------------------------------------------------------------------------
 * URL / video ID validation
 * ------------------------------------------------------------------------- */
bool YT_IsValidVideoId(const char* id) {
    if (!id) return false;
    size_t len = strlen(id);
    if (len != 11) return false;
    for (size_t i = 0; i < 11; i++) {
        unsigned char c = (unsigned char)id[i];
        if (!isalnum(c) && c != '-' && c != '_') return false;
    }
    return true;
}

static bool extractIdAfterMarker(const char* s, const char* marker, char outId[YT_ID_LEN]) {
    const char* p = strstr(s, marker);
    if (!p) return false;
    p += strlen(marker);
    char cand[12];
    int n = 0;
    while (n < 11 && p[n] && (isalnum((unsigned char)p[n]) || p[n] == '-' || p[n] == '_')) {
        cand[n] = p[n];
        n++;
    }
    cand[n] = '\0';
    if (n == 11 && YT_IsValidVideoId(cand)) {
        /* Reject if immediately followed by another ID char (means longer token) */
        if (isalnum((unsigned char)p[11]) || p[11] == '-' || p[11] == '_') return false;
        memcpy(outId, cand, YT_ID_LEN);
        return true;
    }
    return false;
}

bool YT_ExtractVideoId(const char* input, char outId[YT_ID_LEN]) {
    if (!input || !outId) return false;
    outId[0] = '\0';
    char buf[YT_URL_MAX];
    strncpy(buf, input, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    yt_trim(buf);
    if (!buf[0]) return false;

    if (YT_IsValidVideoId(buf)) {
        memcpy(outId, buf, YT_ID_LEN);
        return true;
    }
    if (extractIdAfterMarker(buf, "v=", outId)) return true;
    if (extractIdAfterMarker(buf, "youtu.be/", outId)) return true;
    if (extractIdAfterMarker(buf, "/shorts/", outId)) return true;
    if (extractIdAfterMarker(buf, "/embed/", outId)) return true;
    if (extractIdAfterMarker(buf, "/live/", outId)) return true;
    if (extractIdAfterMarker(buf, "/v/", outId)) return true;
    return false;
}

static bool isSafeSearchOrUrl(const char* s) {
    if (!s || !*s) return false;
    /* Refuse leading '-' so it can never be parsed as a CLI option */
    if (s[0] == '-') return false;
    return true;
}

/* ---------------------------------------------------------------------------
 * Safe cross-platform subprocess helpers (no shell interpolation!)
 * ------------------------------------------------------------------------- */
static bool findExecutable(const char* name, char* outPath, size_t outSize) {
#if defined(_WIN32)
    char cand[512];
    snprintf(cand, sizeof(cand), "%s/YOUTUBE/tools/%s.exe", g_game.currentDirectory, name);
    if (yt_file_exists(cand)) { strncpy(outPath, cand, outSize - 1); outPath[outSize - 1] = '\0'; return true; }
    snprintf(cand, sizeof(cand), "%s/%s.exe", g_game.currentDirectory, name);
    if (yt_file_exists(cand)) { strncpy(outPath, cand, outSize - 1); outPath[outSize - 1] = '\0'; return true; }
    DWORD r = SearchPathA(NULL, name, ".exe", (DWORD)outSize, outPath, NULL);
    return (r > 0 && r < outSize);
#else
    char cand[512];
    snprintf(cand, sizeof(cand), "%s/YOUTUBE/tools/%s", g_game.currentDirectory, name);
    if (access(cand, X_OK) == 0) { strncpy(outPath, cand, outSize - 1); outPath[outSize - 1] = '\0'; return true; }
    snprintf(cand, sizeof(cand), "%s/%s", g_game.currentDirectory, name);
    if (access(cand, X_OK) == 0) { strncpy(outPath, cand, outSize - 1); outPath[outSize - 1] = '\0'; return true; }

    const char* pathEnv = getenv("PATH");
    if (!pathEnv) pathEnv = "/usr/local/bin:/usr/bin:/bin";
    char* copy = strdup(pathEnv);
    if (!copy) return false;
    char* dir = strtok(copy, ":");
    while (dir) {
        snprintf(cand, sizeof(cand), "%s/%s", dir, name);
        if (access(cand, X_OK) == 0) {
            strncpy(outPath, cand, outSize - 1);
            outPath[outSize - 1] = '\0';
            free(copy);
            return true;
        }
        dir = strtok(NULL, ":");
    }
    free(copy);
    return false;
#endif
}

static void detectTools(void) {
    g_hasYtDlp  = findExecutable("yt-dlp", g_ytDlpPath, sizeof(g_ytDlpPath));
    g_hasFfmpeg = findExecutable("ffmpeg", g_ffmpegPath, sizeof(g_ffmpegPath));
    g_toolsChecked = true;
    Log_Print("YT: tools yt-dlp=%s ffmpeg=%s\n",
              g_hasYtDlp ? g_ytDlpPath : "(missing)",
              g_hasFfmpeg ? g_ffmpegPath : "(missing)");
}

bool YT_HasYtDlp(void) { if (!g_toolsChecked) detectTools(); return g_hasYtDlp; }
bool YT_HasFfmpeg(void) { if (!g_toolsChecked) detectTools(); return g_hasFfmpeg; }

#if defined(_WIN32)
static void winAppendQuoted(char* dst, size_t dstSize, const char* arg) {
    size_t pos = strlen(dst);
    if (pos > 0 && pos + 1 < dstSize) { dst[pos++] = ' '; dst[pos] = '\0'; }
    if (pos + 2 >= dstSize) return;
    dst[pos++] = '"';
    for (size_t i = 0; arg[i] && pos + 4 < dstSize; i++) {
        if (arg[i] == '"') { dst[pos++] = '\\'; dst[pos++] = '"'; }
        else if (arg[i] == '\\' && (arg[i + 1] == '"' || arg[i + 1] == '\0')) {
            dst[pos++] = '\\'; dst[pos++] = '\\';
        } else {
            dst[pos++] = arg[i];
        }
    }
    dst[pos++] = '"';
    dst[pos] = '\0';
}
#endif

static int runCaptureCommand(const char* const* argv, char* outBuf, size_t outSize,
                             volatile int* cancelFlag) {
    if (outBuf && outSize > 0) outBuf[0] = '\0';
#if defined(_WIN32)
    char cmdLine[4096];
    cmdLine[0] = '\0';
    for (int i = 0; argv[i]; i++) winAppendQuoted(cmdLine, sizeof(cmdLine), argv[i]);

    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE rd = NULL, wr = NULL;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError  = wr;
    si.hStdInput  = GetStdHandle(STD_INPUT_HANDLE);
    memset(&pi, 0, sizeof(pi));

    BOOL ok = CreateProcessA(NULL, cmdLine, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    CloseHandle(wr);
    if (!ok) { CloseHandle(rd); return -1; }

    size_t used = 0;
    char tmp[512];
    DWORD got = 0;
    while (ReadFile(rd, tmp, sizeof(tmp), &got, NULL) && got > 0) {
        if (cancelFlag && *cancelFlag) {
            TerminateProcess(pi.hProcess, 1);
            break;
        }
        if (outBuf && outSize > 1 && used + 1 < outSize) {
            size_t cp = got;
            if (cp > outSize - 1 - used) cp = outSize - 1 - used;
            memcpy(outBuf + used, tmp, cp);
            used += cp;
            outBuf[used] = '\0';
        }
    }
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (int)exitCode;
#else
    int fds[2];
    if (pipe(fds) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]); close(fds[1]);
        return -1;
    }
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], STDOUT_FILENO);
        dup2(fds[1], STDERR_FILENO);
        close(fds[1]);
        execvp(argv[0], (char* const*)argv);
        _exit(127);
    }
    close(fds[1]);

    size_t used = 0;
    char tmp[512];
    int flags = fcntl(fds[0], F_GETFL, 0);
    if (flags >= 0) fcntl(fds[0], F_SETFL, flags | O_NONBLOCK);

    for (;;) {
        if (cancelFlag && *cancelFlag) {
            kill(pid, SIGTERM);
            break;
        }
        ssize_t n = read(fds[0], tmp, sizeof(tmp));
        if (n > 0) {
            if (outBuf && outSize > 1 && used + 1 < outSize) {
                size_t cp = (size_t)n;
                if (cp > outSize - 1 - used) cp = outSize - 1 - used;
                memcpy(outBuf + used, tmp, cp);
                used += cp;
                outBuf[used] = '\0';
            }
        } else if (n == 0) {
            break;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            SDL_Delay(20);
        } else {
            break;
        }
    }
    close(fds[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
#endif
}

/* ---------------------------------------------------------------------------
 * Metadata / playlist / cache scanning
 * ------------------------------------------------------------------------- */
static void loadMetaForEntry(const char* metaPath, YTEntry* e) {
    FILE* f = fopen(metaPath, "r");
    if (!f) return;
    char line[640];
    while (fgets(line, sizeof(line), f)) {
        yt_strip_crlf(line);
        if (strncmp(line, "title=", 6) == 0) {
            strncpy(e->title, line + 6, sizeof(e->title) - 1);
        } else if (strncmp(line, "uploader=", 9) == 0) {
            strncpy(e->uploader, line + 9, sizeof(e->uploader) - 1);
        } else if (strncmp(line, "url=", 4) == 0) {
            strncpy(e->url, line + 4, sizeof(e->url) - 1);
        } else if (strncmp(line, "duration=", 9) == 0) {
            e->durationSec = atoi(line + 9);
        } else if (strncmp(line, "zero_id=", 8) == 0) {
            int z = (int)strtol(line + 8, NULL, 16);
            if (z > 0) e->zeroId = z;
        } else if (strncmp(line, "step_source=", 12) == 0) {
            int s = atoi(line + 12);
            if (s >= 1 && s <= YT_STEP_SOURCE_COUNT) e->defaultSource = (YTStepSource)(s - 1);
        }
    }
    fclose(f);
}

static void saveMetaFile(const char* dir, const char* videoId, const char* url,
                         const char* title, const char* uploader, int durationSec,
                         int zeroId, YTStepSource source) {
    char path[640];
    snprintf(path, sizeof(path), "%s/meta.txt", dir);
    FILE* f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "id=%s\n", videoId);
    fprintf(f, "url=%s\n", url);
    fprintf(f, "title=%s\n", title);
    fprintf(f, "uploader=%s\n", uploader);
    fprintf(f, "duration=%d\n", durationSec);
    if (zeroId > 0) fprintf(f, "zero_id=%X\n", (unsigned)zeroId);
    fprintf(f, "step_source=%d\n", (int)source + 1);
    fclose(f);
}

static int findEntryById(const char* videoId) {
    if (!videoId || !*videoId) return -1;
    for (int i = 0; i < g_entryCount; i++) {
        if (g_entries[i].videoId[0] && strcmp(g_entries[i].videoId, videoId) == 0)
            return i;
    }
    return -1;
}

static void refreshEntryFlags(YTEntry* e) {
    char path[512];
    e->cached = false;
    e->hasLocalStep = false;
    if (e->videoId[0]) {
        snprintf(path, sizeof(path), "%s/YOUTUBE/cache/%s/audio.wav",
                 g_game.currentDirectory, e->videoId);
        e->cached = yt_file_exists(path);
        if (!e->cached) {
            snprintf(path, sizeof(path), "%s/YOUTUBE/cache/%s/video.mp4",
                     g_game.currentDirectory, e->videoId);
            e->cached = yt_file_exists(path);
        }
    }
    e->hasLocalStep = YTSteps_FindLocalFile(g_game.currentDirectory, e->videoId,
                                            e->title, e->stepPath, path, sizeof(path));
}

void YT_RefreshList(void) {
    yt_ensure_dirs();
    g_entryCount = 0;
    memset(g_entries, 0, sizeof(g_entries));

    /* 1. Read YOUTUBE/playlist.txt */
    char plPath[512];
    snprintf(plPath, sizeof(plPath), "%s/YOUTUBE/playlist.txt", g_game.currentDirectory);
    FILE* f = fopen(plPath, "r");
    if (f) {
        char line[1024];
        while (fgets(line, sizeof(line), f) && g_entryCount < YT_MAX_ENTRIES) {
            yt_strip_crlf(line);
            yt_trim(line);
            if (!line[0] || line[0] == '#') continue;

            YTEntry e;
            memset(&e, 0, sizeof(e));
            e.defaultSource = YT_STEP_AUTO_BEST;
            e.fromPlaylist = true;

            char* fields[4] = {0};
            int nf = 0;
            char* cur = line;
            while (cur && nf < 4) {
                char* bar = strchr(cur, '|');
                if (bar) { *bar = '\0'; fields[nf++] = cur; cur = bar + 1; }
                else { fields[nf++] = cur; cur = NULL; }
            }
            for (int k = 0; k < nf; k++) yt_trim(fields[k]);
            if (!fields[0] || !fields[0][0]) continue;

            strncpy(e.url, fields[0], sizeof(e.url) - 1);
            YT_ExtractVideoId(fields[0], e.videoId);
            if (nf >= 2 && fields[1][0]) strncpy(e.title, fields[1], sizeof(e.title) - 1);
            else if (e.videoId[0]) strncpy(e.title, e.videoId, sizeof(e.title) - 1);
            else strncpy(e.title, fields[0], sizeof(e.title) - 1);

            if (nf >= 3 && fields[2][0]) {
                int s = atoi(fields[2]);
                if (s >= 1 && s <= YT_STEP_SOURCE_COUNT)
                    e.defaultSource = (YTStepSource)(s - 1);
            }
            if (nf >= 4 && fields[3][0]) {
                /* Either hex Zero song ID (e.g. 505 / 0xC03) or local step file path */
                const char* f4 = fields[3];
                bool looksHex = (strchr(f4, '.') == NULL && strchr(f4, '/') == NULL && strchr(f4, '\\') == NULL);
                if (looksHex) {
                    int zid = (int)strtol(f4, NULL, 16);
                    if (zid > 0) e.zeroId = zid;
                } else {
                    strncpy(e.stepPath, f4, sizeof(e.stepPath) - 1);
                }
            }

            if (e.videoId[0]) {
                char metaPath[512];
                snprintf(metaPath, sizeof(metaPath), "%s/YOUTUBE/cache/%s/meta.txt",
                         g_game.currentDirectory, e.videoId);
                YTEntry meta;
                memset(&meta, 0, sizeof(meta));
                loadMetaForEntry(metaPath, &meta);
                if (nf < 2 || !fields[1][0]) {
                    if (meta.title[0]) strncpy(e.title, meta.title, sizeof(e.title) - 1);
                }
                if (meta.uploader[0]) strncpy(e.uploader, meta.uploader, sizeof(e.uploader) - 1);
                if (meta.durationSec > 0) e.durationSec = meta.durationSec;
                if (e.zeroId <= 0 && meta.zeroId > 0) e.zeroId = meta.zeroId;
            }
            refreshEntryFlags(&e);
            g_entries[g_entryCount++] = e;
        }
        fclose(f);
    }

    /* 2. Scan YOUTUBE/cache/<id>/ for cached entries not already in playlist */
    char cacheDir[512];
    snprintf(cacheDir, sizeof(cacheDir), "%s/YOUTUBE/cache", g_game.currentDirectory);
#if defined(_WIN32)
    char pattern[512];
    snprintf(pattern, sizeof(pattern), "%s/*", cacheDir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (!YT_IsValidVideoId(fd.cFileName)) continue;
            if (findEntryById(fd.cFileName) >= 0) continue;
            if (g_entryCount >= YT_MAX_ENTRIES) break;
            YTEntry e;
            memset(&e, 0, sizeof(e));
            e.defaultSource = YT_STEP_AUTO_BEST;
            strncpy(e.videoId, fd.cFileName, sizeof(e.videoId) - 1);
            snprintf(e.url, sizeof(e.url), "https://www.youtube.com/watch?v=%s", e.videoId);
            strncpy(e.title, e.videoId, sizeof(e.title) - 1);
            char metaPath[512];
            snprintf(metaPath, sizeof(metaPath), "%s/%s/meta.txt", cacheDir, e.videoId);
            loadMetaForEntry(metaPath, &e);
            refreshEntryFlags(&e);
            if (e.cached) g_entries[g_entryCount++] = e;
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
#else
    DIR* d = opendir(cacheDir);
    if (d) {
        struct dirent* ent;
        while ((ent = readdir(d)) != NULL && g_entryCount < YT_MAX_ENTRIES) {
            if (!YT_IsValidVideoId(ent->d_name)) continue;
            if (findEntryById(ent->d_name) >= 0) continue;
            YTEntry e;
            memset(&e, 0, sizeof(e));
            e.defaultSource = YT_STEP_AUTO_BEST;
            strncpy(e.videoId, ent->d_name, sizeof(e.videoId) - 1);
            snprintf(e.url, sizeof(e.url), "https://www.youtube.com/watch?v=%s", e.videoId);
            strncpy(e.title, e.videoId, sizeof(e.title) - 1);
            char metaPath[640];
            snprintf(metaPath, sizeof(metaPath), "%s/%s/meta.txt", cacheDir, e.videoId);
            loadMetaForEntry(metaPath, &e);
            refreshEntryFlags(&e);
            if (e.cached) g_entries[g_entryCount++] = e;
        }
        closedir(d);
    }
#endif

    if (g_listSel >= g_entryCount) g_listSel = g_entryCount > 0 ? g_entryCount - 1 : 0;
    if (g_listSel < 0) g_listSel = 0;
}

/* ---------------------------------------------------------------------------
 * SongDB bootstrap (allows YouTube gameplay without original arcade assets)
 * ------------------------------------------------------------------------- */
void YT_EnsureSongDB(void) {
    static const char* const k_need[6] = {
        "PRACTICE", "NORMAL", "HARD", "CRAZY", "DOUBLE", "NIGHTMARE"
    };
    for (int i = 0; i < 6; i++) {
        if (Song_FindMode(&g_game.songDB, k_need[i]) < 0 && g_game.songDB.modeCount < MAX_MODES) {
            SongMode* m = &g_game.songDB.modes[g_game.songDB.modeCount++];
            memset(m, 0, sizeof(*m));
            strncpy(m->name, k_need[i], sizeof(m->name) - 1);
        }
    }
}

/* ---------------------------------------------------------------------------
 * Background download & step resolution worker
 * ------------------------------------------------------------------------- */
static void setLoadStatus(const char* msg) {
    SDL_LockMutex(g_loadMutex);
    strncpy(g_loadStatus, msg, sizeof(g_loadStatus) - 1);
    g_loadStatus[sizeof(g_loadStatus) - 1] = '\0';
    SDL_UnlockMutex(g_loadMutex);
}

static void finishLoadFail(const char* err) {
    SDL_LockMutex(g_loadMutex);
    strncpy(g_loadError, err, sizeof(g_loadError) - 1);
    g_loadError[sizeof(g_loadError) - 1] = '\0';
    g_loadOk = false;
    g_loadDone = true;
    SDL_UnlockMutex(g_loadMutex);
}

static int SDLCALL ytLoadWorker(void* userdata) {
    YTLoadRequest* req = (YTLoadRequest*)userdata;
    char videoId[YT_ID_LEN];
    char url[YT_URL_MAX + 32];
    char title[160] = "";
    char uploader[96] = "";
    int durationSec = 0;
    char outBuf[4096];

    videoId[0] = '\0';
    YT_ExtractVideoId(req->input, videoId);
    if (videoId[0]) {
        snprintf(url, sizeof(url), "https://www.youtube.com/watch?v=%s", videoId);
    } else if (strncmp(req->input, "http://", 7) == 0 || strncmp(req->input, "https://", 8) == 0) {
        strncpy(url, req->input, sizeof(url) - 1);
        url[sizeof(url) - 1] = '\0';
    } else if (isSafeSearchOrUrl(req->input)) {
        snprintf(url, sizeof(url), "ytsearch1:%s", req->input);
    } else {
        finishLoadFail("Invalid YouTube URL, video ID, or search query.");
        free(req);
        return 0;
    }

    if (g_loadCancel) { finishLoadFail("Cancelled."); free(req); return 0; }

    /* If we don't have a valid cached ID yet, fetch ID via yt-dlp */
    if (!videoId[0]) {
        if (!YT_HasYtDlp()) {
            finishLoadFail("yt-dlp not found. Install yt-dlp & ffmpeg (or put in YOUTUBE/tools/).");
            free(req);
            return 0;
        }
        setLoadStatus("Resolving YouTube video ID...");
        const char* argvId[] = { g_ytDlpPath, "--no-playlist", "--print", "id", "--", url, NULL };
        if (runCaptureCommand(argvId, outBuf, sizeof(outBuf), &g_loadCancel) != 0) {
            finishLoadFail("yt-dlp failed to resolve YouTube URL/query.");
            free(req);
            return 0;
        }
        char* firstLine = strtok(outBuf, "\r\n");
        if (firstLine) {
            yt_trim(firstLine);
            if (YT_IsValidVideoId(firstLine))
                strncpy(videoId, firstLine, sizeof(videoId) - 1);
        }
        if (!videoId[0]) {
            finishLoadFail("Could not extract a valid 11-char YouTube video ID.");
            free(req);
            return 0;
        }
        snprintf(url, sizeof(url), "https://www.youtube.com/watch?v=%s", videoId);
    }

    char cacheDir[512], videoPath[640], audioPath[640], metaPath[640];
    snprintf(cacheDir, sizeof(cacheDir), "%s/YOUTUBE/cache/%s", g_game.currentDirectory, videoId);
    yt_mkdir(cacheDir);
    snprintf(videoPath, sizeof(videoPath), "%s/video.mp4", cacheDir);
    snprintf(audioPath, sizeof(audioPath), "%s/audio.wav", cacheDir);
    snprintf(metaPath, sizeof(metaPath), "%s/meta.txt", cacheDir);

    /* Load existing metadata if cached */
    YTEntry existing;
    memset(&existing, 0, sizeof(existing));
    loadMetaForEntry(metaPath, &existing);
    if (existing.title[0]) strncpy(title, existing.title, sizeof(title) - 1);
    if (existing.uploader[0]) strncpy(uploader, existing.uploader, sizeof(uploader) - 1);
    durationSec = existing.durationSec;

    bool haveAudio = yt_file_exists(audioPath);
    bool haveVideo = yt_file_exists(videoPath);

    /* Download metadata + video if missing */
    if (!haveVideo) {
        if (!YT_HasYtDlp()) {
            if (!haveAudio) {
                finishLoadFail("yt-dlp not found. Install yt-dlp & ffmpeg (or place in YOUTUBE/tools/).");
                free(req);
                return 0;
            }
        } else {
            if (!title[0]) {
                setLoadStatus("Fetching video metadata...");
                const char* argvMeta[] = {
                    g_ytDlpPath, "--no-playlist", "--skip-download",
                    "--print", "%(title)s\n%(uploader)s\n%(duration)s",
                    "--", url, NULL
                };
                if (runCaptureCommand(argvMeta, outBuf, sizeof(outBuf), &g_loadCancel) == 0) {
                    char* ln = strtok(outBuf, "\r\n");
                    if (ln) { yt_trim(ln); strncpy(title, ln, sizeof(title) - 1); }
                    ln = strtok(NULL, "\r\n");
                    if (ln) { yt_trim(ln); strncpy(uploader, ln, sizeof(uploader) - 1); }
                    ln = strtok(NULL, "\r\n");
                    if (ln) durationSec = atoi(ln);
                }
            }
            if (g_loadCancel) { finishLoadFail("Cancelled."); free(req); return 0; }

            if (!haveVideo) {
                setLoadStatus("Downloading video (yt-dlp, <=480p MP4)...");
                const char* argvDl[] = {
                    g_ytDlpPath, "--no-playlist",
                    "-f", "bv*[height<=480][ext=mp4]+ba[ext=m4a]/b[height<=480][ext=mp4]/b[height<=720][ext=mp4]/b[height<=720]/b",
                    "--merge-output-format", "mp4",
                    "-o", videoPath,
                    "--", url, NULL
                };
                if (runCaptureCommand(argvDl, outBuf, sizeof(outBuf), &g_loadCancel) != 0 ||
                    !yt_file_exists(videoPath)) {
                    finishLoadFail(g_loadCancel ? "Cancelled." : "yt-dlp failed to download video.");
                    free(req);
                    return 0;
                }
                haveVideo = true;
            }
        }
    }

    if (g_loadCancel) { finishLoadFail("Cancelled."); free(req); return 0; }

    /* Extract 44.1 kHz stereo PCM WAV for sample-accurate audio clock & DSP auto-charter */
    if (!haveAudio) {
        if (!YT_HasFfmpeg()) {
            finishLoadFail("ffmpeg not found. Install ffmpeg (or place in YOUTUBE/tools/).");
            free(req);
            return 0;
        }
        setLoadStatus("Extracting audio (44.1 kHz WAV)...");
        const char* argvAud[] = {
            g_ffmpegPath, "-y", "-nostdin", "-loglevel", "error",
            "-i", videoPath,
            "-vn", "-ac", "2", "-ar", "44100", "-sample_fmt", "s16",
            audioPath, NULL
        };
        if (runCaptureCommand(argvAud, outBuf, sizeof(outBuf), &g_loadCancel) != 0 ||
            !yt_file_exists(audioPath)) {
            finishLoadFail(g_loadCancel ? "Cancelled." : "ffmpeg failed to extract audio WAV.");
            free(req);
            return 0;
        }
        haveAudio = true;
    }

    if (!title[0]) strncpy(title, videoId, sizeof(title) - 1);
    saveMetaFile(cacheDir, videoId, url, title, uploader, durationSec,
                 req->explicitZeroId > 0 ? req->explicitZeroId : existing.zeroId,
                 req->source);

    if (g_loadCancel) { finishLoadFail("Cancelled."); free(req); return 0; }

    /* Resolve steps using the chosen source (1..4, default 1 = AUTO_BEST) */
    setLoadStatus("Loading/generating step chart...");
    StepSong song;
    YTStepResult sres;
    int zeroIdHint = req->explicitZeroId > 0 ? req->explicitZeroId : existing.zeroId;
    if (!YTSteps_Resolve(g_game.currentDirectory, videoId, title, audioPath,
                         req->explicitStepPath, zeroIdHint, req->source,
                         &song, &sres)) {
        finishLoadFail(sres.detail[0] ? sres.detail : "Failed to load/generate steps.");
        free(req);
        return 0;
    }

    if (g_loadCancel) {
        Step_FreeSong(&song);
        finishLoadFail("Cancelled.");
        free(req);
        return 0;
    }

    SDL_LockMutex(g_loadMutex);
    Step_FreeSong(&g_loadedSong);
    g_loadedSong = song;
    g_loadedStepRes = sres;
    strncpy(g_loadedVideoId, videoId, sizeof(g_loadedVideoId) - 1);
    strncpy(g_loadedTitle, title, sizeof(g_loadedTitle) - 1);
    strncpy(g_loadedAudioPath, audioPath, sizeof(g_loadedAudioPath) - 1);
    strncpy(g_loadedVideoPath, haveVideo ? videoPath : "", sizeof(g_loadedVideoPath) - 1);
    strncpy(g_loadedModeName, req->modeName, sizeof(g_loadedModeName) - 1);
    g_loadOk = true;
    g_loadDone = true;
    SDL_UnlockMutex(g_loadMutex);

    free(req);
    return 0;
}

/* ---------------------------------------------------------------------------
 * Public API: start / cancel / poll
 * ------------------------------------------------------------------------- */
void YT_Init(void) {
    if (!g_loadMutex) g_loadMutex = SDL_CreateMutex();
    if (!g_vid.mu) {
        g_vid.mu = SDL_CreateMutex();
        g_vid.notEmpty = SDL_CreateCond();
        g_vid.notFull  = SDL_CreateCond();
        for (int i = 0; i < YT_RING_FRAMES; i++)
            g_vid.slots[i].data = (uint8_t*)malloc(YT_FRAME_BYTES);
        g_vid.displayBuf = (uint8_t*)malloc(YT_FRAME_BYTES);
#if !defined(_WIN32)
        g_vid.stdoutFd = -1;
#endif
    }
    yt_ensure_dirs();
    detectTools();
    YT_RefreshList();
}

void YT_Shutdown(void) {
    YT_CancelLoad();
    if (g_loadThread) {
        SDL_WaitThread(g_loadThread, NULL);
        g_loadThread = NULL;
    }
    YT_VideoClose();
    Step_FreeSong(&g_loadedSong);
    Step_FreeSong(&g_sessionSong);
    for (int i = 0; i < YT_RING_FRAMES; i++) {
        free(g_vid.slots[i].data);
        g_vid.slots[i].data = NULL;
    }
    free(g_vid.displayBuf);
    g_vid.displayBuf = NULL;
    if (g_vid.notEmpty) { SDL_DestroyCond(g_vid.notEmpty); g_vid.notEmpty = NULL; }
    if (g_vid.notFull)  { SDL_DestroyCond(g_vid.notFull);  g_vid.notFull = NULL; }
    if (g_vid.mu)       { SDL_DestroyMutex(g_vid.mu);      g_vid.mu = NULL; }
    if (g_loadMutex)    { SDL_DestroyMutex(g_loadMutex);   g_loadMutex = NULL; }
}

bool YT_StartUrl(const char* urlOrId, const char* modeName, YTStepSource source,
                 const char* explicitStepPath, int explicitZeroId) {
    if (!urlOrId || !*urlOrId) return false;
    YT_Init();
    if (g_isLoading) {
        strncpy(g_uiMessage, "Already loading a video. Press ESC to cancel.", sizeof(g_uiMessage) - 1);
        g_uiIsError = true;
        return false;
    }
    if (g_loadThread) {
        SDL_WaitThread(g_loadThread, NULL);
        g_loadThread = NULL;
    }

    YTLoadRequest* req = (YTLoadRequest*)calloc(1, sizeof(YTLoadRequest));
    if (!req) return false;
    strncpy(req->input, urlOrId, sizeof(req->input) - 1);
    if (modeName && *modeName) strncpy(req->modeName, modeName, sizeof(req->modeName) - 1);
    else strncpy(req->modeName, k_modeNames[g_selMode], sizeof(req->modeName) - 1);
    if (explicitStepPath && *explicitStepPath)
        strncpy(req->explicitStepPath, explicitStepPath, sizeof(req->explicitStepPath) - 1);
    req->explicitZeroId = explicitZeroId;
    req->source = (source >= 0 && source < YT_STEP_SOURCE_COUNT) ? source : YT_STEP_AUTO_BEST;

    SDL_LockMutex(g_loadMutex);
    g_loadCancel = 0;
    g_isLoading = true;
    g_loadDone = false;
    g_loadOk = false;
    g_loadError[0] = '\0';
    strncpy(g_loadStatus, "Starting...", sizeof(g_loadStatus) - 1);
    SDL_UnlockMutex(g_loadMutex);

    g_uiMessage[0] = '\0';
    g_uiIsError = false;
    g_loadThread = SDL_CreateThread(ytLoadWorker, "yt_loader", req);
    if (!g_loadThread) {
        free(req);
        g_isLoading = false;
        strncpy(g_uiMessage, "Failed to create loader thread.", sizeof(g_uiMessage) - 1);
        g_uiIsError = true;
        return false;
    }
    return true;
}

void YT_CancelLoad(void) {
    if (!g_isLoading) return;
    g_loadCancel = 1;
    setLoadStatus("Cancelling...");
}

bool YT_IsLoading(void) { return g_isLoading; }

void YT_PollLoader(void) {
    if (!g_isLoading || !g_loadMutex) return;
    SDL_LockMutex(g_loadMutex);
    bool done = g_loadDone;
    bool ok = g_loadOk;
    SDL_UnlockMutex(g_loadMutex);
    if (!done) return;

    if (g_loadThread) {
        SDL_WaitThread(g_loadThread, NULL);
        g_loadThread = NULL;
    }
    g_isLoading = false;

    if (!ok) {
        strncpy(g_uiMessage, g_loadError, sizeof(g_uiMessage) - 1);
        g_uiIsError = true;
        Log_Print("YT: load failed: %s\n", g_loadError);
        return;
    }

    /* Transition straight into gameplay with the loaded YouTube video, audio & steps! */
    YT_RefreshList();
    YT_EnsureSongDB();
    Movie_Close();
    BGM_Stop();
    YT_VideoClose();
    Resource_ClearBGA();

    Step_FreeSong(&g_sessionSong);
    g_sessionSong = g_loadedSong;
    memset(&g_loadedSong, 0, sizeof(g_loadedSong));
    g_sessionSongPending = true;
    g_sessionActive = true;
    g_sessionStepRes = g_loadedStepRes;
    strncpy(g_sessionVideoId, g_loadedVideoId, sizeof(g_sessionVideoId) - 1);
    strncpy(g_sessionTitle, g_loadedTitle, sizeof(g_sessionTitle) - 1);
    snprintf(g_sessionBadge, sizeof(g_sessionBadge), "[%s %.0f BPM]",
             g_sessionStepRes.format[0] ? g_sessionStepRes.format : "STEPS",
             g_sessionStepRes.detectedBpm);

    int mi = Song_FindMode(&g_game.songDB, g_loadedModeName);
    if (mi < 0) mi = Song_FindMode(&g_game.songDB, "HARD");
    if (mi < 0) mi = 0;
    g_game.selectedModeIndex = mi;
    g_game.selectedModeIndexP2 = -1;
    g_game.selectedSongIndex = 0;
    g_game.activePlayerMask = 0x1;
    g_game.isBattleMode = false;
    g_game.isVSL = false;
    g_game.bgaLoop = false;

    bool audOk = BGM_LoadWAV(g_loadedAudioPath);
    if (g_loadedVideoPath[0] && YT_HasFfmpeg()) {
        YT_VideoOpen(g_loadedVideoPath);
    }

    g_menuActive = false;
    g_game.state = STATE_GAMEPLAY;
    g_game.stateFrame = 0;
    g_game.bgaFrame = 0;
    Render_SetGlobalColor(0, 0, 0, 0);
    Gameplay_Start(0);
    if (audOk) BGM_Play(false);

    Log_Print("YT: playing '%s' (%s) step=%s (%s) mode=%s audio=%d video=%d\n",
              g_sessionTitle, g_sessionVideoId, g_sessionStepRes.format,
              g_sessionStepRes.detail, g_loadedModeName, (int)audOk, (int)YT_VideoIsOpen());
}

bool YT_IsSessionActive(void) { return g_sessionActive; }

void YT_EndSession(void) {
    YT_VideoClose();
    g_sessionActive = false;
    g_sessionSongPending = false;
    Step_FreeSong(&g_sessionSong);
}

bool YT_TakeLoadedSong(StepSong* outSong) {
    if (!g_sessionActive || !g_sessionSongPending || !outSong) return false;
    *outSong = g_sessionSong;
    memset(&g_sessionSong, 0, sizeof(g_sessionSong));
    g_sessionSongPending = false;
    return true;
}

const char* YT_GetSessionTitle(void) { return g_sessionTitle; }
const char* YT_GetSessionStepBadge(void) { return g_sessionBadge; }
const char* YT_GetSessionVideoId(void) { return g_sessionVideoId; }
const YTStepResult* YT_GetSessionStepResult(void) { return &g_sessionStepRes; }

/* ---------------------------------------------------------------------------
 * Video decoder (ffmpeg raw RGB24 pipe -> ring buffer -> GL texture)
 * ------------------------------------------------------------------------- */
static bool readExactPipe(uint8_t* dst, size_t n) {
    size_t got = 0;
    while (got < n) {
        if (g_vid.stopReq) return false;
#if defined(_WIN32)
        DWORD r = 0;
        if (!ReadFile(g_vid.stdoutRead, dst + got, (DWORD)(n - got), &r, NULL) || r == 0)
            return false;
        got += (size_t)r;
#else
        ssize_t r = read(g_vid.stdoutFd, dst + got, n - got);
        if (r > 0) got += (size_t)r;
        else if (r == 0) return false;
        else if (errno == EINTR) continue;
        else return false;
#endif
    }
    return true;
}

static int SDLCALL ytVideoThread(void* unused) {
    (void)unused;
    int64_t fidx = 0;
    uint8_t* tmp = (uint8_t*)malloc(YT_FRAME_BYTES);
    if (!tmp) return 0;

    while (!g_vid.stopReq) {
        if (!readExactPipe(tmp, YT_FRAME_BYTES)) break;
        SDL_LockMutex(g_vid.mu);
        while (g_vid.count == YT_RING_FRAMES && !g_vid.stopReq)
            SDL_CondWait(g_vid.notFull, g_vid.mu);
        if (g_vid.stopReq) {
            SDL_UnlockMutex(g_vid.mu);
            break;
        }
        YTVidSlot* s = &g_vid.slots[g_vid.head];
        memcpy(s->data, tmp, YT_FRAME_BYTES);
        s->frameIdx = fidx++;
        s->valid = true;
        g_vid.head = (g_vid.head + 1) % YT_RING_FRAMES;
        g_vid.count++;
        SDL_CondSignal(g_vid.notEmpty);
        SDL_UnlockMutex(g_vid.mu);
    }

    free(tmp);
    SDL_LockMutex(g_vid.mu);
    g_vid.eof = true;
    SDL_CondBroadcast(g_vid.notEmpty);
    SDL_UnlockMutex(g_vid.mu);
    return 0;
}

bool YT_VideoOpen(const char* mp4Path) {
    YT_VideoClose();
    if (!mp4Path || !*mp4Path || !YT_HasFfmpeg() || !yt_file_exists(mp4Path))
        return false;
    if (!g_vid.mu || !g_vid.displayBuf) return false;

    char vf[160];
    snprintf(vf, sizeof(vf),
             "scale=%d:%d:force_original_aspect_ratio=decrease,pad=%d:%d:(ow-iw)/2:(oh-ih)/2",
             YT_VIDEO_W, YT_VIDEO_H, YT_VIDEO_W, YT_VIDEO_H);
    char fpsStr[16];
    snprintf(fpsStr, sizeof(fpsStr), "%.0f", YT_VIDEO_FPS);

    const char* argv[] = {
        g_ffmpegPath, "-nostdin", "-loglevel", "error",
        "-i", mp4Path,
        "-vf", vf,
        "-r", fpsStr,
        "-f", "rawvideo", "-pix_fmt", "rgb24",
        "-", NULL
    };

#if defined(_WIN32)
    char cmdLine[4096];
    cmdLine[0] = '\0';
    for (int i = 0; argv[i]; i++) winAppendQuoted(cmdLine, sizeof(cmdLine), argv[i]);
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rd = NULL, wr = NULL;
    if (!CreatePipe(&rd, &wr, &sa, 1024 * 1024)) return false;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError  = GetStdHandle(STD_ERROR_HANDLE);
    si.hStdInput  = GetStdHandle(STD_INPUT_HANDLE);
    memset(&pi, 0, sizeof(pi));
    if (!CreateProcessA(NULL, cmdLine, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        CloseHandle(rd); CloseHandle(wr);
        return false;
    }
    CloseHandle(wr);
    CloseHandle(pi.hThread);
    g_vid.proc = pi.hProcess;
    g_vid.stdoutRead = rd;
#else
    int fds[2];
    if (pipe(fds) != 0) return false;
    pid_t pid = fork();
    if (pid < 0) { close(fds[0]); close(fds[1]); return false; }
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], STDOUT_FILENO);
        close(fds[1]);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, STDERR_FILENO); close(dn); }
        execvp(argv[0], (char* const*)argv);
        _exit(127);
    }
    close(fds[1]);
    g_vid.pid = pid;
    g_vid.stdoutFd = fds[0];
#endif

    g_vid.stopReq = 0;
    g_vid.eof = false;
    g_vid.hasFrame = false;
    g_vid.dirty = false;
    g_vid.displayedIdx = -1;
    g_vid.head = g_vid.tail = g_vid.count = 0;
    for (int i = 0; i < YT_RING_FRAMES; i++) g_vid.slots[i].valid = false;
    strncpy(g_vid.path, mp4Path, sizeof(g_vid.path) - 1);
    g_vid.open = true;

    g_vid.thread = SDL_CreateThread(ytVideoThread, "yt_video", NULL);
    if (!g_vid.thread) {
        YT_VideoClose();
        return false;
    }
    Log_Print("YT: video decoder opened '%s'\n", mp4Path);
    return true;
}

void YT_VideoClose(void) {
    if (!g_vid.open && !g_vid.thread) return;
    g_vid.stopReq = 1;
    if (g_vid.mu) {
        SDL_LockMutex(g_vid.mu);
        SDL_CondBroadcast(g_vid.notFull);
        SDL_CondBroadcast(g_vid.notEmpty);
        SDL_UnlockMutex(g_vid.mu);
    }
#if defined(_WIN32)
    if (g_vid.proc) { TerminateProcess(g_vid.proc, 0); }
    if (g_vid.stdoutRead) { CloseHandle(g_vid.stdoutRead); g_vid.stdoutRead = NULL; }
#else
    if (g_vid.pid > 0) { kill(g_vid.pid, SIGTERM); }
    if (g_vid.stdoutFd >= 0) { close(g_vid.stdoutFd); g_vid.stdoutFd = -1; }
#endif
    if (g_vid.thread) {
        SDL_WaitThread(g_vid.thread, NULL);
        g_vid.thread = NULL;
    }
#if defined(_WIN32)
    if (g_vid.proc) { WaitForSingleObject(g_vid.proc, 2000); CloseHandle(g_vid.proc); g_vid.proc = NULL; }
#else
    if (g_vid.pid > 0) { int st = 0; waitpid(g_vid.pid, &st, 0); g_vid.pid = 0; }
#endif
    g_vid.open = false;
    g_vid.hasFrame = false;
    g_vid.dirty = false;
    g_vid.displayedIdx = -1;
}

bool YT_VideoIsOpen(void) { return g_vid.open; }

void YT_VideoUpdate(double songTimeSec) {
    if (!g_vid.open || !g_vid.mu) return;
    if (songTimeSec < 0.0) songTimeSec = 0.0;
    int64_t targetIdx = (int64_t)(songTimeSec * YT_VIDEO_FPS);

    SDL_LockMutex(g_vid.mu);
    while (g_vid.count > 0) {
        YTVidSlot* s = &g_vid.slots[g_vid.tail];
        if (!s->valid) break;
        /* Always grab frame 0 immediately; thereafter advance to match audio clock */
        if (g_vid.displayedIdx >= 0 && s->frameIdx > targetIdx) break;
        memcpy(g_vid.displayBuf, s->data, YT_FRAME_BYTES);
        g_vid.displayedIdx = s->frameIdx;
        g_vid.hasFrame = true;
        g_vid.dirty = true;
        s->valid = false;
        g_vid.tail = (g_vid.tail + 1) % YT_RING_FRAMES;
        g_vid.count--;
        SDL_CondSignal(g_vid.notFull);
    }
    SDL_UnlockMutex(g_vid.mu);
}

void YT_VideoRender(void) {
    if (!g_vid.open || !g_vid.hasFrame || !g_vid.displayBuf) return;
    if (!g_vid.tex) glGenTextures(1, &g_vid.tex);
    glBindTexture(GL_TEXTURE_2D, g_vid.tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (g_vid.dirty) {
        static bool texAllocated = false;
        static GLuint allocTexId = 0;
        if (!texAllocated || allocTexId != g_vid.tex) {
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, YT_VIDEO_W, YT_VIDEO_H, 0,
                         GL_RGB, GL_UNSIGNED_BYTE, g_vid.displayBuf);
            texAllocated = true;
            allocTexId = g_vid.tex;
        } else {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, YT_VIDEO_W, YT_VIDEO_H,
                            GL_RGB, GL_UNSIGNED_BYTE, g_vid.displayBuf);
        }
        g_vid.dirty = false;
    }
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);

    GLboolean blend = glIsEnabled(GL_BLEND);
    glEnable(GL_TEXTURE_2D);
    glDisable(GL_BLEND);
    glColor4f(1, 1, 1, 1);
    glBegin(GL_QUADS);
    glTexCoord2f(0, 0); glVertex2f(0, 480);
    glTexCoord2f(1, 0); glVertex2f(640, 480);
    glTexCoord2f(1, 1); glVertex2f(640, 0);
    glTexCoord2f(0, 1); glVertex2f(0, 0);
    glEnd();
    /* Subtle dark scrim so arrows stay sharp over bright music videos */
    glDisable(GL_TEXTURE_2D);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glColor4f(0.0f, 0.0f, 0.0f, 0.35f);
    glBegin(GL_QUADS);
    glVertex2f(0, 0); glVertex2f(640, 0);
    glVertex2f(640, 480); glVertex2f(0, 480);
    glEnd();
    glColor4f(1, 1, 1, 1);
    if (!blend) glDisable(GL_BLEND);
}

/* ---------------------------------------------------------------------------
 * CLI launch helpers
 * ------------------------------------------------------------------------- */
void YT_SetCliLaunch(const char* urlOrId, const char* modeName, YTStepSource source) {
    if (!urlOrId || !*urlOrId) return;
    strncpy(g_cliUrl, urlOrId, sizeof(g_cliUrl) - 1);
    if (modeName && *modeName) strncpy(g_cliMode, modeName, sizeof(g_cliMode) - 1);
    else strncpy(g_cliMode, "HARD", sizeof(g_cliMode) - 1);
    g_cliSource = (source >= 0 && source < YT_STEP_SOURCE_COUNT) ? source : YT_STEP_AUTO_BEST;
    g_selSource = g_cliSource;
    g_cliPending = true;
}

bool YT_HasPendingCliLaunch(void) { return g_cliPending; }

void YT_RunPendingCliLaunch(void) {
    if (!g_cliPending) return;
    g_cliPending = false;
    YT_MenuEnter();
    strncpy(g_urlInput, g_cliUrl, sizeof(g_urlInput) - 1);
    g_urlCursor = (int)strlen(g_urlInput);
    YT_StartUrl(g_cliUrl, g_cliMode, g_cliSource, NULL, 0);
}

YTStepSource YT_GetDefaultStepSource(void) { return g_selSource; }
void YT_SetDefaultStepSource(YTStepSource src) {
    if (src >= 0 && src < YT_STEP_SOURCE_COUNT) g_selSource = src;
}

void YT_SetReturnState(int state) { g_returnState = state; }
int  YT_GetReturnState(void) { return g_returnState; }

/* ---------------------------------------------------------------------------
 * In-game YouTube Picker Menu (STATE_YOUTUBE_MENU)
 * ------------------------------------------------------------------------- */
void YT_MenuEnter(void) {
    YT_Init();
    YT_RefreshList();
    Movie_Close();
    BGM_Stop();
    YT_VideoClose();
    g_menuActive = true;
    g_focusRow = 0;
    g_uiMessage[0] = '\0';
    g_uiIsError = false;
    g_game.state = STATE_YOUTUBE_MENU;
    g_game.stateFrame = 0;
    Render_SetGlobalColor(0, 0, 0, 0);
    Log_Print("YT: entered menu (%d entries)\n", g_entryCount);
}

bool YT_MenuIsActive(void) { return g_menuActive && g_game.state == STATE_YOUTUBE_MENU; }
bool YT_MenuTextFocused(void) { return YT_MenuIsActive() && g_focusRow == 0 && !g_isLoading; }

static void launchSelectedEntry(void) {
    if (g_listSel < 0 || g_listSel >= g_entryCount) return;
    YTEntry* e = &g_entries[g_listSel];
    YT_StartUrl(e->url[0] ? e->url : e->videoId,
                k_modeNames[g_selMode], g_selSource,
                e->stepPath, e->zeroId);
}

bool YT_MenuKeyEvent(int ch, int vk, bool ctrl) {
    if (!YT_MenuIsActive()) return false;

    if (g_isLoading) {
        if (vk == VK_ESCAPE) {
            YT_CancelLoad();
            return true;
        }
        return true;
    }

    /* Ctrl+V clipboard paste into URL box */
    if (ctrl && (vk == 'V' || vk == 'v')) {
        char* clip = SDL_GetClipboardText();
        if (clip && clip[0]) {
            g_focusRow = 0;
            size_t len = strlen(g_urlInput);
            for (const char* p = clip; *p && len + 1 < sizeof(g_urlInput); p++) {
                unsigned char c = (unsigned char)*p;
                if (c >= 0x20 && c < 0x7f) {
                    if (g_urlCursor < (int)len)
                        memmove(g_urlInput + g_urlCursor + 1, g_urlInput + g_urlCursor, len - (size_t)g_urlCursor + 1);
                    else
                        g_urlInput[len + 1] = '\0';
                    g_urlInput[g_urlCursor++] = (char)c;
                    len++;
                }
            }
        }
        if (clip) SDL_free(clip);
        return true;
    }

    /* Ctrl+U clears URL box */
    if (ctrl && (vk == 'U' || vk == 'u') && g_focusRow == 0) {
        g_urlInput[0] = '\0';
        g_urlCursor = 0;
        return true;
    }

    /* Printable text input when URL box is focused */
    if (g_focusRow == 0 && ch >= 0x20 && ch < 0x7f && vk != VK_OEM_3) {
        size_t len = strlen(g_urlInput);
        if (len + 1 < sizeof(g_urlInput)) {
            memmove(g_urlInput + g_urlCursor + 1, g_urlInput + g_urlCursor, len - (size_t)g_urlCursor + 1);
            g_urlInput[g_urlCursor++] = (char)ch;
        }
        return true;
    }

    /* Direct 1..4 source shortcuts when NOT typing inside URL box */
    if (g_focusRow != 0 && ch >= '1' && ch <= '4') {
        g_selSource = (YTStepSource)(ch - '1');
        return true;
    }

    /* Quick hotkeys when NOT typing inside URL box */
    if (g_focusRow != 0 && (ch == 'r' || ch == 'R')) {
        YT_RefreshList();
        snprintf(g_uiMessage, sizeof(g_uiMessage), "Refreshed list (%d videos).", g_entryCount);
        g_uiIsError = false;
        return true;
    }
    if (g_focusRow != 0 && (ch == 'a' || ch == 'A')) {
        g_game.input.autoplay = !g_game.input.autoplay;
        return true;
    }

    switch (vk) {
    case VK_ESCAPE:
        g_menuActive = false;
        if (g_game.songDB.songCount > 0) {
            Game_ChangeState((GameState)g_returnState);
        } else {
            Game_ChangeState(STATE_LOGO_ENTER);
        }
        return true;
    case VK_TAB:
        g_focusRow = (g_focusRow + 1) % 4;
        return true;
    case VK_F8:
        g_game.input.autoplay = !g_game.input.autoplay;
        return true;
    case VK_BACK:
        if (g_focusRow == 0 && g_urlCursor > 0) {
            size_t len = strlen(g_urlInput);
            memmove(g_urlInput + g_urlCursor - 1, g_urlInput + g_urlCursor, len - (size_t)g_urlCursor + 1);
            g_urlCursor--;
        }
        return true;
    case VK_DELETE:
        if (g_focusRow == 0) {
            size_t len = strlen(g_urlInput);
            if ((size_t)g_urlCursor < len)
                memmove(g_urlInput + g_urlCursor, g_urlInput + g_urlCursor + 1, len - (size_t)g_urlCursor);
        }
        return true;
    case VK_HOME:
        if (g_focusRow == 0) g_urlCursor = 0;
        return true;
    case VK_END:
        if (g_focusRow == 0) g_urlCursor = (int)strlen(g_urlInput);
        return true;
    case VK_LEFT:
        if (g_focusRow == 0) {
            if (g_urlCursor > 0) g_urlCursor--;
        } else if (g_focusRow == 1) {
            g_selSource = (YTStepSource)(((int)g_selSource + YT_STEP_SOURCE_COUNT - 1) % YT_STEP_SOURCE_COUNT);
        } else if (g_focusRow == 2) {
            g_selMode = (g_selMode + 4) % 5;
        }
        return true;
    case VK_RIGHT:
        if (g_focusRow == 0) {
            int len = (int)strlen(g_urlInput);
            if (g_urlCursor < len) g_urlCursor++;
        } else if (g_focusRow == 1) {
            g_selSource = (YTStepSource)(((int)g_selSource + 1) % YT_STEP_SOURCE_COUNT);
        } else if (g_focusRow == 2) {
            g_selMode = (g_selMode + 1) % 5;
        }
        return true;
    case VK_UP:
        if (g_focusRow == 3 && g_listSel > 0) {
            g_listSel--;
            if (g_listSel < g_listScroll) g_listScroll = g_listSel;
            /* Sync default step source option to entry's hint when browsing */
            g_selSource = g_entries[g_listSel].defaultSource;
        } else if (g_focusRow > 0) {
            g_focusRow--;
        }
        return true;
    case VK_DOWN:
        if (g_focusRow < 3) {
            g_focusRow++;
        } else if (g_listSel + 1 < g_entryCount) {
            g_listSel++;
            if (g_listSel >= g_listScroll + 7) g_listScroll = g_listSel - 6;
            g_selSource = g_entries[g_listSel].defaultSource;
        }
        return true;
    case VK_RETURN:
        if (g_focusRow == 3 && g_entryCount > 0) {
            launchSelectedEntry();
        } else if (g_urlInput[0]) {
            YT_StartUrl(g_urlInput, k_modeNames[g_selMode], g_selSource, NULL, 0);
        } else if (g_entryCount > 0) {
            launchSelectedEntry();
        } else {
            strncpy(g_uiMessage, "Enter a YouTube URL/ID (or add entries to YOUTUBE/playlist.txt).",
                    sizeof(g_uiMessage) - 1);
            g_uiIsError = true;
        }
        return true;
    default:
        break;
    }
    return false;
}

void YT_MenuUpdate(float dt) {
    (void)dt;
    g_blinkTick++;
    YT_PollLoader();
}

void YT_MenuRender(void) {
    Font_Init();
    glDisable(GL_TEXTURE_2D);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    /* Background */
    Render_Rect(0, 0, 640, 480, 12, 16, 28, 255);
    Render_Rect(0, 0, 640, 44, 24, 18, 42, 255);
    Render_Rect(0, 43, 640, 2, 235, 55, 75, 255);

    Font_DrawString(16, 12, "YOUTUBE IT UP : ZERO", 1.0f, 0.9f, 0.3f, 1.0f);

    /* Tool status indicators */
    Font_DrawString(410, 12,
                    YT_HasYtDlp() ? "yt-dlp:OK" : "yt-dlp:NO",
                    YT_HasYtDlp() ? 0.3f : 1.0f,
                    YT_HasYtDlp() ? 1.0f : 0.35f,
                    0.35f, 1.0f);
    Font_DrawString(512, 12,
                    YT_HasFfmpeg() ? "ffmpeg:OK" : "ffmpeg:NO",
                    YT_HasFfmpeg() ? 0.3f : 1.0f,
                    YT_HasFfmpeg() ? 1.0f : 0.35f,
                    0.35f, 1.0f);

    /* Row 0: URL / ID / search input */
    bool f0 = (g_focusRow == 0);
    Font_DrawString(16, 56, "VIDEO URL / ID / SEARCH:", f0 ? 1.0f : 0.7f, f0 ? 0.95f : 0.75f, f0 ? 0.4f : 0.8f, 1.0f);
    Render_Rect(16, 74, 608, 26, f0 ? 34 : 22, f0 ? 40 : 28, f0 ? 60 : 42, 255);
    Render_RectOutline(16, 74, 608, 26, f0 ? 255 : 90, f0 ? 210 : 100, f0 ? 80 : 130, 255);
    {
        int visibleChars = 72;
        int start = 0;
        if (g_urlCursor > visibleChars - 2) start = g_urlCursor - (visibleChars - 2);
        char view[80];
        strncpy(view, g_urlInput + start, (size_t)visibleChars);
        view[visibleChars] = '\0';
        if (g_urlInput[0]) {
            Font_DrawString(24, 80, view, 1.0f, 1.0f, 1.0f, 1.0f);
        } else if (!f0 || (g_blinkTick % 60) >= 30) {
            Font_DrawString(24, 80, "https://youtu.be/... or 11-char ID (Ctrl+V to paste)", 0.45f, 0.5f, 0.6f, 1.0f);
        }
        if (f0 && (g_blinkTick % 40) < 20) {
            int cx = 24 + (g_urlCursor - start) * 8;
            if (cx <= 614) Render_Rect((float)cx, 79, 2, 16, 255, 220, 80, 255);
        }
    }

    /* Row 1: Step Source Selector (ALL 4 options, default = 1) */
    bool f1 = (g_focusRow == 1);
    Font_DrawString(16, 110, "STEP SOURCE (Default: 1):", f1 ? 1.0f : 0.7f, f1 ? 0.95f : 0.75f, f1 ? 0.4f : 0.8f, 1.0f);
    for (int i = 0; i < YT_STEP_SOURCE_COUNT; i++) {
        float x = 16.0f + (float)i * 153.0f;
        bool sel = ((int)g_selSource == i);
        Render_Rect(x, 128, 148, 24,
                    sel ? (f1 ? 210 : 140) : 24,
                    sel ? (f1 ? 60 : 45) : 30,
                    sel ? (f1 ? 85 : 70) : 48, 255);
        Render_RectOutline(x, 128, 148, 24,
                           sel ? 255 : 80, sel ? 220 : 90, sel ? 90 : 120, 255);
        static const char* const k_short[4] = {
            "1: AUTO (DEF)", "2: AUDIO GEN", "3: LOCAL FILE", "4: ZERO MAP"
        };
        Font_DrawStringCentered((int)(x + 74), 133, k_short[i],
                                sel ? 1.0f : 0.75f, sel ? 1.0f : 0.78f, sel ? 1.0f : 0.85f, 1.0f);
    }
    Font_DrawString(18, 156, YTSteps_SourceDesc(g_selSource), 0.65f, 0.8f, 0.95f, 1.0f);

    /* Row 2: Mode / Difficulty & Autoplay */
    bool f2 = (g_focusRow == 2);
    Font_DrawString(16, 180, "MODE:", f2 ? 1.0f : 0.7f, f2 ? 0.95f : 0.75f, f2 ? 0.4f : 0.8f, 1.0f);
    Render_Rect(66, 176, 250, 24, f2 ? 36 : 24, f2 ? 48 : 30, f2 ? 72 : 48, 255);
    Render_RectOutline(66, 176, 250, 24, f2 ? 255 : 85, f2 ? 210 : 95, f2 ? 80 : 120, 255);
    char modeLine[64];
    snprintf(modeLine, sizeof(modeLine), "<  %s  >", k_modeLabels[g_selMode]);
    Font_DrawStringCentered(191, 181, modeLine, 1.0f, 1.0f, 1.0f, 1.0f);

    char apLine[32];
    snprintf(apLine, sizeof(apLine), "AUTOPLAY [F8]: %s", g_game.input.autoplay ? "ON" : "OFF");
    Font_DrawString(340, 180, apLine,
                    g_game.input.autoplay ? 0.35f : 0.65f,
                    g_game.input.autoplay ? 1.0f : 0.68f,
                    g_game.input.autoplay ? 0.5f : 0.75f, 1.0f);

    /* Row 3: Playlist & Cached Videos */
    bool f3 = (g_focusRow == 3);
    char listHdr[96];
    snprintf(listHdr, sizeof(listHdr), "PLAYLIST & CACHE (%d videos)  [YOUTUBE/playlist.txt]:", g_entryCount);
    Font_DrawString(16, 212, listHdr, f3 ? 1.0f : 0.7f, f3 ? 0.95f : 0.75f, f3 ? 0.4f : 0.8f, 1.0f);
    Render_Rect(16, 230, 608, 176, 16, 22, 36, 255);
    Render_RectOutline(16, 230, 608, 176, f3 ? 255 : 70, f3 ? 210 : 85, f3 ? 80 : 115, 255);

    if (g_entryCount == 0) {
        Font_DrawStringCentered(320, 295, "No playlist or cached videos yet.", 0.6f, 0.65f, 0.75f, 1.0f);
        Font_DrawStringCentered(320, 318, "Paste a YouTube URL above and press ENTER!", 0.7f, 0.85f, 1.0f, 1.0f);
    } else {
        for (int i = 0; i < 7; i++) {
            int idx = g_listScroll + i;
            if (idx >= g_entryCount) break;
            YTEntry* e = &g_entries[idx];
            int y = 236 + i * 24;
            bool isSel = (idx == g_listSel);
            if (isSel) {
                Render_Rect(20, (float)y - 2, 600, 22, f3 ? 65 : 40, f3 ? 50 : 42, f3 ? 98 : 68, 255);
            }
            char titleCut[48];
            strncpy(titleCut, e->title, 47);
            titleCut[47] = '\0';
            Font_DrawString(26, y, titleCut, isSel ? 1.0f : 0.82f, isSel ? 1.0f : 0.84f, isSel ? 1.0f : 0.9f, 1.0f);

            const char* cBadge = e->cached ? "[CACHED]" : "[ONLINE]";
            Font_DrawString(418, y, cBadge,
                            e->cached ? 0.35f : 0.55f,
                            e->cached ? 0.95f : 0.75f,
                            e->cached ? 0.55f : 1.0f, 1.0f);

            char sBadge[20];
            if (e->hasLocalStep) snprintf(sBadge, sizeof(sBadge), "[LOCAL]");
            else if (e->zeroId > 0) snprintf(sBadge, sizeof(sBadge), "[Z:%X]", (unsigned)e->zeroId);
            else snprintf(sBadge, sizeof(sBadge), "[S:%d]", (int)e->defaultSource + 1);
            Font_DrawString(494, y, sBadge, 1.0f, 0.85f, 0.4f, 1.0f);

            if (e->videoId[0]) {
                Font_DrawString(552, y, e->videoId + 3, 0.5f, 0.55f, 0.65f, 1.0f);
            }
        }
    }

    /* Status / error line */
    if (g_uiMessage[0]) {
        char msgCut[76];
        strncpy(msgCut, g_uiMessage, 75);
        msgCut[75] = '\0';
        Font_DrawString(16, 414, msgCut,
                        g_uiIsError ? 1.0f : 0.4f,
                        g_uiIsError ? 0.4f : 1.0f,
                        g_uiIsError ? 0.4f : 0.55f, 1.0f);
    }

    /* Bottom controls bar */
    Render_Rect(0, 440, 640, 40, 20, 16, 36, 255);
    Font_DrawString(16, 446, "TAB:Focus  ENTER:Play  Ctrl+V:Paste  UP/DN:Move  LT/RT:Option", 0.75f, 0.8f, 0.9f, 1.0f);
    Font_DrawString(16, 462, "1-4:Step Source (outside URL box)  R:Refresh  F8:Auto  ESC:Back", 0.6f, 0.68f, 0.8f, 1.0f);

    /* Loading overlay */
    if (g_isLoading) {
        Render_Rect(0, 0, 640, 480, 0, 0, 0, 190);
        Render_Rect(80, 175, 480, 130, 22, 26, 44, 255);
        Render_RectOutline(80, 175, 480, 130, 235, 65, 85, 255);
        Font_DrawStringCentered(320, 195, "LOADING YOUTUBE VIDEO", 1.0f, 0.9f, 0.35f, 1.0f);
        char st[64];
        SDL_LockMutex(g_loadMutex);
        strncpy(st, g_loadStatus, sizeof(st) - 1);
        st[sizeof(st) - 1] = '\0';
        SDL_UnlockMutex(g_loadMutex);
        Font_DrawStringCentered(320, 228, st, 0.9f, 0.95f, 1.0f, 1.0f);
        Font_DrawStringCentered(320, 254, YTSteps_SourceName(g_selSource), 0.55f, 0.85f, 1.0f, 1.0f);
        Font_DrawStringCentered(320, 280, "Press ESC to cancel", 0.65f, 0.65f, 0.7f, 1.0f);
    }
}
