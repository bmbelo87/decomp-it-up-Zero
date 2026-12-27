#include "yt_steps.h"
#include "pumpy.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
    #include <windows.h>
#else
    #include <dirent.h>
#endif

static const char* const k_srcNames[YT_STEP_SOURCE_COUNT] = {
    "AUTO (Local -> Audio Gen)",
    "AUDIO GEN (From Audio DSP)",
    "LOCAL FILE (.stx/.ssc/.sm/.ucs)",
    "ZERO MAP (PIU Zero .STX)"
};

static const char* const k_srcDescs[YT_STEP_SOURCE_COUNT] = {
    "Use local .stx/.ssc/.sm/.ucs if found, else auto-generate from audio",
    "Always auto-generate 5-panel charts from audio beats & onsets",
    "Require a local step file matching this video ID or title",
    "Match video title/ID to an original Pump It Up Zero .STX chart"
};

const char* YTSteps_SourceName(YTStepSource src) {
    if (src < 0 || src >= YT_STEP_SOURCE_COUNT) src = YT_STEP_AUTO_BEST;
    return k_srcNames[src];
}

const char* YTSteps_SourceDesc(YTStepSource src) {
    if (src < 0 || src >= YT_STEP_SOURCE_COUNT) src = YT_STEP_AUTO_BEST;
    return k_srcDescs[src];
}

void YTSteps_SanitizeName(const char* in, char* out, size_t outSize) {
    if (!out || outSize == 0) return;
    out[0] = '\0';
    if (!in) return;
    size_t j = 0;
    bool prevUnd = false;
    for (size_t i = 0; in[i] && j + 1 < outSize; i++) {
        unsigned char c = (unsigned char)in[i];
        if (isalnum(c)) {
            out[j++] = (char)tolower(c);
            prevUnd = false;
        } else if (c == '-' || c == '_') {
            if (!prevUnd && j > 0) {
                out[j++] = '_';
                prevUnd = true;
            }
        } else if (isspace(c)) {
            if (!prevUnd && j > 0) {
                out[j++] = '_';
                prevUnd = true;
            }
        }
    }
    while (j > 0 && out[j - 1] == '_') j--;
    out[j] = '\0';
}

bool YTSteps_ChartHasNotes(const StepChart* c) {
    if (!c || !c->rows || c->rowCount == 0) return false;
    for (uint32_t r = 0; r < c->rowCount; r++) {
        const uint8_t* h1 = (const uint8_t*)&c->rows[r].half1;
        const uint8_t* h2 = (const uint8_t*)&c->rows[r].half2;
        for (int i = 0; i < 5; i++) {
            if (h1[i] != 0 || h2[i] != 0) return true;
        }
    }
    return false;
}

static uint8_t* cellPtr(StepRow* r, int col) {
    StepHalf* h = (col < 5) ? &r->half1 : &r->half2;
    switch (col % 5) {
    case 0: return &h->dl;
    case 1: return &h->ul;
    case 2: return &h->cn;
    case 3: return &h->ur;
    default: return &h->dr;
    }
}

static bool cloneChart(const StepChart* src, StepChart* dst) {
    memset(dst, 0, sizeof(*dst));
    if (!src || !src->rows || src->rowCount == 0) return true;
    *dst = *src;
    size_t rowBytes = (size_t)src->rowCount * sizeof(StepRow);
    dst->rows = (StepRow*)malloc(rowBytes);
    if (!dst->rows) {
        memset(dst, 0, sizeof(*dst));
        return false;
    }
    memcpy(dst->rows, src->rows, rowBytes);
    for (int pg = 0; pg < STEP_DIV_MAX_PAGES; pg++) {
        for (int br = 0; br < STEP_MAX_BLOCK_X; br++) {
            dst->divPages[pg].branchRows[br] = NULL;
            if (pg < src->divPageCount && src->divPages[pg].branchRows[br] &&
                src->divPages[pg].rowCount > 0) {
                size_t bb = (size_t)src->divPages[pg].rowCount * sizeof(StepRow);
                StepRow* cp = (StepRow*)malloc(bb);
                if (cp) {
                    memcpy(cp, src->divPages[pg].branchRows[br], bb);
                    dst->divPages[pg].branchRows[br] = cp;
                }
            }
        }
    }
    return true;
}

bool YTSteps_CloneSong(const StepSong* src, StepSong* dst) {
    memset(dst, 0, sizeof(*dst));
    if (!src) return false;
    strncpy(dst->title, src->title, sizeof(dst->title) - 1);
    dst->chartCount = src->chartCount;
    for (int i = 0; i < 9; i++) {
        if (!cloneChart(&src->charts[i], &dst->charts[i])) {
            Step_FreeSong(dst);
            return false;
        }
    }
    return true;
}

static void recountChartNotes(StepChart* c) {
    if (!c || !c->rows) { if (c) c->totalNotes = 0; return; }
    int total = 0;
    for (uint32_t r = 0; r < c->rowCount; r++) {
        const uint8_t* h1 = (const uint8_t*)&c->rows[r].half1;
        const uint8_t* h2 = (const uint8_t*)&c->rows[r].half2;
        for (int i = 0; i < 5; i++) {
            if (h1[i]) total++;
            if (h2[i]) total++;
        }
    }
    c->totalNotes = total;
}

static void fillHoldBodies(StepChart* c, int cols) {
    if (!c || !c->rows) return;
    for (int col = 0; col < cols; col++) {
        int holdStart = -1;
        for (uint32_t r = 0; r < c->rowCount; r++) {
            uint8_t* p = cellPtr(&c->rows[r], col);
            if (*p == NT_HOLD_H) {
                holdStart = (int)r;
            } else if (*p == NT_HOLD_T) {
                if (holdStart >= 0) {
                    for (uint32_t k = (uint32_t)holdStart + 1; k < r; k++) {
                        uint8_t* bp = cellPtr(&c->rows[k], col);
                        if (*bp == 0) *bp = NT_HOLD_B;
                    }
                    holdStart = -1;
                } else {
                    *p = 0;
                }
            } else if (*p == NT_HOLD_B && holdStart < 0) {
                *p = 0;
            }
        }
        /* Close dangling hold cleanly at last row or convert head to tap */
        if (holdStart >= 0) {
            uint32_t last = c->rowCount - 1;
            if ((uint32_t)holdStart + 1 < last) {
                *cellPtr(&c->rows[last - 1], col) = NT_HOLD_T;
                for (uint32_t k = (uint32_t)holdStart + 1; k < last - 1; k++) {
                    uint8_t* bp = cellPtr(&c->rows[k], col);
                    if (*bp == 0) *bp = NT_HOLD_B;
                }
            } else {
                *cellPtr(&c->rows[holdStart], col) = NT_TAP;
            }
        }
    }
}

static void mirrorSingleToHalf2(StepChart* c) {
    if (!c || !c->rows) return;
    for (uint32_t r = 0; r < c->rowCount; r++) {
        c->rows[r].half2 = c->rows[r].half1;
    }
}

static void ensureFallbackChartSlots(StepSong* song) {
    /* First find any populated single chart and any populated double chart. */
    int anySingle = -1, anyDouble = -1, anyChart = -1;
    for (int i = 0; i < 9; i++) {
        if (YTSteps_ChartHasNotes(&song->charts[i])) {
            if (anyChart < 0) anyChart = i;
            if (song->charts[i].panelCount == STEP_PANELS_DOUBLE) {
                if (anyDouble < 0) anyDouble = i;
            } else {
                if (anySingle < 0) anySingle = i;
            }
        }
    }
    if (anyChart < 0) return;
    int sBase = (anySingle >= 0) ? anySingle : anyChart;
    int dBase = (anyDouble >= 0) ? anyDouble : sBase;

    /* Required slots matching Step_SelectChart:
     * 0=PRACTICE, 1=NORMAL, 2=HARD, 3=NIGHTMARE, 4=CRAZY, 5=DOUBLE */
    if (!YTSteps_ChartHasNotes(&song->charts[1])) cloneChart(&song->charts[sBase], &song->charts[1]);
    if (!YTSteps_ChartHasNotes(&song->charts[0])) cloneChart(&song->charts[1], &song->charts[0]);
    if (!YTSteps_ChartHasNotes(&song->charts[2])) cloneChart(&song->charts[1], &song->charts[2]);
    if (!YTSteps_ChartHasNotes(&song->charts[4])) cloneChart(&song->charts[2], &song->charts[4]);
    if (!YTSteps_ChartHasNotes(&song->charts[5])) cloneChart(&song->charts[dBase], &song->charts[5]);
    if (!YTSteps_ChartHasNotes(&song->charts[3])) cloneChart(&song->charts[5], &song->charts[3]);
    if (song->chartCount < 6) song->chartCount = 6;
}

static bool hasExtensionCI(const char* name, const char* ext) {
    size_t nl = strlen(name);
    size_t el = strlen(ext);
    if (nl < el) return false;
    return _stricmp(name + nl - el, ext) == 0;
}

static bool fileExists(const char* path) {
    if (!path || !*path) return false;
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    fclose(f);
    return true;
}

