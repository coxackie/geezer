#include "mpris.h"
#include "identity.h"
#include <math.h>
#include <string.h>

#define ROOT_INTERFACE "org.mpris.MediaPlayer2"
#define PLAYER_INTERFACE "org.mpris.MediaPlayer2.Player"
#define NO_TRACK "/org/mpris/MediaPlayer2/TrackList/NoTrack"

/* This adapter translates a controller snapshot to D-Bus and forwards user
 * commands through callbacks. It owns the connection reference, registrations
 * and previous property snapshot, but borrows the callback data. Its owner
 * must unregister/free the adapter before destroying that data. */
struct GeezerMpris {
    GDBusConnection *connection;
    GeezerMprisOps ops;
    gpointer data;
    guint root_registration, player_registration;
    gboolean owns_name;
    char *status, *loop, *metadata_text[6];
    gboolean shuffle, can_next, can_previous, can_play, can_pause, can_seek;
    double volume;
    gint64 length_us;
    GVariant *metadata;
};

static const char introspection_xml[] =
    "<node>"
    " <interface name='org.mpris.MediaPlayer2'>"
    "  <method name='Raise'/><method name='Quit'/>"
    "  <property name='CanQuit' type='b' access='read'/>"
    "  <property name='Fullscreen' type='b' access='readwrite'/>"
    "  <property name='CanSetFullscreen' type='b' access='read'/>"
    "  <property name='CanRaise' type='b' access='read'/>"
    "  <property name='HasTrackList' type='b' access='read'/>"
    "  <property name='Identity' type='s' access='read'/>"
    "  <property name='DesktopEntry' type='s' access='read'/>"
    "  <property name='SupportedUriSchemes' type='as' access='read'/>"
    "  <property name='SupportedMimeTypes' type='as' access='read'/>"
    " </interface>"
    " <interface name='org.mpris.MediaPlayer2.Player'>"
    "  <method name='Next'/><method name='Previous'/><method name='Pause'/>"
    "  <method name='PlayPause'/><method name='Stop'/><method name='Play'/>"
    "  <method name='Seek'><arg name='Offset' type='x' direction='in'/></method>"
    "  <method name='SetPosition'>"
    "   <arg name='TrackId' type='o' direction='in'/>"
    "   <arg name='Position' type='x' direction='in'/>"
    "  </method>"
    "  <method name='OpenUri'><arg name='Uri' type='s' direction='in'/></method>"
    "  <signal name='Seeked'><arg name='Position' type='x'/></signal>"
    "  <property name='PlaybackStatus' type='s' access='read'/>"
    "  <property name='LoopStatus' type='s' access='readwrite'/>"
    "  <property name='Rate' type='d' access='readwrite'/>"
    "  <property name='Shuffle' type='b' access='readwrite'/>"
    "  <property name='Metadata' type='a{sv}' access='read'/>"
    "  <property name='Volume' type='d' access='readwrite'/>"
    "  <property name='Position' type='x' access='read'/>"
    "  <property name='MinimumRate' type='d' access='read'/>"
    "  <property name='MaximumRate' type='d' access='read'/>"
    "  <property name='CanGoNext' type='b' access='read'/>"
    "  <property name='CanGoPrevious' type='b' access='read'/>"
    "  <property name='CanPlay' type='b' access='read'/>"
    "  <property name='CanPause' type='b' access='read'/>"
    "  <property name='CanSeek' type='b' access='read'/>"
    "  <property name='CanControl' type='b' access='read'/>"
    " </interface>"
    "</node>";

static gboolean valid_loop(const char *loop)
{
    return g_strcmp0(loop, "None") == 0 || g_strcmp0(loop, "Track") == 0 ||
           g_strcmp0(loop, "Playlist") == 0;
}



static void snapshot(GeezerMpris *mpris, GeezerMprisState *state)
{
    *state = (GeezerMprisState){.status = "Stopped", .loop = "None", .length_us = -1};
    mpris->ops.snapshot(mpris->data, state);
    if (g_strcmp0(state->status, "Playing") != 0 &&
        g_strcmp0(state->status, "Paused") != 0)
        state->status = "Stopped";
    if (!valid_loop(state->loop)) state->loop = "None";
    state->position_us = MAX(state->position_us, 0);
    if (!state->length_us) state->length_us = -1;
    state->volume = isfinite(state->volume) ? CLAMP(state->volume, 0.0, 1.0) : 0.0;
    if (state->track_path && (!g_variant_is_object_path(state->track_path) ||
                              !strcmp(state->track_path, NO_TRACK))) state->track_path = NULL;
    if (!mpris->ops.seek || !state->track_path) state->can_seek = FALSE;
}

