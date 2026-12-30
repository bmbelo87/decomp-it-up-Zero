#ifndef YT_STEPS_H
#define YT_STEPS_H

#include "step.h"
#include <stdbool.h>
#include <stddef.h>

/* All 4 step-source options selectable when picking a YouTube video.
 * Default is YT_STEP_AUTO_BEST (option 1). */
typedef enum {
    YT_STEP_AUTO_BEST   = 0,  /* 1 (Default): Local step file if found, else audio auto-gen */
    YT_STEP_AUDIO_GEN   = 1,  /* 2: Auto-generate 5-panel charts from audio (BPM + onset DSP) */
    YT_STEP_LOCAL_FILE  = 2,  /* 3: Load matching local step file (.stx/.ssc/.sm/.ucs) only */
    YT_STEP_ZERO_MAP    = 3,  /* 4: Map YouTube video to original PIU Zero .STX by ID/title */
    YT_STEP_SOURCE_COUNT = 4
} YTStepSource;

typedef struct {
    bool         ok;
    YTStepSource sourceUsed;
    int          matchedZeroId;     /* >0 when YT_STEP_ZERO_MAP matched a Zero song */
    float        detectedBpm;
    float        offsetSec;
    char         format[16];        /* "STX", "SSC", "SM", "UCS", "AUTO-GEN", "ZERO-STX" */
    char         detail[256];       /* human-readable origin or error message */
    char         filePath[512];     /* loaded file path when applicable */
} YTStepResult;

/* Human-readable short & long labels for the UI */
const char* YTSteps_SourceName(YTStepSource src);
const char* YTSteps_SourceDesc(YTStepSource src);

/* Sanitize a title into a filesystem-safe stem for matching local step files. */
void YTSteps_SanitizeName(const char* in, char* out, size_t outSize);

/* Find a matching local step file (.stx/.ssc/.sm/.ucs) for a video.
 * Checks explicitPath (if non-empty), YOUTUBE/cache/<id>/steps.*,
 * YOUTUBE/steps/<id>.*, and YOUTUBE/steps/<sanitized_title>.*. */
bool YTSteps_FindLocalFile(const char* gameDir, const char* videoId,
                           const char* title, const char* explicitPath,
                           char* outPath, size_t outSize);

/* Load a .STX, .SM, .SSC, or .UCS file into StepSong. */
bool YTSteps_LoadFile(const char* path, StepSong* outSong, YTStepResult* outRes);

/* Generate 5 playable Pump It Up charts (NORMAL, HARD, CRAZY, DOUBLE, NIGHTMARE,
 * plus PRACTICE copy at index 0) directly from a PCM WAV file using multi-band
 * onset detection, autocorrelation BPM estimation, and beat phase alignment. */
bool YTSteps_GenerateFromWav(const char* wavPath, const char* videoId,
                             const char* title, StepSong* outSong,
                             YTStepResult* outRes);

/* Find a Pump It Up Zero song ID matching a YouTube video (explicit ID,
 * YOUTUBE/zero_map.txt entry, hex ID in title, or normalized title/artist match). */
int YTSteps_MatchZeroSongId(const char* gameDir, const char* videoId,
                            const char* title, int explicitZeroId);

/* Check if a Zero song ID's .STX file is accessible (disk STEP/ or STEP.DAT). */
bool YTSteps_LoadZeroChart(const char* gameDir, int zeroSongId,
                           StepSong* outSong, YTStepResult* outRes);

/* Master resolver implementing all 4 step-source options. */
bool YTSteps_Resolve(const char* gameDir,
                     const char* videoId,
                     const char* title,
                     const char* wavPath,
                     const char* explicitStepPath,
                     int         explicitZeroId,
                     YTStepSource source,
                     StepSong*   outSong,
                     YTStepResult* outRes);

/* Clone a StepSong (deep-copy row arrays) so gameplay can freely mutate/free its copy. */
bool YTSteps_CloneSong(const StepSong* src, StepSong* dst);

/* Helper: check whether a StepChart has at least one note. */
bool YTSteps_ChartHasNotes(const StepChart* c);

/* Parse optional explicit chart file formats directly (exposed for unit testing). */
bool YTSteps_LoadSM(const char* path, StepSong* outSong, YTStepResult* outRes);
bool YTSteps_LoadUCS(const char* path, StepSong* outSong, YTStepResult* outRes);

#endif