static bool findFileWithExtInDir(const char* dir, const char* stem,
                                 const char* const* exts, int extCount,
                                 char* outPath, size_t outSize) {
    if (!dir || !stem || !*stem) return false;
    /* Direct path check first (fast path on Windows & exact-case Linux) */
    for (int e = 0; e < extCount; e++) {
        char cand[512];
        snprintf(cand, sizeof(cand), "%s/%s%s", dir, stem, exts[e]);
        if (fileExists(cand)) {
            strncpy(outPath, cand, outSize - 1);
            outPath[outSize - 1] = '\0';
            return true;
        }
    }
    /* Case-insensitive directory scan for POSIX */
#if !defined(_WIN32)
    DIR* d = opendir(dir);
    if (!d) return false;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        for (int e = 0; e < extCount; e++) {
            char target[256];
            snprintf(target, sizeof(target), "%s%s", stem, exts[e]);
            if (_stricmp(ent->d_name, target) == 0) {
                snprintf(outPath, outSize, "%s/%s", dir, ent->d_name);
                closedir(d);
                return true;
            }
        }
    }
    closedir(d);
#endif
    return false;
}

bool YTSteps_FindLocalFile(const char* gameDir, const char* videoId,
                           const char* title, const char* explicitPath,
                           char* outPath, size_t outSize) {
    if (!outPath || outSize == 0) return false;
    outPath[0] = '\0';

    if (explicitPath && *explicitPath) {
        if (fileExists(explicitPath)) {
            strncpy(outPath, explicitPath, outSize - 1);
            outPath[outSize - 1] = '\0';
            return true;
        }
        if (gameDir && *gameDir) {
            char rel[512];
            snprintf(rel, sizeof(rel), "%s/%s", gameDir, explicitPath);
            if (fileExists(rel)) {
                strncpy(outPath, rel, outSize - 1);
                outPath[outSize - 1] = '\0';
                return true;
            }
        }
    }

    static const char* const k_exts[] = { ".stx", ".STX", ".ssc", ".SSC", ".sm", ".SM", ".ucs", ".UCS" };
    int extCount = (int)(sizeof(k_exts) / sizeof(k_exts[0]));
    char dir[512];

    if (videoId && *videoId) {
        snprintf(dir, sizeof(dir), "%s/YOUTUBE/cache/%s", gameDir, videoId);
        if (findFileWithExtInDir(dir, "steps", k_exts, extCount, outPath, outSize)) return true;
        if (findFileWithExtInDir(dir, videoId, k_exts, extCount, outPath, outSize)) return true;

        snprintf(dir, sizeof(dir), "%s/YOUTUBE/steps", gameDir);
        if (findFileWithExtInDir(dir, videoId, k_exts, extCount, outPath, outSize)) return true;
    }

    if (title && *title) {
        char stem[128];
        YTSteps_SanitizeName(title, stem, sizeof(stem));
        if (stem[0]) {
            snprintf(dir, sizeof(dir), "%s/YOUTUBE/steps", gameDir);
            if (findFileWithExtInDir(dir, stem, k_exts, extCount, outPath, outSize)) return true;
        }
    }

    return false;
}

/* ---------------------------------------------------------------------------
 * File-reading helper
 * ------------------------------------------------------------------------- */
static char* readWholeTextFile(const char* path, size_t* outLen) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 32 * 1024 * 1024) {
        fclose(f);
        return NULL;
    }
    char* buf = (char*)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[got] = '\0';
    if (outLen) *outLen = got;
    return buf;
}

static void trimInPlace(char* s) {
    if (!s) return;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) s[--len] = '\0';
    size_t start = 0;
    while (s[start] && isspace((unsigned char)s[start])) start++;
    if (start > 0) memmove(s, s + start, len - start + 1);
}

/* ---------------------------------------------------------------------------
 * .SM / .SSC parser (StepMania / StepF2 / StepPrime Pump charts)
 * ------------------------------------------------------------------------- */
typedef struct {
    double beat;
    double value;
} BeatEvent;

typedef struct {
    int lineCount;
    char** lines;
} SMMeasure;

static int cmpBeatEvent(const void* a, const void* b) {
    const BeatEvent* ea = (const BeatEvent*)a;
    const BeatEvent* eb = (const BeatEvent*)b;
    if (ea->beat < eb->beat) return -1;
    if (ea->beat > eb->beat) return 1;
    return 0;
}

static int parseBeatEvents(const char* val, BeatEvent* out, int maxOut) {
    if (!val || maxOut <= 0) return 0;
    int n = 0;
    const char* p = val;
    while (*p && n < maxOut) {
        while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
        if (!*p) break;
        char* end1 = NULL;
        double beat = strtod(p, &end1);
        if (end1 == p) break;
        p = end1;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p != '=') break;
        p++;
        char* end2 = NULL;
        double v = strtod(p, &end2);
        if (end2 == p) break;
        p = end2;
        out[n].beat = beat;
        out[n].value = v;
        n++;
    }
    if (n > 1) qsort(out, (size_t)n, sizeof(BeatEvent), cmpBeatEvent);
    return n;
}

static void stripComments(char* text) {
    char* r = text;
    char* w = text;
    while (*r) {
        if (r[0] == '/' && r[1] == '/') {
            while (*r && *r != '\n') r++;
            continue;
        }
        if (*r != '\r') *w++ = *r;
        r++;
    }
    *w = '\0';
}

static int smMapChartSlot(const char* stepstype, const char* difficulty, int meter, bool* outIsDouble) {
    bool isDouble = false;
    if (strstr(stepstype, "double") || strstr(stepstype, "Double")) isDouble = true;
    else if (!strstr(stepstype, "single") && !strstr(stepstype, "Single")) return -1;
    if (outIsDouble) *outIsDouble = isDouble;

    if (isDouble) {
        if (_stricmp(difficulty, "Beginner") == 0 ||
            _stricmp(difficulty, "Easy") == 0 ||
            _stricmp(difficulty, "Medium") == 0)
            return 5; /* DOUBLE / FREESTYLE */
        return 3;     /* NIGHTMARE */
    }
    if (_stricmp(difficulty, "Beginner") == 0) return 0; /* PRACTICE */
    if (_stricmp(difficulty, "Easy") == 0)     return 1; /* NORMAL */
    if (_stricmp(difficulty, "Medium") == 0)   return 2; /* HARD */
    if (_stricmp(difficulty, "Hard") == 0 ||
        _stricmp(difficulty, "Challenge") == 0) return 4; /* CRAZY */
    /* Edit: pick by meter */
    if (meter <= 4) return 1;
    if (meter <= 9) return 2;
    return 4;
}

static uint8_t smNoteVal(char ch) {
    switch (ch) {
    case '1': return NT_TAP;
    case '2':
    case '4': return NT_HOLD_H;
    case '3': return NT_HOLD_T;
    default:  return 0;
    }
}