static GVariant *metadata(const GeezerMprisState *s)
{
    GVariantBuilder builder = G_VARIANT_BUILDER_INIT(G_VARIANT_TYPE_VARDICT);
    if (!s->track_path) return g_variant_builder_end(&builder);
    g_variant_builder_add(&builder, "{sv}", "mpris:trackid", g_variant_new_object_path(s->track_path));
    if (s->length_us >= 0)
        g_variant_builder_add(&builder, "{sv}", "mpris:length", g_variant_new_int64(s->length_us));
    const char *id = s->track_id;
    gsize digits = id ? strspn(id, "0123456789") : 0;
    if (digits && digits <= 32 && !id[digits] && strspn(id, "0") != digits)
        g_variant_builder_add(&builder, "{sv}", "xesam:url",
            g_variant_new_take_string(g_strconcat("https://www.deezer.com/track/", id, NULL)));

    /* Catalogue text can contain malformed bytes; D-Bus strings cannot. */
    const struct { const char *key, *value; } text[] = {
        {"xesam:title", s->title}, {"xesam:album", s->album}, {"mpris:artUrl", s->art_uri}
    };
    for (guint i = 0; i < G_N_ELEMENTS(text); ++i)
        if (text[i].value && *text[i].value)
            g_variant_builder_add(&builder, "{sv}", text[i].key,
                g_variant_new_take_string(g_utf8_make_valid(text[i].value, -1)));
    if (s->artist && *s->artist) {
        g_autofree gchar *artist = g_utf8_make_valid(s->artist, -1);
        g_variant_builder_add(&builder, "{sv}", "xesam:artist", g_variant_new_strv((const char *[]){artist}, 1));
    }
    return g_variant_builder_end(&builder);
}

static GVariant *player_property(const GeezerMprisState *state, const char *name)
{
    if (strcmp(name, "PlaybackStatus") == 0) return g_variant_new_string(state->status);
    if (strcmp(name, "LoopStatus") == 0) return g_variant_new_string(state->loop);
    if (strcmp(name, "Shuffle") == 0) return g_variant_new_boolean(state->shuffle);
    if (strcmp(name, "Metadata") == 0) return metadata(state);
    if (strcmp(name, "Volume") == 0) return g_variant_new_double(state->volume);
    if (strcmp(name, "Position") == 0) return g_variant_new_int64(state->position_us);
    if (strcmp(name, "CanGoNext") == 0) return g_variant_new_boolean(state->can_next);
    if (strcmp(name, "CanGoPrevious") == 0) return g_variant_new_boolean(state->can_previous);
    if (strcmp(name, "CanPlay") == 0) return g_variant_new_boolean(state->can_play);
    if (strcmp(name, "CanPause") == 0) return g_variant_new_boolean(state->can_pause);
    if (strcmp(name, "CanSeek") == 0) return g_variant_new_boolean(state->can_seek);
    if (strcmp(name, "CanControl") == 0) return g_variant_new_boolean(TRUE);
    if (strcmp(name, "Rate") == 0 || strcmp(name, "MinimumRate") == 0 ||
        strcmp(name, "MaximumRate") == 0) return g_variant_new_double(1.0);
    return NULL;
}


static GVariant *get_property(GDBusConnection *connection, const char *sender,
                              const char *path, const char *interface,
                              const char *name, GError **error, gpointer data)
{
    (void)connection; (void)sender; (void)path;
    if (strcmp(interface, ROOT_INTERFACE) == 0) {
        if (strcmp(name, "Identity") == 0) return g_variant_new_string("Geezer");
        if (strcmp(name, "DesktopEntry") == 0) return g_variant_new_string(GEEZER_APP_ID);
        if (strcmp(name, "CanRaise") == 0 || strcmp(name, "CanQuit") == 0)
            return g_variant_new_boolean(TRUE);
        if (strcmp(name, "Fullscreen") == 0 || strcmp(name, "CanSetFullscreen") == 0 ||
            strcmp(name, "HasTrackList") == 0) return g_variant_new_boolean(FALSE);
        if (strcmp(name, "SupportedUriSchemes") == 0)
            return g_variant_new_strv((const char *[]){"https"}, 1);
        if (strcmp(name, "SupportedMimeTypes") == 0) return g_variant_new_strv(NULL, 0);
    } else if (strcmp(interface, PLAYER_INTERFACE) == 0) {
        GeezerMprisState state;
        snapshot(data, &state);
        GVariant *value = player_property(&state, name);
        if (value) return value;
    }
    g_set_error_literal(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "Unknown property");
    return NULL;
}

