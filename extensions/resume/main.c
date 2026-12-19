/* SPDX-License-Identifier: GPL-3.0-only */

/* Main Menu rows that resume the last unfinished podcast or audiobook.
 * Each row stays hidden until it is enabled and a matching unfinished item
 * exists. Settings > Main Menu flips the shown flag; that toggle is the
 * enable control. */

#include "osos-2.0.5.h"
#include "rv_api.h"
#include "rv_media.h"
#include "rv_menus.h"
#include "rv_ui.h"
#include <stddef.h>

enum {
    KEY_PODCAST = 1,
    KEY_AUDIOBOOK,
    KEY_PODCAST_SHOWN,
    KEY_AUDIOBOOK_SHOWN,
};

enum { KIND_PODCAST, KIND_AUDIOBOOK };

enum { REFRESH_MS = 2000 };

static rv_extension_handle self;
static struct rv_timer *refresh_timer;
static void *library_model;
static int refreshing;

struct candidate {
    uint64_t dbid;
    uint32_t bookmark_ms;
    uint32_t last_played;
    int found;
};

static uint32_t flags_1c(const void *record)
{
    return RV_FIELD(record, MediaRecord_flags_1c, uint32_t);
}

static uint8_t flags_8f(const void *record)
{
    return RV_FIELD(record, MediaRecord_flags_8f, uint8_t);
}

static int record_skipped(const void *record)
{
    return (flags_1c(record) & MediaRecordFlags1C_Deleted) ||
           (flags_8f(record) & MediaRecordFlags8F_Unplayable);
}

static uint32_t record_kind(const void *record)
{
    return RV_FIELD(record, MediaRecord_media_kind, uint32_t);
}

static int kind_matches(int kind, struct MediaItem *item, const void *record)
{
    uint32_t bits = record_kind(record);
    if (kind == KIND_AUDIOBOOK)
        return MediaItem_HasKind8(item) || (bits & MediaKind_Audiobook);
    return (bits & (MediaKind_Podcast | MediaKind_ITunesU)) ||
           MediaItem_HasKind200000(item);
}

/* MediaItem_GetLastPlayed loads this field as a Mac/HFS timestamp. */
static uint32_t last_played_of(const void *record)
{
    return RV_FIELD(record, MediaRecord_last_played, uint32_t);
}

static uint64_t dbid_of(const void *record)
{
    uint64_t id = 0;
    const uint8_t *bytes = (const uint8_t *)record + MediaRecord_dbid;
    for (unsigned i = 0; i < sizeof id; i++)
        id |= (uint64_t)bytes[i] << (8 * i);
    return id;
}

/* Player locked. Same rule as Progress Indicator. */
static int in_progress(struct MediaItem *item, void *player, uint32_t *position_ms)
{
    if (!rv_item_valid(item) ||
        !rv_item_value(item, MediaItem_remembers_position_method))
        return 0;
    uint32_t start = rv_item_value(item, MediaItem_start_time_method);
    uint32_t end = rv_item_value(item, MediaItem_stop_time_method);
    if (!end)
        end = rv_item_value(item, MediaItem_duration_method);
    if (end <= start)
        return 0;
    uint32_t position = rv_item_value(item, MediaItem_bookmark_method);
    if (RV_FIELD(player, MediaPlayer_current_track, void *))
        rv_player_position_of(player, item, &position);
    if (position_ms)
        *position_ms = position;
    return position > start && position < end;
}

static void drop_library_model(void)
{
    if (!library_model)
        return;
    LibraryBrowser_Destroy(library_model);
    library_model = NULL;
}

static void *track_data_of_model(void *model)
{
    void *browser = model ? RV_FIELD(model, LibraryBrowser_browser, void *) : NULL;
    void *owner = browser ? MediaBrowser_GetOwner(browser) : NULL;
    void *track_data =
        owner ? RV_FIELD(owner, MediaBrowser_track_data, void *) : NULL;
    if (!track_data && browser)
        track_data = RV_FIELD(browser, MediaBrowser_track_data, void *);
    return track_data && TrackData_IsValid(track_data) ? track_data : NULL;
}

static void *library_track_data(void)
{
    void *track_data = track_data_of_model(library_model);
    if (track_data)
        return track_data;
    drop_library_model();
    library_model = LibraryBrowser_Create(LibraryBrowserOwnership_Main);
    track_data = track_data_of_model(library_model);
    if (!track_data)
        drop_library_model();
    return track_data;
}