static bool buildChartFromSMNotes(const char* notesText,
                                  const char* stepstype,
                                  const char* difficulty,
                                  int meter,
                                  double offsetSec,
                                  const BeatEvent* bpms, int bpmCount,
                                  const BeatEvent* stops, int stopCount,
                                  StepChart* outChart) {
    memset(outChart, 0, sizeof(*outChart));
    bool isDouble = false;
    int slot = smMapChartSlot(stepstype, difficulty, meter, &isDouble);
    if (slot < 0) return false;
    int cols = isDouble ? 10 : 5;

    /* Split measures on ',' */
    int mCap = 64, mCount = 0;
    SMMeasure* measures = (SMMeasure*)calloc((size_t)mCap, sizeof(SMMeasure));
    if (!measures) return false;

    const char* p = notesText;
    while (*p) {
        const char* comma = strchr(p, ',');
        size_t mLen = comma ? (size_t)(comma - p) : strlen(p);
        char* copy = (char*)malloc(mLen + 1);
        if (!copy) break;
        memcpy(copy, p, mLen);
        copy[mLen] = '\0';

        int lCap = 16, lCnt = 0;
        char** lines = (char**)calloc((size_t)lCap, sizeof(char*));
        char* line = strtok(copy, "\n");
        while (line && lines) {
            trimInPlace(line);
            if ((int)strlen(line) >= cols) {
                if (lCnt >= lCap) {
                    lCap *= 2;
                    char** nl = (char**)realloc(lines, (size_t)lCap * sizeof(char*));
                    if (!nl) break;
                    lines = nl;
                }
                size_t sl = strlen(line);
                lines[lCnt] = (char*)malloc(sl + 1);
                if (lines[lCnt]) {
                    memcpy(lines[lCnt], line, sl + 1);
                    lCnt++;
                }
            }
            line = strtok(NULL, "\n");
        }
        free(copy);

        if (mCount >= mCap) {
            mCap *= 2;
            SMMeasure* nm = (SMMeasure*)realloc(measures, (size_t)mCap * sizeof(SMMeasure));
            if (!nm) break;
            measures = nm;
        }
        measures[mCount].lineCount = lCnt;
        measures[mCount].lines = lines;
        mCount++;

        if (!comma) break;
        p = comma + 1;
    }

    while (mCount > 0 && measures[mCount - 1].lineCount == 0) {
        free(measures[mCount - 1].lines);
        mCount--;
    }
    if (mCount == 0) {
        free(measures);
        return false;
    }

    /* Choose beatSplit based on finest measure subdivision present */
    int beatSplit = 4;
    for (int m = 0; m < mCount; m++) {
        int lc = measures[m].lineCount;
        if (lc == 48 || lc == 24 || lc == 12) {
            if (beatSplit < 12) beatSplit = 12;
        } else if (lc >= 32 && beatSplit < 8) {
            beatSplit = 8;
        }
    }
    if (beatSplit > 12) beatSplit = 12;

    uint32_t rowsPerMeasure = (uint32_t)(4 * beatSplit);
    uint32_t totalRows = (uint32_t)mCount * rowsPerMeasure + 1;
    StepRow* rows = (StepRow*)calloc(totalRows, sizeof(StepRow));
    if (!rows) {
        for (int m = 0; m < mCount; m++) {
            for (int l = 0; l < measures[m].lineCount; l++) free(measures[m].lines[l]);
            free(measures[m].lines);
        }
        free(measures);
        return false;
    }

    for (int m = 0; m < mCount; m++) {
        int lc = measures[m].lineCount;
        for (int l = 0; l < lc; l++) {
            uint32_t r = (uint32_t)m * rowsPerMeasure +
                         (uint32_t)((int64_t)l * rowsPerMeasure / lc);
            if (r >= totalRows - 1) r = totalRows - 2;
            const char* ln = measures[m].lines[l];
            for (int c = 0; c < cols; c++) {
                uint8_t nv = smNoteVal(ln[c]);
                if (nv != 0) *cellPtr(&rows[r], c) = nv;
            }
        }
    }

    /* Build BPM / stop segments quantized onto rows (capped at STEP_MAX_BLOCK_Y). */
    double baseBpm = (bpmCount > 0 && bpms[0].value > 1.0) ? bpms[0].value : 120.0;
    /* In SM/SSC, #OFFSET is negative when beat 0 happens later in the audio.
     * In Zero's getRowTime(), row 0 happens at delay/100.0 seconds. */
    int32_t leadInDelay = (int32_t)llround((-offsetSec) * 100.0);

    typedef struct { uint32_t row; double bpm; int32_t stopCs; } SegMark;
    SegMark marks[STEP_MAX_BLOCK_Y];
    int markCount = 0;
    marks[markCount++] = (SegMark){ 0, baseBpm, 0 };

    for (int i = 0; i < bpmCount && markCount < STEP_MAX_BLOCK_Y; i++) {
        if (bpms[i].beat <= 0.001 || bpms[i].value <= 1.0) continue;
        uint32_t r = (uint32_t)llround(bpms[i].beat * beatSplit);
        if (r >= totalRows - 1) continue;
        if (marks[markCount - 1].row == r) {
            marks[markCount - 1].bpm = bpms[i].value;
        } else {
            marks[markCount++] = (SegMark){ r, bpms[i].value, 0 };
        }
    }
    for (int i = 0; i < stopCount && markCount < STEP_MAX_BLOCK_Y; i++) {
        if (stops[i].beat < 0.0 || stops[i].value <= 0.001) continue;
        uint32_t r = (uint32_t)llround(stops[i].beat * beatSplit);
        if (r >= totalRows - 1) continue;
        int32_t cs = (int32_t)llround(stops[i].value * 100.0);
        int ins = markCount;
        for (int k = 0; k < markCount; k++) {
            if (marks[k].row == r) {
                marks[k].stopCs += cs;
                ins = -1;
                break;
            }
            if (marks[k].row > r) { ins = k; break; }
        }
        if (ins >= 0 && markCount < STEP_MAX_BLOCK_Y) {
            double prevBpm = (ins > 0) ? marks[ins - 1].bpm : baseBpm;
            for (int k = markCount; k > ins; k--) marks[k] = marks[k - 1];
            marks[ins] = (SegMark){ r, prevBpm, cs };
            markCount++;
        }
    }

    outChart->bpm = (float)baseBpm;
    outChart->beatPerMeasure = 4;
    outChart->beatSplit = (uint32_t)beatSplit;
    outChart->delay = leadInDelay;
    outChart->rowCount = totalRows;
    outChart->rows = rows;
    outChart->panelCount = isDouble ? STEP_PANELS_DOUBLE : STEP_PANELS_SINGLE;
    outChart->hasSplit = (markCount > 1);
    outChart->segmentCount = (uint32_t)markCount;

    for (int s = 0; s < markCount; s++) {
        uint32_t start = marks[s].row;
        uint32_t end = (s + 1 < markCount) ? marks[s + 1].row : totalRows;
        outChart->segments[s].bpm = (float)marks[s].bpm;
        outChart->segments[s].beatPerMeasure = 4;
        outChart->segments[s].beatSplit = (uint32_t)beatSplit;
        outChart->segments[s].rowStart = start;
        outChart->segments[s].rowCount = (end > start) ? (end - start) : 0;
        outChart->segments[s].speed = 0;
        if (s == 0) {
            outChart->segments[s].delay = leadInDelay + marks[s].stopCs;
            outChart->segments[s].stopFlag = (marks[s].stopCs > 0 && leadInDelay == 0) ? 1 : 0;
        } else {
            outChart->segments[s].delay = marks[s].stopCs;
            outChart->segments[s].stopFlag = (marks[s].stopCs > 0) ? 1 : 0;
        }
    }

    fillHoldBodies(outChart, cols);
    if (!isDouble) mirrorSingleToHalf2(outChart);
    recountChartNotes(outChart);

    for (int m = 0; m < mCount; m++) {
        for (int l = 0; l < measures[m].lineCount; l++) free(measures[m].lines[l]);
        free(measures[m].lines);
    }
    free(measures);
    return YTSteps_ChartHasNotes(outChart);
}

static bool extractSMTag(const char* text, const char* tag, char* out, size_t outSize) {
    if (!text || !tag || !out || outSize == 0) return false;
    out[0] = '\0';
    size_t tl = strlen(tag);
    const char* p = text;
    while ((p = strchr(p, '#')) != NULL) {
        if (_strnicmp(p + 1, tag, tl) == 0 && p[1 + tl] == ':') {
            const char* start = p + 1 + tl + 1;
            const char* semi = strchr(start, ';');
            size_t len = semi ? (size_t)(semi - start) : strlen(start);
            if (len >= outSize) len = outSize - 1;
            memcpy(out, start, len);
            out[len] = '\0';
            trimInPlace(out);
            return true;
        }
        p++;
    }
    return false;
}

bool YTSteps_LoadSM(const char* path, StepSong* outSong, YTStepResult* outRes) {
    memset(outSong, 0, sizeof(*outSong));
    if (outRes) memset(outRes, 0, sizeof(*outRes));

    char* text = readWholeTextFile(path, NULL);
    if (!text) return false;
    stripComments(text);

    bool isSSC = hasExtensionCI(path, ".ssc");
    char buf[4096];
    if (extractSMTag(text, "TITLE", buf, sizeof(buf))) {
        strncpy(outSong->title, buf, sizeof(outSong->title) - 1);
    }

    double globalOffset = 0.0;
    if (extractSMTag(text, "OFFSET", buf, sizeof(buf)))
        globalOffset = strtod(buf, NULL);

    BeatEvent gBpms[128], gStops[128];
    int gBpmCount = 0, gStopCount = 0;
    if (extractSMTag(text, "BPMS", buf, sizeof(buf)))
        gBpmCount = parseBeatEvents(buf, gBpms, 128);
    if (extractSMTag(text, "STOPS", buf, sizeof(buf)))
        gStopCount = parseBeatEvents(buf, gStops, 128);

    int loadedCharts = 0;

    if (isSSC) {
        const char* p = text;
        while ((p = strstr(p, "#NOTEDATA:")) != NULL) {
            const char* blockStart = p + 10;
            const char* nextBlock = strstr(blockStart, "#NOTEDATA:");
            size_t blockLen = nextBlock ? (size_t)(nextBlock - blockStart) : strlen(blockStart);
            char* block = (char*)malloc(blockLen + 1);
            if (!block) break;
            memcpy(block, blockStart, blockLen);
            block[blockLen] = '\0';

            char stype[64] = "", diff[64] = "", meterStr[32] = "";
            char localTag[4096];
            extractSMTag(block, "STEPSTYPE", stype, sizeof(stype));
            extractSMTag(block, "DIFFICULTY", diff, sizeof(diff));
            extractSMTag(block, "METER", meterStr, sizeof(meterStr));
            int meter = atoi(meterStr);

            double off = globalOffset;
            if (extractSMTag(block, "OFFSET", localTag, sizeof(localTag)) && localTag[0])
                off = strtod(localTag, NULL);

            BeatEvent lBpms[128], lStops[128];
            const BeatEvent* useBpms = gBpms; int useBpmCnt = gBpmCount;
            const BeatEvent* useStops = gStops; int useStopCnt = gStopCount;
            if (extractSMTag(block, "BPMS", localTag, sizeof(localTag)) && localTag[0]) {
                int c = parseBeatEvents(localTag, lBpms, 128);
                if (c > 0) { useBpms = lBpms; useBpmCnt = c; }
            }
            if (extractSMTag(block, "STOPS", localTag, sizeof(localTag)) && localTag[0]) {
                int c = parseBeatEvents(localTag, lStops, 128);
                if (c > 0) { useStops = lStops; useStopCnt = c; }
            }

            const char* np = strstr(block, "#NOTES:");
            if (np) {
                np += 7;
                const char* semi = strchr(np, ';');
                size_t nLen = semi ? (size_t)(semi - np) : strlen(np);
                char* notes = (char*)malloc(nLen + 1);
                if (notes) {
                    memcpy(notes, np, nLen);
                    notes[nLen] = '\0';
                    bool dbl = false;
                    int slot = smMapChartSlot(stype, diff, meter, &dbl);
                    if (slot >= 0 && slot < 9) {
                        StepChart tmp;
                        if (buildChartFromSMNotes(notes, stype, diff, meter, off,
                                                  useBpms, useBpmCnt, useStops, useStopCnt, &tmp)) {
                            if (outSong->charts[slot].rows) free(outSong->charts[slot].rows);
                            outSong->charts[slot] = tmp;
                            loadedCharts++;
                        }
                    }
                    free(notes);
                }
            }
            free(block);
            p = nextBlock ? nextBlock : (p + 10);
        }
    } else {
        const char* p = text;
        while ((p = strstr(p, "#NOTES:")) != NULL) {
            p += 7;
            const char* semi = strchr(p, ';');
            size_t bLen = semi ? (size_t)(semi - p) : strlen(p);
            char* block = (char*)malloc(bLen + 1);
            if (!block) break;
            memcpy(block, p, bLen);
            block[bLen] = '\0';

            char* parts[5] = {0};
            char* cur = block;
            bool okSplit = true;
            for (int k = 0; k < 5; k++) {
                char* col = strchr(cur, ':');
                if (!col) { okSplit = false; break; }
                *col = '\0';
                parts[k] = cur;
                trimInPlace(parts[k]);
                cur = col + 1;
            }
            if (okSplit) {
                int meter = atoi(parts[3]);
                bool dbl = false;
                int slot = smMapChartSlot(parts[0], parts[2], meter, &dbl);
                if (slot >= 0 && slot < 9) {
                    StepChart tmp;
                    if (buildChartFromSMNotes(cur, parts[0], parts[2], meter, globalOffset,
                                              gBpms, gBpmCount, gStops, gStopCount, &tmp)) {
                        if (outSong->charts[slot].rows) free(outSong->charts[slot].rows);
                        outSong->charts[slot] = tmp;
                        loadedCharts++;
                    }
                }
            }
            free(block);
            if (!semi) break;
            p = semi + 1;
        }
    }

    free(text);
    if (loadedCharts == 0) {
        Step_FreeSong(outSong);
        return false;
    }

    ensureFallbackChartSlots(outSong);
    if (outRes) {
        outRes->ok = true;
        outRes->sourceUsed = YT_STEP_LOCAL_FILE;
        outRes->detectedBpm = outSong->charts[1].bpm;
        outRes->offsetSec = (float)globalOffset;
        strncpy(outRes->format, isSSC ? "SSC" : "SM", sizeof(outRes->format) - 1);
        strncpy(outRes->filePath, path, sizeof(outRes->filePath) - 1);
        snprintf(outRes->detail, sizeof(outRes->detail),
                 "Loaded %d chart(s) from %s (%.1f BPM)",
                 loadedCharts, isSSC ? ".SSC" : ".SM", outRes->detectedBpm);
    }
    return true;
}