static gboolean set_property(GDBusConnection *connection, const char *sender,
                             const char *path, const char *interface,
                             const char *name, GVariant *value,
                             GError **error, gpointer data)
{
    (void)connection; (void)sender; (void)path;
    GeezerMpris *mpris = data;
    if (strcmp(interface, PLAYER_INTERFACE) == 0) {
        if (strcmp(name, "Volume") == 0 && mpris->ops.set_volume) {
            double volume = g_variant_get_double(value);
            if (!isfinite(volume)) {
                g_set_error_literal(error, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
                                    "Volume must be a finite number");
                return FALSE;
            }
            mpris->ops.set_volume(mpris->data, CLAMP(volume, 0.0, 1.0));
            return TRUE;
        }
        if (strcmp(name, "Shuffle") == 0 && mpris->ops.set_shuffle) {
            mpris->ops.set_shuffle(mpris->data, g_variant_get_boolean(value));
            return TRUE;
        }
        if (strcmp(name, "LoopStatus") == 0 && mpris->ops.set_loop) {
            const char *loop = g_variant_get_string(value, NULL);
            if (!valid_loop(loop)) {
                g_set_error_literal(error, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
                                    "LoopStatus must be None, Track or Playlist");
                return FALSE;
            }
            mpris->ops.set_loop(mpris->data, loop);
            return TRUE;
        }
        if (strcmp(name, "Rate") == 0 && g_variant_get_double(value) == 1.0) return TRUE;
    }
    g_set_error_literal(error, G_DBUS_ERROR, G_DBUS_ERROR_NOT_SUPPORTED,
                        "This property cannot be changed to the requested value");
    return FALSE;
}