static void consider(struct candidate *best, const void *record, uint32_t bookmark_ms)
{
    uint32_t played = last_played_of(record);
    if (best->found && played <= best->last_played)
        return;
    best->dbid = dbid_of(record);
    best->bookmark_ms = bookmark_ms;
    best->last_played = played;
    best->found = 1;
}

/* Player locked. */
static void scan_kind(int kind, void *player, void *track_data, struct candidate *best)
{
    uint32_t storage[MediaItem_bytes / 4];
    struct MediaItem *item = (struct MediaItem *)storage;
    unsigned n = RV_FIELD(track_data, TrackData_record_count, uint32_t);
    void *record = RV_FIELD(track_data, TrackData_records, void *);

    *best = (struct candidate){0};
    for (; n && record; --n, record = RV_FIELD(record, MediaRecord_next, void *)) {
        uint32_t position = 0;
        if (record_skipped(record))
            continue;
        MediaItem_InitFromRecord(item, record, 0);
        if (!kind_matches(kind, item, record) ||
            !in_progress(item, player, &position)) {
            MediaItem_Destroy(item);
            continue;
        }
        consider(best, record, position);
        MediaItem_Destroy(item);
    }
}

static void set_bool(uint16_t key, int on)
{
    if (rv_setting_get_int(self, key) != on)
        rv_setting_set_int(self, key, on);
}

static void refresh_rows(void *arg)
{
    void *track_data;
    void *player;
    struct candidate podcast = {0};
    struct candidate audiobook = {0};
    int podcast_on;
    int audiobook_on;

    (void)arg;
    if (refreshing)
        return;
    refreshing = 1;
    podcast_on = rv_setting_get_int(self, KEY_PODCAST) != 0;
    audiobook_on = rv_setting_get_int(self, KEY_AUDIOBOOK) != 0;
    if (podcast_on || audiobook_on) {
        track_data = library_track_data();
        if (track_data) {
            player = rv_player_lock();
            if (podcast_on)
                scan_kind(KIND_PODCAST, player, track_data, &podcast);
            if (audiobook_on)
                scan_kind(KIND_AUDIOBOOK, player, track_data, &audiobook);
            rv_player_unlock(player);
        }
    }
    set_bool(KEY_PODCAST_SHOWN, podcast_on && podcast.found);
    set_bool(KEY_AUDIOBOOK_SHOWN, audiobook_on && audiobook.found);
    refreshing = 0;
}

static void push_now_playing(const struct rv_context *ctx)
{
    void *created = ControllerRegistry_InvokeControllerFactory(
        UI_GetControllerRegistry(), "TMediaNowPlayingCntlr", "TMediaNowPlayingCntlr");
    if (created)
        rv_controller_push(ctx->controller, created);
}

static int current_is(void *player, uint64_t dbid)
{
    uint32_t storage[MediaItem_bytes / 4];
    struct MediaItem *item = (struct MediaItem *)storage;
    int match = 0;
    rv_player_current(player, item);
    if (rv_item_valid(item)) {
        void *record = RV_FIELD(item, MediaItem_record, void *);
        match = record && dbid_of(record) == dbid;
    }
    MediaItem_Destroy(item);
    return match;
}

/* Player locked. Follows Music Recap's queue_song path, starting at bookmark. */
static int play_dbid(void *player, uint64_t dbid, uint32_t bookmark_ms)
{
    void *view;
    struct MediaList *list;
    void *track_data;
    unsigned n;
    void *record;

    MediaPlayer_InitializePlaybackList(player, 0, 3);
    view = (uint8_t *)player + MediaPlayer_playback_view;
    if (!MediaListView_IsValid(view))
        return 0;
    list = RV_FIELD(view, MediaListView_list, struct MediaList *);
    track_data = RV_FIELD(list, MediaList_track_data, void *);
    if (!track_data || !TrackData_IsValid(track_data))
        return 0;
    n = RV_FIELD(track_data, TrackData_record_count, uint32_t);
    record = RV_FIELD(track_data, TrackData_records, void *);
    for (; n && record; --n, record = RV_FIELD(record, MediaRecord_next, void *)) {
        struct MediaEntry *cursor[2];
        struct MediaEntry *entry;
        if (dbid_of(record) != dbid)
            continue;
        cursor[0] = RV_FIELD(list, MediaList_root, struct MediaEntry *);
        cursor[1] = NULL;
        TrackData_AcquireStringCaches(track_data);
        entry = MediaList_AddRecordEntry(list, record, cursor);
        TrackData_ReleaseStringCaches(track_data);
        if (!entry)
            return 0;
        MediaPlayer_ClearPreparedTrack(player);
        Audio_SetPlaybackSource(RV_FIELD(player, MediaPlayer_playback_source, void *));
        MediaPlayer_PlayIndex(player, 0, 0, bookmark_ms, 0);
        return 1;
    }
    return 0;
}