/* ---------------------------------------------------------------------------
 * .UCS parser (Pump It Up User Custom Step)
 * ------------------------------------------------------------------------- */
bool YTSteps_LoadUCS(const char* path, StepSong* outSong, YTStepResult* outRes) {
    memset(outSong, 0, sizeof(*outSong));
    if (outRes) memset(outRes, 0, sizeof(*outRes));

    char* text = readWholeTextFile(path, NULL);
    if (!text) return false;
    stripComments(text);

    bool isDouble = false;
    double bpm = 120.0;
    double delayMs = 0.0;
    int beatPerMeasure = 4;
    int beatSplit = 4;

    int segCap = 0;
    uint32_t rowCap = 1024, rowCount = 0;
    StepRow* rows = (StepRow*)calloc(rowCap, sizeof(StepRow));
    if (!rows) { free(text); return false; }

    struct {
        float bpm; uint32_t beatPerMeasure; uint32_t beatSplit;
        int32_t delay; uint32_t rowStart; uint32_t rowCount; uint8_t stopFlag;
    } segs[STEP_MAX_BLOCK_Y];
    int segCount = 0;
    bool segDirty = true;
    bool sawHeader = false;
    (void)segCap;

    char* line = strtok(text, "\n");
    while (line) {
        trimInPlace(line);
        if (line[0] == ':') {
            sawHeader = true;
            char* eq = strchr(line + 1, '=');
            if (eq) {
                *eq = '\0';
                char* key = line + 1;
                char* val = eq + 1;
                trimInPlace(key);
                trimInPlace(val);
                if (_stricmp(key, "Mode") == 0) {
                    if (_stricmp(val, "Double") == 0 || _stricmp(val, "D-Performance") == 0)
                        isDouble = true;
                } else if (_stricmp(key, "BPM") == 0) {
                    double nb = strtod(val, NULL);
                    if (nb > 1.0 && nb < 2000.0) { bpm = nb; segDirty = true; }
                } else if (_stricmp(key, "Delay") == 0) {
                    delayMs = strtod(val, NULL);
                    segDirty = true;
                } else if (_stricmp(key, "Beat") == 0) {
                    int b = atoi(val);
                    if (b >= 1 && b <= 32) { beatPerMeasure = b; segDirty = true; }
                } else if (_stricmp(key, "Split") == 0) {
                    int sp = atoi(val);
                    if (sp >= 1 && sp <= 64) { beatSplit = sp; segDirty = true; }
                }
            }
        } else if (line[0] != '\0') {
            int cols = isDouble ? 10 : 5;
            if ((int)strlen(line) >= cols) {
                bool validRow = true;
                for (int c = 0; c < cols; c++) {
                    char ch = (char)toupper((unsigned char)line[c]);
                    if (ch != '.' && ch != 'X' && ch != 'M' && ch != 'H' && ch != 'W') {
                        validRow = false;
                        break;
                    }
                }
                if (validRow) {
                    if (segDirty && segCount < STEP_MAX_BLOCK_Y) {
                        if (segCount > 0)
                            segs[segCount - 1].rowCount = rowCount - segs[segCount - 1].rowStart;
                        segs[segCount].bpm = (float)bpm;
                        segs[segCount].beatPerMeasure = (uint32_t)beatPerMeasure;
                        segs[segCount].beatSplit = (uint32_t)beatSplit;
                        segs[segCount].delay = (int32_t)llround(delayMs / 10.0);
                        segs[segCount].rowStart = rowCount;
                        segs[segCount].rowCount = 0;
                        segs[segCount].stopFlag = (segCount == 0) ? 0 : 1;
                        segCount++;
                        segDirty = false;
                    }
                    if (rowCount + 2 >= rowCap) {
                        rowCap *= 2;
                        StepRow* nr = (StepRow*)realloc(rows, rowCap * sizeof(StepRow));
                        if (!nr) break;
                        rows = nr;
                        memset(rows + rowCount, 0, (rowCap - rowCount) * sizeof(StepRow));
                    }
                    for (int c = 0; c < cols; c++) {
                        char ch = (char)toupper((unsigned char)line[c]);
                        uint8_t nv = 0;
                        if (ch == 'X') nv = NT_TAP;
                        else if (ch == 'M') nv = NT_HOLD_H;
                        else if (ch == 'H') nv = NT_HOLD_B;
                        else if (ch == 'W') nv = NT_HOLD_T;
                        *cellPtr(&rows[rowCount], c) = nv;
                    }
                    rowCount++;
                }
            }
        }
        line = strtok(NULL, "\n");
    }
    free(text);

    if (!sawHeader || rowCount == 0 || segCount == 0) {
        free(rows);
        return false;
    }

    rowCount++; /* trailing empty row */
    segs[segCount - 1].rowCount = rowCount - segs[segCount - 1].rowStart;

    int slot = isDouble ? 5 : 2;
    StepChart* c = &outSong->charts[slot];
    c->bpm = segs[0].bpm;
    c->beatPerMeasure = segs[0].beatPerMeasure;
    c->beatSplit = segs[0].beatSplit;
    c->delay = segs[0].delay;
    c->rowCount = rowCount;
    c->rows = rows;
    c->panelCount = isDouble ? STEP_PANELS_DOUBLE : STEP_PANELS_SINGLE;
    c->hasSplit = (segCount > 1);
    c->segmentCount = (uint32_t)segCount;
    for (int s = 0; s < segCount; s++) {
        c->segments[s].bpm = segs[s].bpm;
        c->segments[s].beatPerMeasure = segs[s].beatPerMeasure;
        c->segments[s].beatSplit = segs[s].beatSplit;
        c->segments[s].delay = segs[s].delay;
        c->segments[s].rowStart = segs[s].rowStart;
        c->segments[s].rowCount = segs[s].rowCount;
        c->segments[s].speed = 0;
        c->segments[s].stopFlag = segs[s].stopFlag;
    }

    fillHoldBodies(c, isDouble ? 10 : 5);
    if (!isDouble) mirrorSingleToHalf2(c);
    recountChartNotes(c);
    if (!YTSteps_ChartHasNotes(c)) {
        Step_FreeSong(outSong);
        return false;
    }

    ensureFallbackChartSlots(outSong);
    if (outRes) {
        outRes->ok = true;
        outRes->sourceUsed = YT_STEP_LOCAL_FILE;
        outRes->detectedBpm = c->bpm;
        outRes->offsetSec = (float)(c->delay / 100.0);
        strncpy(outRes->format, "UCS", sizeof(outRes->format) - 1);
        strncpy(outRes->filePath, path, sizeof(outRes->filePath) - 1);
        snprintf(outRes->detail, sizeof(outRes->detail),
                 "Loaded UCS %s chart (%.1f BPM, %u rows)",
                 isDouble ? "Double" : "Single", c->bpm, c->rowCount);
    }
    return true;
}

