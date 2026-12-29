#include "sounds.h"

#include <gio/gio.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <string.h>

#define MAX_PLAYING 4
#define REPEAT_US (80 * G_TIME_SPAN_MILLISECOND)
#define SPARE_SECONDS 3

typedef struct playback {
    sounds *owner;
    clip *audio;
    struct pw_stream *stream;
    struct spa_hook listener;
    guint removal;
    guint limit;
    gboolean loop;
    /* Only the audio thread touches these two. */
    gsize position;
    gboolean finished;
} playback;

struct sounds {
    struct pw_core *core;
    GPtrArray *playing;
    playback *ringing;
    GHashTable *kept;
    char *last;
    gint64 last_time;
};

static void playback_free(gpointer data)
{
    playback *self = data;
    if (self->removal)
        g_source_remove(self->removal);
    if (self->limit)
        g_source_remove(self->limit);
    if (self->stream)
        pw_stream_destroy(self->stream);
    clip_unref(self->audio);
    g_free(self);
}

static gboolean remove_playback(gpointer data)
{
    playback *self = data;
    self->removal = 0;
    sounds *owner = self->owner;
    if (owner->ringing == self) {
        owner->ringing = NULL;
        playback_free(self);
    } else {
        g_ptr_array_remove(owner->playing, self);
    }
    return G_SOURCE_REMOVE;
}

static void remove_later(playback *self)
{
    if (!self->removal)
        self->removal = g_idle_add(remove_playback, self);
}

/* No output turned up, or it stopped taking sound. Playing this later would make no sense. */
static gboolean too_late(gpointer data)
{
    playback *self = data;
    self->limit = 0;
    remove_later(self);
    return G_SOURCE_REMOVE;
}

/* The audio thread: nothing in here may wait or allocate. */
static void on_process(void *data)
{
    playback *self = data;
    struct pw_buffer *buffer = pw_stream_dequeue_buffer(self->stream);
    if (!buffer)
        return;
    struct spa_data *out = &buffer->buffer->datas[0];
    gsize frame = self->audio->channels * sizeof(gint16);
    gsize room = out->data ? out->maxsize / frame : 0;
    if (buffer->requested)
        room = MIN(room, buffer->requested);
    room *= frame;
    gsize written = 0;
    gboolean ended = FALSE;
    while (written < room && !self->finished) {
        gsize length = MIN(room - written, self->audio->size - self->position);
        memcpy((guint8 *)out->data + written, (const guint8 *)self->audio->samples + self->position, length);
        written += length;
        self->position += length;
        if (self->position == self->audio->size) {
            self->position = 0;
            ended = self->finished = !self->loop;
        }
    }
    out->chunk->offset = 0;
    out->chunk->stride = (int32_t)frame;
    out->chunk->size = (uint32_t)written;
    pw_stream_queue_buffer(self->stream, buffer);
    if (ended)
        pw_stream_flush(self->stream, true);
}

static void on_drained(void *data)
{
    remove_later(data);
}

static void on_state_changed(void *data, enum pw_stream_state old, enum pw_stream_state state, const char *error)
{
    (void)old;
    if (state != PW_STREAM_STATE_ERROR)
        return;
    g_warning("A sound could not be played: %s", error ? error : "unknown reason");
    remove_later(data);
}

static void on_destroy(void *data)
{
    playback *self = data;
    spa_hook_remove(&self->listener);
    self->stream = NULL;
}

static const struct pw_stream_events stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .destroy = on_destroy,
    .state_changed = on_state_changed,
    .process = on_process,
    .drained = on_drained,
};

static playback *start(sounds *self, const char *name, clip *audio, gboolean loop, GError **error)
{
    playback *item = g_new0(playback, 1);
    item->owner = self;
    item->audio = audio;
    item->loop = loop;
    item->stream = pw_stream_new(self->core, name, pw_properties_new(
        PW_KEY_NODE_NAME, SOUNDS_NODE_NAME,
        PW_KEY_NODE_DESCRIPTION, "OpenWave sounds",
        PW_KEY_MEDIA_TYPE, "Audio",
        PW_KEY_MEDIA_CATEGORY, "Playback",
        PW_KEY_MEDIA_ROLE, "Notification",
        NULL));
    if (item->stream) {
        guint8 memory[1024];
        struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(memory, sizeof memory);
        const struct spa_pod *format = spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat,
            &SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_S16, .rate = audio->rate,
                                     .channels = audio->channels));
        pw_stream_add_listener(item->stream, &item->listener, &stream_events, item);
        if (pw_stream_connect(item->stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS,
                &format, 1) >= 0) {
            if (!loop) {
                gsize second = audio->rate * audio->channels * sizeof(gint16);
                item->limit = g_timeout_add_seconds((guint)(audio->size / second) + SPARE_SECONDS, too_late, item);
            }
            return item;
        }
    }
    playback_free(item);
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "The sound could not be started");
    return NULL;
}

sounds *sounds_new(struct pw_core *core)
{
    sounds *self = g_new0(sounds, 1);
    self->core = core;
    self->playing = g_ptr_array_new_with_free_func(playback_free);
    self->kept = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)clip_unref);
    return self;
}

void sounds_free(sounds *self)
{
    if (!self)
        return;
    sounds_stop_ringing(self);
    g_ptr_array_free(self->playing, TRUE);
    g_hash_table_destroy(self->kept);
    g_free(self->last);
    g_free(self);
}

/* Interface sounds are short and frequent, so they stay in memory. */
static clip *find(sounds *self, const char *name, GError **error)
{
    clip *audio = g_hash_table_lookup(self->kept, name);
    if (audio)
        return clip_ref(audio);
    audio = clip_load(SOUNDS_DIRECTORY, name, error);
    if (audio && g_str_has_prefix(name, "ui/"))
        g_hash_table_insert(self->kept, g_strdup(name), clip_ref(audio));
    return audio;
}

gboolean sounds_play(sounds *self, const char *name, GError **error)
{
    clip *audio = find(self, name, error);
    if (!audio)
        return FALSE;
    gint64 now = g_get_monotonic_time();
    gboolean repeated = !g_strcmp0(self->last, name) && now - self->last_time < REPEAT_US;
    if (repeated || self->playing->len >= MAX_PLAYING) {
        clip_unref(audio);
        return TRUE;
    }
    playback *item = start(self, name, audio, FALSE, error);
    if (!item)
        return FALSE;
    g_ptr_array_add(self->playing, item);
    g_free(self->last);
    self->last = g_strdup(name);
    self->last_time = now;
    return TRUE;
}

gboolean sounds_ring(sounds *self, clip *audio, gboolean loop, GError **error)
{
    sounds_stop_ringing(self);
    self->ringing = start(self, "Ringtone", audio, loop, error);
    return self->ringing != NULL;
}

void sounds_stop_ringing(sounds *self)
{
    g_clear_pointer(&self->ringing, playback_free);
}