static void resume_kind(const struct rv_context *ctx, int kind)
{
    void *track_data;
    void *player;
    struct candidate chosen = {0};
    uint32_t position = 0;
    int started = 0;

    track_data = library_track_data();
    if (!track_data) {
        refresh_rows(NULL);
        return;
    }
    player = rv_player_lock();
    scan_kind(kind, player, track_data, &chosen);
    if (chosen.found && current_is(player, chosen.dbid)) {
        uint32_t storage[MediaItem_bytes / 4];
        struct MediaItem *item = (struct MediaItem *)storage;
        rv_player_current(player, item);
        if (in_progress(item, player, &position)) {
            started = 1;
            if (!MediaPlayer_IsPlaying(player)) {
                if (MediaPlayer_IsPaused(player)) {
                    if (position != chosen.bookmark_ms)
                        MediaPlayer_Seek(player, chosen.bookmark_ms);
                    MediaPlayer_TogglePlayback(player);
                } else {
                    started = play_dbid(player, chosen.dbid, chosen.bookmark_ms);
                }
            }
        }
        MediaItem_Destroy(item);
    } else if (chosen.found) {
        started = play_dbid(player, chosen.dbid, chosen.bookmark_ms);
    }
    rv_player_unlock(player);
    refresh_rows(NULL);
    if (started)
        push_now_playing(ctx);
}

static void resume_podcast(const struct rv_context *ctx)
{
    resume_kind(ctx, KIND_PODCAST);
}

static void resume_audiobook(const struct rv_context *ctx)
{
    resume_kind(ctx, KIND_AUDIOBOOK);
}

static void changed(uint16_t key)
{
    /* Settings > Main Menu writes the shown flag. Keep the enable bool in
     * step unless this change came from refresh_rows hiding an empty row. */
    if (!refreshing) {
        if (key == KEY_PODCAST_SHOWN)
            set_bool(KEY_PODCAST, rv_setting_get_int(self, KEY_PODCAST_SHOWN) != 0);
        else if (key == KEY_AUDIOBOOK_SHOWN)
            set_bool(KEY_AUDIOBOOK,
                     rv_setting_get_int(self, KEY_AUDIOBOOK_SHOWN) != 0);
    }
    refresh_rows(NULL);
    if (key == RV_SETTING_KEY_ALL && !refresh_timer)
        refresh_timer = rv_timer_start(self, REFRESH_MS, 1, refresh_rows, NULL);
}

static void unload(void)
{
    rv_timer_cancel(self, &refresh_timer);
    drop_library_model();
}

static const struct rv_setting settings[] = {
    RV_SETTING_BOOL(KEY_PODCAST, RV_TEXT(resume_podcast), 0),
    RV_SETTING_BOOL(KEY_AUDIOBOOK, RV_TEXT(resume_audiobook), 0),
    RV_SETTING_BOOL(KEY_PODCAST_SHOWN, 0, 0),
    RV_SETTING_BOOL(KEY_AUDIOBOOK_SHOWN, 0, 0),
};

static const struct rv_menu_entry entries[] = {
    RV_MENU_ENTRY(RV_MENU_SETTINGS, RV_SETTINGS_LEGAL,
                  RV_ROW_SETTING(RV_TEXT(resume_podcast), KEY_PODCAST)),
    RV_MENU_ENTRY(RV_MENU_SETTINGS, RV_SETTINGS_LEGAL,
                  RV_ROW_SETTING(RV_TEXT(resume_audiobook), KEY_AUDIOBOOK)),
    RV_MENU_ENTRY(RV_MENU_MAIN, RV_MAIN_PODCASTS,
                  RV_ROW_ACTION(RV_TEXT(resume_podcast), resume_podcast),
                  .shown_by = KEY_PODCAST_SHOWN, .preview = RV_PREVIEW_MUSIC),
    RV_MENU_ENTRY(RV_MENU_MAIN, RV_MAIN_AUDIOBOOKS,
                  RV_ROW_ACTION(RV_TEXT(resume_audiobook), resume_audiobook),
                  .shown_by = KEY_AUDIOBOOK_SHOWN, .preview = RV_PREVIEW_MUSIC),
};

static const struct rv_descriptor extension = {
    .size = sizeof extension,
    .unload = unload,
    .setting_changed = changed,
    RV_SETTINGS(settings),
    RV_ENTRIES(entries),
};

const struct rv_descriptor *rv_module_entry(rv_extension_handle handle)
{
    self = handle;
    return &extension;
}