static void method_call(GDBusConnection *connection, const char *sender,
                        const char *path, const char *interface,
                        const char *method, GVariant *parameters,
                        GDBusMethodInvocation *invocation, gpointer data)
{
    (void)connection; (void)sender; (void)path;
    GeezerMpris *mpris = data;
    GeezerMprisState state;
    snapshot(mpris, &state);
    if (strcmp(interface, ROOT_INTERFACE) == 0 &&
        (strcmp(method, "Raise") == 0 || strcmp(method, "Quit") == 0)) {
        mpris->ops.command(mpris->data, method);
    } else if (strcmp(interface, PLAYER_INTERFACE) == 0) {
        if (strcmp(method, "Seek") == 0) {
            gint64 offset;
            g_variant_get(parameters, "(x)", &offset);
            if (state.can_seek) {
                gint64 destination;
                if (offset > 0 && state.position_us > G_MAXINT64 - offset)
                    destination = G_MAXINT64;
                else if (offset < 0 && offset < -state.position_us)
                    destination = 0;
                else
                    destination = state.position_us + offset;
                gboolean past_end = state.length_us >= 0 && destination > state.length_us;
                if (!past_end || state.can_next)
                    mpris->ops.seek(mpris->data, destination, past_end);
            }
        } else if (strcmp(method, "SetPosition") == 0) {
            const char *track;
            gint64 position;
            g_variant_get(parameters, "(&ox)", &track, &position);
            if (state.can_seek && strcmp(track, state.track_path) == 0 && position >= 0 &&
                (state.length_us < 0 || position < state.length_us))
                mpris->ops.seek(mpris->data, position, FALSE);
        } else if (strcmp(method, "OpenUri") == 0) {
            const char *uri;
            g_variant_get(parameters, "(&s)", &uri);
            GError *error = NULL;
            if (!mpris->ops.open_uri) {
                g_dbus_method_invocation_return_error_literal(invocation, G_DBUS_ERROR,
                    G_DBUS_ERROR_NOT_SUPPORTED, "Opening media is unavailable");
                return;
            }
            if (g_ascii_strncasecmp(uri, "https://", sizeof "https://" - 1)) {
                g_dbus_method_invocation_return_error_literal(invocation, G_DBUS_ERROR,
                    G_DBUS_ERROR_NOT_SUPPORTED, "OpenUri requires a Deezer HTTPS link");
                return;
            }
            if (!mpris->ops.open_uri(mpris->data, uri, &error)) {
                if (!error) g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_FAILED,
                                                "The media could not be opened");
                g_dbus_method_invocation_return_gerror(invocation, error);
                g_error_free(error);
                return;
            }
        } else if (strcmp(method, "Next") == 0) {
            if (state.can_next) mpris->ops.command(mpris->data, method);
        } else if (strcmp(method, "Previous") == 0) {
            if (state.can_previous) mpris->ops.command(mpris->data, method);
        } else if (strcmp(method, "Play") == 0) {
            if (state.can_play) mpris->ops.command(mpris->data, method);
        } else if (strcmp(method, "Pause") == 0) {
            if (state.can_pause) mpris->ops.command(mpris->data, method);
        } else if (strcmp(method, "PlayPause") == 0) {
            gboolean playing = strcmp(state.status, "Playing") == 0;
            if ((playing && state.can_pause) || (!playing && state.can_play))
                mpris->ops.command(mpris->data, method);
        } else if (strcmp(method, "Stop") == 0) {
            if (strcmp(state.status, "Stopped") != 0) mpris->ops.command(mpris->data, method);
        } else {
            g_dbus_method_invocation_return_error_literal(invocation, G_DBUS_ERROR,
                G_DBUS_ERROR_UNKNOWN_METHOD, "Unknown method");
            return;
        }
    } else {
        g_dbus_method_invocation_return_error_literal(invocation, G_DBUS_ERROR,
            G_DBUS_ERROR_UNKNOWN_METHOD, "Unknown method");
        return;
    }
    g_dbus_method_invocation_return_value(invocation, NULL);
}

GeezerMpris *geezer_mpris_new(GDBusConnection *connection,
                            const GeezerMprisOps *ops, gpointer data,
                            gboolean acquire_name, GError **error)
{
    if (!G_IS_DBUS_CONNECTION(connection) || !ops || !ops->snapshot || !ops->command) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "MPRIS requires a connection and controller callbacks");
        return NULL;
    }
    GDBusNodeInfo *info = g_dbus_node_info_new_for_xml(introspection_xml, error);
    if (!info) return NULL;
    GeezerMpris *mpris = g_new0(GeezerMpris, 1);
    mpris->connection = g_object_ref(connection);
    mpris->ops = *ops;
    mpris->data = data;
    static const GDBusInterfaceVTable vtable = {
        .method_call = method_call, .get_property = get_property, .set_property = set_property
    };
    mpris->root_registration = g_dbus_connection_register_object(connection,
        GEEZER_MPRIS_PATH, info->interfaces[0], &vtable, mpris, NULL, error);
    if (mpris->root_registration)
        mpris->player_registration = g_dbus_connection_register_object(connection,
            GEEZER_MPRIS_PATH, info->interfaces[1], &vtable, mpris, NULL, error);
    g_dbus_node_info_unref(info);
    if (!mpris->root_registration || !mpris->player_registration) goto failed;
    if (acquire_name) {
        GVariant *reply = g_dbus_connection_call_sync(connection, "org.freedesktop.DBus",
            "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
            g_variant_new("(su)", GEEZER_MPRIS_NAME, 4u), G_VARIANT_TYPE("(u)"),
            G_DBUS_CALL_FLAGS_NONE, 3000, NULL, error);
        if (!reply) goto failed;
        guint result;
        g_variant_get(reply, "(u)", &result);
        g_variant_unref(reply);
        if (result != 1 && result != 4) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_EXISTS,
                                "Another Geezer player already owns the media controls");
            goto failed;
        }
        mpris->owns_name = TRUE;
    }
    geezer_mpris_changed(mpris); /* Seed the notification baseline without emitting. */
    return mpris;
failed:
    geezer_mpris_free(mpris);
    return NULL;
}