bool YTSteps_LoadFile(const char* path, StepSong* outSong, YTStepResult* outRes) {
    if (!path || !*path || !outSong) return false;
    if (hasExtensionCI(path, ".stx")) {
        if (!Step_LoadSong(path, outSong)) return false;
        ensureFallbackChartSlots(outSong);
        if (outRes) {
            memset(outRes, 0, sizeof(*outRes));
            outRes->ok = true;
            outRes->sourceUsed = YT_STEP_LOCAL_FILE;
            outRes->detectedBpm = outSong->charts[1].bpm;
            outRes->offsetSec = (float)(outSong->charts[1].delay / 100.0);
            strncpy(outRes->format, "STX", sizeof(outRes->format) - 1);
            strncpy(outRes->filePath, path, sizeof(outRes->filePath) - 1);
            snprintf(outRes->detail, sizeof(outRes->detail),
                     "Loaded STX chart (%.1f BPM)", outRes->detectedBpm);
        }
        return true;
    }
    if (hasExtensionCI(path, ".sm") || hasExtensionCI(path, ".ssc")) {
        return YTSteps_LoadSM(path, outSong, outRes);
    }
    if (hasExtensionCI(path, ".ucs")) {
        return YTSteps_LoadUCS(path, outSong, outRes);
    }
    return false;
}

/* ---------------------------------------------------------------------------
 * Audio Auto-Charter (pure C99 DSP on PCM WAV)
 * ------------------------------------------------------------------------- */
typedef struct {
    float* env;         /* combined onset strength per 10 ms frame */
    float* bassEnv;     /* low-frequency kick/bass onset strength */
    float* energy;      /* normalized RMS energy per frame */
    int    frames;      /* number of 10 ms frames */
    double durationSec;
} AudioFeatures;

static bool readWavFeatures(const char* wavPath, AudioFeatures* out) {
    memset(out, 0, sizeof(*out));
    FILE* f = fopen(wavPath, "rb");
    if (!f) return false;

    uint8_t riff[12];
    if (fread(riff, 1, 12, f) != 12 ||
        memcmp(riff, "RIFF", 4) != 0 || memcmp(riff + 8, "WAVE", 4) != 0) {
        fclose(f);
        return false;
    }

    uint16_t tag = 0, ch = 0, bits = 0;
    uint32_t rate = 0, dataSize = 0;
    long dataPos = -1;

    while (!feof(f)) {
        uint8_t chdr[8];
        if (fread(chdr, 1, 8, f) != 8) break;
        uint32_t csz = (uint32_t)chdr[4] | ((uint32_t)chdr[5] << 8) |
                       ((uint32_t)chdr[6] << 16) | ((uint32_t)chdr[7] << 24);
        if (memcmp(chdr, "fmt ", 4) == 0 && csz >= 16) {
            uint8_t fmt[16];
            if (fread(fmt, 1, 16, f) != 16) break;
            tag  = (uint16_t)(fmt[0] | (fmt[1] << 8));
            ch   = (uint16_t)(fmt[2] | (fmt[3] << 8));
            rate = (uint32_t)fmt[4] | ((uint32_t)fmt[5] << 8) |
                   ((uint32_t)fmt[6] << 16) | ((uint32_t)fmt[7] << 24);
            bits = (uint16_t)(fmt[14] | (fmt[15] << 8));
            if (csz > 16) fseek(f, (long)(csz - 16), SEEK_CUR);
        } else if (memcmp(chdr, "data", 4) == 0) {
            dataPos = ftell(f);
            dataSize = csz;
            break;
        } else {
            fseek(f, (long)(csz + (csz & 1)), SEEK_CUR);
        }
    }

    if (dataPos < 0 || dataSize == 0 || ch == 0 || ch > 8 || rate < 4000 ||
        (bits != 8 && bits != 16 && bits != 24 && bits != 32)) {
        fclose(f);
        return false;
    }

    int bytesPerSample = bits / 8;
    int frameBytes = bytesPerSample * ch;
    uint64_t totalSamples = dataSize / (uint64_t)frameBytes;
    int hop = (int)(rate / 100); /* 10 ms hop -> 100 Hz feature stream */
    if (hop < 32) hop = 32;
    int nFrames = (int)(totalSamples / (uint64_t)hop);
    if (nFrames < 50) {
        fclose(f);
        return false;
    }
    /* Cap analysis at 20 minutes to bound memory on very long videos */
    if (nFrames > 120000) nFrames = 120000;

    float* fullFlux = (float*)calloc((size_t)nFrames, sizeof(float));
    float* bassFlux = (float*)calloc((size_t)nFrames, sizeof(float));
    float* rmsE     = (float*)calloc((size_t)nFrames, sizeof(float));
    uint8_t* rawBuf = (uint8_t*)malloc((size_t)hop * (size_t)frameBytes);
    if (!fullFlux || !bassFlux || !rmsE || !rawBuf) {
        free(fullFlux); free(bassFlux); free(rmsE); free(rawBuf);
        fclose(f);
        return false;
    }

    fseek(f, dataPos, SEEK_SET);
    double dt = 1.0 / (double)rate;
    double rc = 1.0 / (2.0 * 3.14159265358979323846 * 180.0);
    float alpha = (float)(dt / (rc + dt));
    float lp = 0.0f;
    float prevSamp = 0.0f;
    float prevFull = 0.0f, prevBass = 0.0f, prevHigh = 0.0f;

    for (int fi = 0; fi < nFrames; fi++) {
        size_t want = (size_t)hop * (size_t)frameBytes;
        size_t got = fread(rawBuf, 1, want, f);
        int samplesGot = (int)(got / (size_t)frameBytes);
        if (samplesGot <= 0) break;

        double sumFull = 0.0, sumBass = 0.0, sumHigh = 0.0;
        for (int s = 0; s < samplesGot; s++) {
            float mono = 0.0f;
            const uint8_t* ptr = rawBuf + s * frameBytes;
            for (int c = 0; c < ch; c++) {
                const uint8_t* sp = ptr + c * bytesPerSample;
                float v = 0.0f;
                if (bits == 8) {
                    v = ((float)sp[0] - 128.0f) / 128.0f;
                } else if (bits == 16) {
                    int16_t sv = (int16_t)(sp[0] | (sp[1] << 8));
                    v = (float)sv / 32768.0f;
                } else if (bits == 24) {
                    int32_t sv = (int32_t)(sp[0] | (sp[1] << 8) | (sp[2] << 16));
                    sv = (sv << 8) >> 8;
                    v = (float)sv / 8388608.0f;
                } else if (bits == 32 && tag == 3) {
                    memcpy(&v, sp, 4);
                } else {
                    int32_t sv = (int32_t)((uint32_t)sp[0] | ((uint32_t)sp[1] << 8) |
                                           ((uint32_t)sp[2] << 16) | ((uint32_t)sp[3] << 24));
                    v = (float)sv / 2147483648.0f;
                }
                mono += v;
            }
            mono /= (float)ch;
            lp += alpha * (mono - lp);
            float hp = mono - prevSamp;
            prevSamp = mono;
            sumFull += (double)mono * mono;
            sumBass += (double)lp * lp;
            sumHigh += (double)hp * hp;
        }
        float eFull = sqrtf((float)(sumFull / samplesGot));
        float eBass = sqrtf((float)(sumBass / samplesGot));
        float eHigh = sqrtf((float)(sumHigh / samplesGot));

        /* Compressed positive flux catches percussive attacks cleanly */
        float dFull = eFull - prevFull; if (dFull < 0.0f) dFull = 0.0f;
        float dBass = eBass - prevBass; if (dBass < 0.0f) dBass = 0.0f;
        float dHigh = eHigh - prevHigh; if (dHigh < 0.0f) dHigh = 0.0f;
        prevFull = eFull; prevBass = eBass; prevHigh = eHigh;

        fullFlux[fi] = dFull * 1.0f + dBass * 1.6f + dHigh * 0.55f;
        bassFlux[fi] = dBass;
        rmsE[fi]     = eFull;
    }

    fclose(f);
    free(rawBuf);

    /* Adaptive local mean subtraction + normalize */
    float* env = (float*)calloc((size_t)nFrames, sizeof(float));
    float* bEnv = (float*)calloc((size_t)nFrames, sizeof(float));
    if (!env || !bEnv) {
        free(fullFlux); free(bassFlux); free(rmsE); free(env); free(bEnv);
        return false;
    }

    const int win = 20; /* 200 ms radius */
    float maxEnv = 1e-6f, maxBass = 1e-6f, maxRms = 1e-6f;
    for (int i = 0; i < nFrames; i++) {
        int a = i - win; if (a < 0) a = 0;
        int b = i + win; if (b >= nFrames) b = nFrames - 1;
        float mf = 0.0f, mb = 0.0f;
        int cnt = b - a + 1;
        for (int k = a; k <= b; k++) { mf += fullFlux[k]; mb += bassFlux[k]; }
        mf /= (float)cnt;
        mb /= (float)cnt;
        float vf = fullFlux[i] - mf * 0.85f;
        float vb = bassFlux[i] - mb * 0.85f;
        if (vf < 0.0f) vf = 0.0f;
        if (vb < 0.0f) vb = 0.0f;
        env[i] = vf;
        bEnv[i] = vb;
        if (vf > maxEnv) maxEnv = vf;
        if (vb > maxBass) maxBass = vb;
        if (rmsE[i] > maxRms) maxRms = rmsE[i];
    }

    for (int i = 0; i < nFrames; i++) {
        env[i] /= maxEnv;
        bEnv[i] /= maxBass;
        rmsE[i] /= maxRms;
    }

    free(fullFlux);
    free(bassFlux);
    out->env = env;
    out->bassEnv = bEnv;
    out->energy = rmsE;
    out->frames = nFrames;
    out->durationSec = (double)totalSamples / (double)rate;
    return true;
}

