#ifndef YOUTUBE_H
#define YOUTUBE_H

#include "yt_steps.h"
#include <stdbool.h>
#include <stddef.h>

#define YT_MAX_ENTRIES   128
#define YT_URL_MAX       512
#define YT_ID_LEN        12   /* 11-char YouTube ID + NUL */
#define YT_VIDEO_W       640
#define YT_VIDEO_H       480
#define YT_VIDEO_FPS     30.0

typedef struct {
    char         videoId[YT_ID_LEN];
    char         url[YT_URL_MAX];
    char         title[160];
    char         uploader[96];
    char         stepPath[512];   /* optional explicit local step file */
    int          zeroId;          /* optional explicit Zero song ID (hex) */
    YTStepSource defaultSource;   /* default: YT_STEP_AUTO_BEST (option 1) */
    int          durationSec;
    bool         cached;
    bool         hasLocalStep;
    bool         fromPlaylist;
} YTEntry;

/* Initialization / shutdown */
void YT_Init(void);
void YT_Shutdown(void);

/* Ensure g_game.songDB has standard modes so gameplay works without arcade assets */
void YT_EnsureSongDB(void);

/* URL / ID parsing & strict validation (anti-injection) */
bool YT_IsValidVideoId(const char* id);
bool YT_ExtractVideoId(const char* input, char outId[YT_ID_LEN]);

/* Menu state hooks (STATE_YOUTUBE_MENU) */
void YT_MenuEnter(void);
void YT_MenuUpdate(float dt);
void YT_MenuRender(void);
bool YT_MenuKeyEvent(int ch, int vk, bool ctrl);
bool YT_MenuIsActive(void);
bool YT_MenuTextFocused(void);

/* Direct launch (from console / CLI / menu) */
bool YT_StartUrl(const char* urlOrId, const char* modeName, YTStepSource source,
                 const char* explicitStepPath, int explicitZeroId);
void YT_CancelLoad(void);

/* Active YouTube gameplay session queries */
bool YT_IsSessionActive(void);
void YT_EndSession(void);
bool YT_TakeLoadedSong(StepSong* outSong);
const char* YT_GetSessionTitle(void);
const char* YT_GetSessionStepBadge(void);
const char* YT_GetSessionVideoId(void);
const YTStepResult* YT_GetSessionStepResult(void);

/* Video decoder / renderer synced to song audio time */
bool YT_VideoOpen(const char* mp4Path);
void YT_VideoClose(void);
bool YT_VideoIsOpen(void);
void YT_VideoUpdate(double songTimeSec);
void YT_VideoRender(void);

/* Background loader tick (called from Game_Update when loading) */
void YT_PollLoader(void);
bool YT_IsLoading(void);

/* Tool availability checks */
bool YT_HasYtDlp(void);
bool YT_HasFfmpeg(void);

/* Playlist & cache refresh */
void YT_RefreshList(void);

/* CLI helper: store initial launch URL from argv (started on first frame) */
void YT_SetCliLaunch(const char* urlOrId, const char* modeName, YTStepSource source);
bool YT_HasPendingCliLaunch(void);
void YT_RunPendingCliLaunch(void);

/* Default step source getter/setter (option 1 = YT_STEP_AUTO_BEST) */
YTStepSource YT_GetDefaultStepSource(void);
void YT_SetDefaultStepSource(YTStepSource src);

/* GameState to return to after exiting YouTube menu or finishing a YT song */
void YT_SetReturnState(int state);
int  YT_GetReturnState(void);

#endif