void geezer_mpris_free(GeezerMpris *mpris)
{
    if (!mpris) return;
    if (mpris->root_registration)
        g_dbus_connection_unregister_object(mpris->connection, mpris->root_registration);
    if (mpris->player_registration)
        g_dbus_connection_unregister_object(mpris->connection, mpris->player_registration);
    if (mpris->owns_name && !g_dbus_connection_is_closed(mpris->connection)) {
        GVariant *reply = g_dbus_connection_call_sync(mpris->connection,
            "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
            "ReleaseName", g_variant_new("(s)", GEEZER_MPRIS_NAME), G_VARIANT_TYPE("(u)"),
            G_DBUS_CALL_FLAGS_NONE, 1000, NULL, NULL);
        if (reply) g_variant_unref(reply);
    }
    g_free(mpris->status);
    g_free(mpris->loop);
    for (guint i = 0; i < G_N_ELEMENTS(mpris->metadata_text); ++i) g_free(mpris->metadata_text[i]);
    g_clear_pointer(&mpris->metadata, g_variant_unref);
    g_object_unref(mpris->connection);
    g_free(mpris);
}

static gboolean update_metadata(GeezerMpris *m, const GeezerMprisState *s)
{
    /* The caller may overwrite even the path in place. Copy changed inputs only;
     * different inputs can still produce identical sanitised D-Bus metadata. */
    const char *text[] = {s->track_path, s->track_id, s->title, s->artist, s->album, s->art_uri};
    G_STATIC_ASSERT(G_N_ELEMENTS(text) == G_N_ELEMENTS(m->metadata_text));
    gboolean changed = !m->metadata || s->length_us != m->length_us;
    m->length_us = s->length_us;
    for (guint i = 0; i < G_N_ELEMENTS(text); ++i)
        changed |= g_set_str(&m->metadata_text[i], text[i]);
    if (!changed) return FALSE;
    g_autoptr(GVariant) previous = m->metadata;
    m->metadata = g_variant_ref_sink(metadata(s));
    return !previous || !g_variant_equal(previous, m->metadata);
}

static gboolean set_flag(gboolean *previous, gboolean value)
{
    if (*previous == !!value) return FALSE;
    *previous = !!value;
    return TRUE;
}

void geezer_mpris_changed(GeezerMpris *m)
{
    if (!m) return;
    GeezerMprisState s;
    snapshot(m, &s);
    gboolean initial = !m->metadata;
    gboolean any = update_metadata(m, &s);
    const struct { const char *name; gboolean changed; } properties[] = {
        {"PlaybackStatus", g_set_str(&m->status, s.status)},
        {"LoopStatus", g_set_str(&m->loop, s.loop)},
        {"Volume", m->volume != s.volume},
        {"Shuffle", set_flag(&m->shuffle, s.shuffle)},
        {"CanGoNext", set_flag(&m->can_next, s.can_next)},
        {"CanGoPrevious", set_flag(&m->can_previous, s.can_previous)},
        {"CanPlay", set_flag(&m->can_play, s.can_play)},
        {"CanPause", set_flag(&m->can_pause, s.can_pause)},
        {"CanSeek", set_flag(&m->can_seek, s.can_seek)}
    };
    m->volume = s.volume;
    if (initial) return;
    GVariantBuilder changed = G_VARIANT_BUILDER_INIT(G_VARIANT_TYPE_VARDICT);
    if (any) g_variant_builder_add(&changed, "{sv}", "Metadata", m->metadata);
    for (guint i = 0; i < G_N_ELEMENTS(properties); ++i) {
        if (!properties[i].changed) continue;
        const char *name = properties[i].name;
        g_variant_builder_add(&changed, "{sv}", name, player_property(&s, name));
        any = TRUE;
    }
    if (any)
        g_dbus_connection_emit_signal(m->connection, NULL, GEEZER_MPRIS_PATH,
            "org.freedesktop.DBus.Properties", "PropertiesChanged",
            g_variant_new("(sa{sv}as)", PLAYER_INTERFACE, &changed, NULL), NULL);
}

void geezer_mpris_seeked(GeezerMpris *mpris, gint64 position_us)
{
    if (!mpris) return;
    g_dbus_connection_emit_signal(mpris->connection, NULL, GEEZER_MPRIS_PATH,
        PLAYER_INTERFACE, "Seeked", g_variant_new("(x)", MAX(position_us, 0)), NULL);
}