static double estimateBpmAndOffset(const AudioFeatures* af, double* outOffsetSec) {
    /* Lag range: 80..185 BPM at 100 Hz => lag = 6000 / bpm in [32.4, 75.0] frames */
    const int minLag = 32;
    const int maxLag = 76;
    double scores[80];
    memset(scores, 0, sizeof(scores));

    /* Use active portion of song (skip silent lead-in/out if long) */
    int startF = 0, endF = af->frames;
    while (startF < endF && af->energy[startF] < 0.08f) startF++;
    while (endF > startF + 100 && af->energy[endF - 1] < 0.08f) endF--;
    if (endF - startF < 100) { startF = 0; endF = af->frames; }
    if (endF - startF > 18000) endF = startF + 18000; /* analyze first 3 min */

    int bestLag = 50; /* 120 BPM fallback */
    double bestScore = -1.0;

    for (int lag = minLag; lag <= maxLag; lag++) {
        double sum = 0.0;
        int cnt = 0;
        for (int i = startF; i + lag < endF; i++) {
            double v1 = (double)af->env[i] + 0.5 * (double)af->bassEnv[i];
            double v2 = (double)af->env[i + lag] + 0.5 * (double)af->bassEnv[i + lag];
            sum += v1 * v2;
            cnt++;
        }
        /* Include harmonic reinforcement at 2x lag and 0.5x lag */
        double sum2 = 0.0;
        int cnt2 = 0;
        if (lag * 2 < endF - startF) {
            for (int i = startF; i + lag * 2 < endF; i++) {
                sum2 += (double)af->env[i] * (double)af->env[i + lag * 2];
                cnt2++;
            }
        }
        double raw = (cnt > 0 ? sum / cnt : 0.0) + 0.35 * (cnt2 > 0 ? sum2 / cnt2 : 0.0);
        double candBpm = 6000.0 / (double)lag;
        /* Mild log-normal preference centered around 130 BPM (typical dance/PIU tempo) */
        double logDiff = log(candBpm / 130.0);
        double prior = exp(-(logDiff * logDiff) / (2.0 * 0.32 * 0.32));
        scores[lag] = raw * (0.65 + 0.35 * prior);
        if (scores[lag] > bestScore) {
            bestScore = scores[lag];
            bestLag = lag;
        }
    }

    /* Parabolic interpolation around peak lag */
    double refinedLag = (double)bestLag;
    if (bestLag > minLag && bestLag < maxLag) {
        double sL = scores[bestLag - 1];
        double sC = scores[bestLag];
        double sR = scores[bestLag + 1];
        double denom = (sL - 2.0 * sC + sR);
        if (fabs(denom) > 1e-12) {
            double delta = 0.5 * (sL - sR) / denom;
            if (delta > -0.5 && delta < 0.5) refinedLag += delta;
        }
    }

    double bpm = 6000.0 / refinedLag;
    if (bpm < 70.0 || bpm > 220.0) bpm = 128.0;
    /* Snap very close to integer BPM (within 0.35) for rock-solid grid sync */
    double rounded = floor(bpm + 0.5);
    if (fabs(bpm - rounded) < 0.35) bpm = rounded;

    /* Find beat phase offset in [0, beatFrames) maximizing onset energy on beat grid */
    double beatFrames = 6000.0 / bpm;
    int steps = 120;
    double bestPhase = 0.0;
    double bestPhaseScore = -1.0;

    for (int st = 0; st < steps; st++) {
        double phase = (beatFrames * (double)st) / (double)steps;
        double sc = 0.0;
        for (int b = 0; ; b++) {
            int idx = (int)(phase + (double)b * beatFrames + 0.5);
            if (idx >= endF) break;
            if (idx >= startF) {
                sc += (double)af->env[idx] + 0.8 * (double)af->bassEnv[idx];
            }
        }
        if (sc > bestPhaseScore) {
            bestPhaseScore = sc;
            bestPhase = phase;
        }
    }

    /* Wait: advance phase past any leading silence so the first arrow isn't in silence */
    double offsetSec = bestPhase / 100.0;
    double beatSec = 60.0 / bpm;
    while (offsetSec + beatSec < (double)startF / 100.0) {
        offsetSec += beatSec;
    }

    if (outOffsetSec) *outOffsetSec = offsetSec;
    return bpm;
}

static uint32_t fnvHash(const char* s) {
    uint32_t h = 2166136261u;
    if (!s) return h;
    while (*s) {
        h ^= (unsigned char)*s++;
        h *= 16777619u;
    }
    return h;
}

static uint32_t rngNext(uint32_t* st) {
    uint32_t x = *st;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *st = x ? x : 0x9E3779B9u;
    return *st;
}

static float sampleFeatureWindow(const float* arr, int frames, double tSec, double halfWinSec) {
    int a = (int)((tSec - halfWinSec) * 100.0);
    int b = (int)((tSec + halfWinSec) * 100.0);
    if (a < 0) a = 0;
    if (b >= frames) b = frames - 1;
    if (b < a) return 0.0f;
    float mx = 0.0f;
    for (int i = a; i <= b; i++) if (arr[i] > mx) mx = arr[i];
    return mx;
}

/* Smooth Pump It Up 5-panel footwork pattern generator for one difficulty */
static bool generateDifficultyChart(const AudioFeatures* af,
                                    double bpm,
                                    double offsetSec,
                                    int diffLevel,     /* 0=NORMAL 1=HARD 2=CRAZY 3=DOUBLE 4=NIGHTMARE */
                                    uint32_t seed,
                                    StepChart* outChart) {
    memset(outChart, 0, sizeof(*outChart));
    const int beatSplit = 4; /* 16th-note resolution */
    const double spr = 60.0 / (bpm * (double)beatSplit);
    bool isDouble = (diffLevel == 3 || diffLevel == 4);
    int cols = isDouble ? 10 : 5;

    double playableSec = af->durationSec - offsetSec;
    if (playableSec < 1.0) playableSec = af->durationSec;
    uint32_t rowCount = (uint32_t)(playableSec / spr) + 4;
    if (rowCount < 16) rowCount = 16;
    if (rowCount > 40000) rowCount = 40000;

    StepRow* rows = (StepRow*)calloc(rowCount, sizeof(StepRow));
    if (!rows) return false;

    uint32_t rng = seed ^ ((uint32_t)diffLevel * 0x85EBCA6Bu + 0x27D4EB2Du);
    if (rng == 0) rng = 0x12345678u;

    /* Difficulty parameters */
    float threshBeat, thresh8th, thresh16th, jumpChance, holdChance;
    int minGapRows;
    switch (diffLevel) {
    case 0: /* NORMAL */
        threshBeat = 0.08f; thresh8th = 0.65f; thresh16th = 2.0f;
        jumpChance = 0.04f; holdChance = 0.14f; minGapRows = 2;
        break;
    case 1: /* HARD */
        threshBeat = 0.04f; thresh8th = 0.24f; thresh16th = 1.5f;
        jumpChance = 0.10f; holdChance = 0.13f; minGapRows = 2;
        break;
    case 2: /* CRAZY */
        threshBeat = 0.02f; thresh8th = 0.13f; thresh16th = 0.30f;
        jumpChance = 0.16f; holdChance = 0.10f; minGapRows = 1;
        break;
    case 3: /* DOUBLE (FREESTYLE) */
        threshBeat = 0.04f; thresh8th = 0.22f; thresh16th = 1.2f;
        jumpChance = 0.08f; holdChance = 0.12f; minGapRows = 2;
        break;
    default: /* NIGHTMARE (Double) */
        threshBeat = 0.02f; thresh8th = 0.12f; thresh16th = 0.28f;
        jumpChance = 0.14f; holdChance = 0.09f; minGapRows = 1;
        break;
    }

    int lastCol = isDouble ? 4 : 2;
    int prevCol = -1;
    int lastRowPlaced = -10;
    int activeHoldUntil[10];
    for (int c = 0; c < 10; c++) activeHoldUntil[c] = -1;

    /* Musical footwork adjacency orders (smooth crossover/twist friendly) */
    static const int k_singleNeighbors[5][4] = {
        { 1, 2, 3, 4 }, /* DL */
        { 2, 0, 3, 4 }, /* UL */
        { 1, 3, 0, 4 }, /* CN */
        { 2, 4, 1, 0 }, /* UR */
        { 3, 2, 1, 0 }, /* DR */
    };

    /* Leave 1-beat intro grace only if offsetSec < 0.5s? No, start right on detected beat! */
    for (uint32_t r = 0; r + 2 < rowCount; r++) {
        double t = offsetSec + (double)r * spr;
        if (t < 0.0 || t > af->durationSec - 0.5) continue;

        float onset = sampleFeatureWindow(af->env, af->frames, t, spr * 0.42);
        float bass  = sampleFeatureWindow(af->bassEnv, af->frames, t, spr * 0.42);
        float energy = sampleFeatureWindow(af->energy, af->frames, t, spr * 0.5);

        /* Skip dead silent sections (outro/pause) */
        if (energy < 0.05f && onset < 0.08f) continue;

        int subdiv = (int)(r % (uint32_t)beatSplit);
        bool place = false;
        if (subdiv == 0) {
            place = (onset >= threshBeat || energy >= 0.18f);
        } else if (subdiv == 2) {
            place = (onset >= thresh8th || (energy >= 0.65f && diffLevel >= 1 && bass >= 0.25f));
        } else {
            place = (onset >= thresh16th && energy >= 0.40f);
        }

        if (!place) continue;
        if ((int)r - lastRowPlaced < minGapRows) continue;

        /* Skip columns currently inside an active hold */
        int freeCols[10], freeCnt = 0;
        for (int c = 0; c < cols; c++) {
            if ((int)r > activeHoldUntil[c] + 1) freeCols[freeCnt++] = c;
        }
        if (freeCnt == 0) continue;

        /* Pick next panel with smooth footwork flow */
        int chosen = freeCols[0];
        if (!isDouble) {
            int startPick = (int)(rngNext(&rng) % 4);
            /* Prefer neighbors close to lastCol, avoid repeating prevCol/lastCol unless double hit */
            bool found = false;
            for (int tries = 0; tries < 4; tries++) {
                int cand = k_singleNeighbors[lastCol][(startPick + tries) & 3];
                if (cand == prevCol && (rngNext(&rng) % 100) < 60) continue;
                if ((int)r > activeHoldUntil[cand] + 1) {
                    chosen = cand;
                    found = true;
                    break;
                }
            }
            if (!found) chosen = freeCols[rngNext(&rng) % (uint32_t)freeCnt];
        } else {
            /* Double: smoothly walk across 0..9 */
            int dir = (rngNext(&rng) % 100 < 50) ? 1 : -1;
            int step = 1 + (int)(rngNext(&rng) % 2);
            int cand = lastCol + dir * step;
            if (cand < 0) cand = 1 + (int)(rngNext(&rng) % 2);
            if (cand >= 10) cand = 8 - (int)(rngNext(&rng) % 2);
            if ((int)r <= activeHoldUntil[cand] + 1)
                cand = freeCols[rngNext(&rng) % (uint32_t)freeCnt];
            chosen = cand;
        }

        /* Decide hold vs jump vs tap */
        float futureE = sampleFeatureWindow(af->energy, af->frames, t + spr * 2.0, spr * 0.5);
        float futureOn = sampleFeatureWindow(af->env, af->frames, t + spr * 2.0, spr * 0.4);
        bool wantHold = (subdiv == 0 || subdiv == 2) &&
                        futureE > 0.25f && futureOn < 0.25f &&
                        ((float)(rngNext(&rng) % 1000) / 1000.0f) < holdChance &&
                        (r + 6 < rowCount);
        bool wantJump = !wantHold && subdiv == 0 && (onset > 0.55f || bass > 0.55f) &&
                        ((float)(rngNext(&rng) % 1000) / 1000.0f) < jumpChance &&
                        freeCnt >= 2;

        if (wantHold) {
            uint32_t holdLen = (diffLevel == 0) ? 8 : (uint32_t)(4 + (rngNext(&rng) % 3) * 2);
            if (r + holdLen + 1 >= rowCount) {
                if (rowCount > r + 4) holdLen = 2;
                else wantHold = false;
            }
            if (wantHold) {
                *cellPtr(&rows[r], chosen) = NT_HOLD_H;
                for (uint32_t k = r + 1; k < r + holdLen; k++)
                    *cellPtr(&rows[k], chosen) = NT_HOLD_B;
                *cellPtr(&rows[r + holdLen], chosen) = NT_HOLD_T;
                activeHoldUntil[chosen] = (int)(r + holdLen);
            } else {
                *cellPtr(&rows[r], chosen) = NT_TAP;
            }
        } else {
            *cellPtr(&rows[r], chosen) = NT_TAP;
            if (wantJump) {
                int jCol = -1;
                if (!isDouble) {
                    /* Natural PIU jumps: DL+DR, UL+UR, DL+UR, UL+DR */
                    int pair = (chosen == 0) ? 4 : (chosen == 4) ? 0 :
                               (chosen == 1) ? 3 : (chosen == 3) ? 1 : (rngNext(&rng) & 1 ? 0 : 4);
                    if ((int)r > activeHoldUntil[pair] + 1) jCol = pair;
                } else {
                    int pair = (chosen < 5) ? (chosen + 1) : (chosen - 1);
                    if (pair >= 0 && pair < 10 && pair != chosen && (int)r > activeHoldUntil[pair] + 1)
                        jCol = pair;
                }
                if (jCol >= 0) *cellPtr(&rows[r], jCol) = NT_TAP;
            }
        }

        prevCol = lastCol;
        lastCol = chosen;
        lastRowPlaced = (int)r;
    }

    outChart->bpm = (float)bpm;
    outChart->beatPerMeasure = 4;
    outChart->beatSplit = (uint32_t)beatSplit;
    outChart->delay = (int32_t)llround(offsetSec * 100.0);
    outChart->rowCount = rowCount;
    outChart->rows = rows;
    outChart->panelCount = isDouble ? STEP_PANELS_DOUBLE : STEP_PANELS_SINGLE;
    outChart->hasSplit = false;
    outChart->segmentCount = 1;
    outChart->segments[0].bpm = (float)bpm;
    outChart->segments[0].beatPerMeasure = 4;
    outChart->segments[0].beatSplit = (uint32_t)beatSplit;
    outChart->segments[0].delay = outChart->delay;
    outChart->segments[0].rowStart = 0;
    outChart->segments[0].rowCount = rowCount;
    outChart->segments[0].speed = 0;
    outChart->segments[0].stopFlag = 0;

    if (!isDouble) mirrorSingleToHalf2(outChart);
    recountChartNotes(outChart);
    return YTSteps_ChartHasNotes(outChart);
}

bool YTSteps_GenerateFromWav(const char* wavPath, const char* videoId,
                             const char* title, StepSong* outSong,
                             YTStepResult* outRes) {
    memset(outSong, 0, sizeof(*outSong));
    if (outRes) memset(outRes, 0, sizeof(*outRes));

    AudioFeatures af;
    if (!readWavFeatures(wavPath, &af)) {
        if (outRes) snprintf(outRes->detail, sizeof(outRes->detail),
                             "Failed to analyze audio WAV '%s'", wavPath ? wavPath : "(null)");
        return false;
    }

    double offsetSec = 0.0;
    double bpm = estimateBpmAndOffset(&af, &offsetSec);
    uint32_t seed = fnvHash(videoId && *videoId ? videoId : title);

    if (title && *title)
        strncpy(outSong->title, title, sizeof(outSong->title) - 1);
    else if (videoId && *videoId)
        strncpy(outSong->title, videoId, sizeof(outSong->title) - 1);

    /* Map generated difficulties onto Step_SelectChart slots:
     * 0=PRACTICE, 1=NORMAL, 2=HARD, 3=NIGHTMARE, 4=CRAZY, 5=DOUBLE */
    bool ok = true;
    ok &= generateDifficultyChart(&af, bpm, offsetSec, 0, seed, &outSong->charts[1]);
    ok &= generateDifficultyChart(&af, bpm, offsetSec, 1, seed, &outSong->charts[2]);
    ok &= generateDifficultyChart(&af, bpm, offsetSec, 2, seed, &outSong->charts[4]);
    ok &= generateDifficultyChart(&af, bpm, offsetSec, 3, seed, &outSong->charts[5]);
    ok &= generateDifficultyChart(&af, bpm, offsetSec, 4, seed, &outSong->charts[3]);
    cloneChart(&outSong->charts[1], &outSong->charts[0]);
    outSong->chartCount = 6;

    free(af.env);
    free(af.bassEnv);
    free(af.energy);

    if (!ok) {
        Step_FreeSong(outSong);
        if (outRes) snprintf(outRes->detail, sizeof(outRes->detail),
                             "Audio too quiet or short to generate steps");
        return false;
    }

    if (outRes) {
        outRes->ok = true;
        outRes->sourceUsed = YT_STEP_AUDIO_GEN;
        outRes->detectedBpm = (float)bpm;
        outRes->offsetSec = (float)offsetSec;
        strncpy(outRes->format, "AUTO-GEN", sizeof(outRes->format) - 1);
        strncpy(outRes->filePath, wavPath, sizeof(outRes->filePath) - 1);
        snprintf(outRes->detail, sizeof(outRes->detail),
                 "Auto-charted from audio (%.1f BPM, offset %.2fs)", bpm, offsetSec);
    }
    return true;
}

/* ---------------------------------------------------------------------------
 * Pump It Up Zero chart matcher (YT_STEP_ZERO_MAP)
 * ------------------------------------------------------------------------- */
static void normalizeAlphaNum(const char* in, char* out, size_t outSize) {
    if (!out || outSize == 0) return;
    out[0] = '\0';
    if (!in) return;
    size_t j = 0;
    bool prevSpace = true;
    for (size_t i = 0; in[i] && j + 1 < outSize; i++) {
        unsigned char c = (unsigned char)in[i];
        if (isalnum(c)) {
            out[j++] = (char)tolower(c);
            prevSpace = false;
        } else if (!prevSpace) {
            out[j++] = ' ';
            prevSpace = true;
        }
    }
    while (j > 0 && out[j - 1] == ' ') j--;
    out[j] = '\0';
}

static bool containsWord(const char* haystack, const char* needle) {
    if (!haystack || !needle || !*needle) return false;
    size_t nl = strlen(needle);
    const char* p = haystack;
    while ((p = strstr(p, needle)) != NULL) {
        bool leftOk = (p == haystack || p[-1] == ' ');
        bool rightOk = (p[nl] == '\0' || p[nl] == ' ');
        if (leftOk && rightOk) return true;
        p++;
    }
    return false;
}

int YTSteps_MatchZeroSongId(const char* gameDir, const char* videoId,
                            const char* title, int explicitZeroId) {
    if (explicitZeroId > 0) return explicitZeroId;

    /* Check user-editable YOUTUBE/zero_map.txt */
    if (gameDir && *gameDir) {
        char mapPath[512];
        snprintf(mapPath, sizeof(mapPath), "%s/YOUTUBE/zero_map.txt", gameDir);
        FILE* f = fopen(mapPath, "r");
        if (f) {
            char line[512];
            char normTitle[256] = "";
            normalizeAlphaNum(title, normTitle, sizeof(normTitle));
            while (fgets(line, sizeof(line), f)) {
                trimInPlace(line);
                if (!line[0] || line[0] == '#') continue;
                char* eq = strchr(line, '=');
                if (eq) {
                    *eq = '\0';
                    char key[256], val[64];
                    strncpy(key, line, sizeof(key) - 1); key[sizeof(key) - 1] = '\0';
                    strncpy(val, eq + 1, sizeof(val) - 1); val[sizeof(val) - 1] = '\0';
                    trimInPlace(key); trimInPlace(val);
                    int id = (int)strtol(val, NULL, 16);
                    if (id > 0 && videoId && _stricmp(key, videoId) == 0) {
                        fclose(f); return id;
                    }
                    char normKey[256];
                    normalizeAlphaNum(key, normKey, sizeof(normKey));
                    if (id > 0 && normKey[0] && strstr(normTitle, normKey) != NULL) {
                        fclose(f); return id;
                    }
                } else {
                    char vid[64], val[64];
                    if (sscanf(line, "%63s %63s", vid, val) == 2) {
                        int id = (int)strtol(val, NULL, 16);
                        if (id > 0 && videoId && _stricmp(vid, videoId) == 0) {
                            fclose(f); return id;
                        }
                    }
                }
            }
            fclose(f);
        }
    }

    if (!title || !*title) return -1;

    char normTitle[256];
    normalizeAlphaNum(title, normTitle, sizeof(normTitle));
    if (!normTitle[0]) return -1;

    int bestId = -1;
    int bestScore = 0;

    for (int i = 0; i < EX_SONG_COUNT; i++) {
        const ExceedSong* e = &g_exSongs[i];
        int score = 0;

        char hexId[16];
        snprintf(hexId, sizeof(hexId), "%x", (unsigned)e->id);
        if (strlen(hexId) >= 3 && containsWord(normTitle, hexId))
            score += 40;

        char nEn[128], nKr[128], nArt[128];
        normalizeAlphaNum(e->titleEn, nEn, sizeof(nEn));
        normalizeAlphaNum(e->titleKr, nKr, sizeof(nKr));
        normalizeAlphaNum(e->artistEn, nArt, sizeof(nArt));

        if (nEn[0]) {
            size_t len = strlen(nEn);
            if (strcmp(normTitle, nEn) == 0) score += 100;
            else if (len >= 4 && containsWord(normTitle, nEn)) score += 60 + (int)len;
            else if (len <= 3 && nArt[0] && containsWord(normTitle, nEn) && containsWord(normTitle, nArt))
                score += 70;
        }
        if (nKr[0] && strcmp(nKr, nEn) != 0) {
            size_t len = strlen(nKr);
            if (strcmp(normTitle, nKr) == 0) score += 100;
            else if (len >= 4 && containsWord(normTitle, nKr)) score += 60 + (int)len;
        }
        if (score > 0 && nArt[0] && strlen(nArt) >= 3 && containsWord(normTitle, nArt)) {
            score += 25;
        }
        /* Prefer base songs over Another variants unless "(a)" or "another" appears */
        if (score > 0 && e->channel == EX_CH_ANOTHER &&
            !containsWord(normTitle, "another") && !containsWord(normTitle, "a")) {
            score -= 5;
        }

        if (score > bestScore) {
            bestScore = score;
            bestId = (int)e->id;
        }
    }

    return (bestScore >= 40) ? bestId : -1;
}

bool YTSteps_LoadZeroChart(const char* gameDir, int zeroSongId,
                           StepSong* outSong, YTStepResult* outRes) {
    if (zeroSongId <= 0 || !outSong) return false;
    char stxPath[512];
    snprintf(stxPath, sizeof(stxPath), "%s/STEP/%X.STX", gameDir, (unsigned)zeroSongId);
    if (!Step_LoadSong(stxPath, outSong)) {
        /* Try Song_DataId fallback via Song_BaseId if present */
        int base = Song_BaseId(zeroSongId);
        if (base > 0 && base != zeroSongId) {
            snprintf(stxPath, sizeof(stxPath), "%s/STEP/%X.STX", gameDir, (unsigned)base);
            if (!Step_LoadSong(stxPath, outSong)) return false;
        } else {
            return false;
        }
    }
    ensureFallbackChartSlots(outSong);
    if (outRes) {
        memset(outRes, 0, sizeof(*outRes));
        outRes->ok = true;
        outRes->sourceUsed = YT_STEP_ZERO_MAP;
        outRes->matchedZeroId = zeroSongId;
        outRes->detectedBpm = outSong->charts[1].bpm;
        outRes->offsetSec = (float)(outSong->charts[1].delay / 100.0);
        strncpy(outRes->format, "ZERO-STX", sizeof(outRes->format) - 1);
        strncpy(outRes->filePath, stxPath, sizeof(outRes->filePath) - 1);
        snprintf(outRes->detail, sizeof(outRes->detail),
                 "Mapped to Zero chart %X (%s)", (unsigned)zeroSongId,
                 outSong->title[0] ? outSong->title : "STX");
    }
    return true;
}

/* ---------------------------------------------------------------------------
 * Master resolver implementing all 4 options
 * ------------------------------------------------------------------------- */
bool YTSteps_Resolve(const char* gameDir,
                     const char* videoId,
                     const char* title,
                     const char* wavPath,
                     const char* explicitStepPath,
                     int         explicitZeroId,
                     YTStepSource source,
                     StepSong*   outSong,
                     YTStepResult* outRes) {
    memset(outSong, 0, sizeof(*outSong));
    if (outRes) memset(outRes, 0, sizeof(*outRes));

    if (source < 0 || source >= YT_STEP_SOURCE_COUNT)
        source = YT_STEP_AUTO_BEST;

    char foundPath[512] = "";

    switch (source) {
    case YT_STEP_AUTO_BEST:
        if (YTSteps_FindLocalFile(gameDir, videoId, title, explicitStepPath, foundPath, sizeof(foundPath))) {
            if (YTSteps_LoadFile(foundPath, outSong, outRes)) {
                if (outRes) outRes->sourceUsed = YT_STEP_AUTO_BEST;
                return true;
            }
        }
        if (wavPath && *wavPath && YTSteps_GenerateFromWav(wavPath, videoId, title, outSong, outRes)) {
            if (outRes) outRes->sourceUsed = YT_STEP_AUTO_BEST;
            return true;
        }
        if (outRes) snprintf(outRes->detail, sizeof(outRes->detail),
                             "No local step file found and audio auto-gen failed");
        return false;

    case YT_STEP_AUDIO_GEN:
        if (!wavPath || !*wavPath) {
            if (outRes) snprintf(outRes->detail, sizeof(outRes->detail),
                                 "Audio WAV missing for auto-generation");
            return false;
        }
        return YTSteps_GenerateFromWav(wavPath, videoId, title, outSong, outRes);

    case YT_STEP_LOCAL_FILE:
        if (!YTSteps_FindLocalFile(gameDir, videoId, title, explicitStepPath, foundPath, sizeof(foundPath))) {
            if (outRes) snprintf(outRes->detail, sizeof(outRes->detail),
                                 "No local step file (.stx/.ssc/.sm/.ucs) found for '%s'",
                                 videoId && *videoId ? videoId : (title ? title : "?"));
            return false;
        }
        if (!YTSteps_LoadFile(foundPath, outSong, outRes)) {
            if (outRes) snprintf(outRes->detail, sizeof(outRes->detail),
                                 "Failed to parse step file '%s'", foundPath);
            return false;
        }
        return true;

    case YT_STEP_ZERO_MAP: {
        int zid = YTSteps_MatchZeroSongId(gameDir, videoId, title, explicitZeroId);
        if (zid <= 0) {
            if (outRes) snprintf(outRes->detail, sizeof(outRes->detail),
                                 "No PIU Zero song matched '%s' (add to YOUTUBE/zero_map.txt)",
                                 title && *title ? title : (videoId ? videoId : "?"));
            return false;
        }
        if (!YTSteps_LoadZeroChart(gameDir, zid, outSong, outRes)) {
            if (outRes) snprintf(outRes->detail, sizeof(outRes->detail),
                                 "Matched Zero ID %X but STEP/%X.STX (or STEP.DAT) not found",
                                 (unsigned)zid, (unsigned)zid);
            return false;
        }
        return true;
    }

    default:
        return false;
    }
}
