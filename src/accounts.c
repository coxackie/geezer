#include "accounts.h"
#include <string.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

/* One outer task owns the controller and the operation through main-context
 * delivery. Only a single worker at a time borrows the detached candidate;
 * neither the controller nor the shared profile list is touched on workers. */
typedef struct {
    GeezerAccountAction action;
    GPtrArray *profiles;
    GeezerConfig candidate;
    GeezerService *service;
    gchar *name, *art_uri;
    guint limits;
    gboolean activate, renewal, resume, held, large_queue;
    GeezerSession *incoming, *outgoing;
    GeezerSessionRollback rollback;
} Change;

static void change_free(gpointer data)
{
    Change *change = data;
    g_ptr_array_unref(change->profiles);
    geezer_config_clear(&change->candidate);
    geezer_service_free(change->service);
    g_free(change->name);
    g_free(change->art_uri);
    geezer_session_free(change->incoming);
    geezer_session_free(change->outgoing);
#ifdef __GLIBC__
    /* The incoming snapshot pins pages shared with the temporary JSON tree
     * until after restore. Avoid scanning arenas on ordinary small switches. */
    if (change->large_queue) malloc_trim(0);
#endif
    g_free(change);
}

static void run_stage(GTask *task, GTaskThreadFunc worker, GAsyncReadyCallback ready)
{
    g_autoptr(GTask) stage = g_task_new(NULL, NULL, ready, g_object_ref(task));
    g_task_set_task_data(stage, g_task_get_task_data(task), NULL);
    g_task_run_in_thread(stage, worker);
}

static void read_profile(GTask *stage, gpointer source G_GNUC_UNUSED, gpointer data, GCancellable *cancel G_GNUC_UNUSED)
{
    Change *change = data;
    GError *error = NULL;
    if (!geezer_profile_load(change->candidate.active_id, &change->candidate, &error)) g_task_return_error(stage, error);
    else g_task_return_boolean(stage, TRUE);
}

static void verify(GTask *stage, gpointer source G_GNUC_UNUSED, gpointer data, GCancellable *cancel G_GNUC_UNUSED)
{
    Change *change = data;
    GeezerConfig *candidate = &change->candidate;
    GError *error = NULL;
    if (!geezer_service_authenticate(change->service, &change->name, &error)) {
        g_task_return_error(stage, error);
        return;
    }
    const gchar *id = geezer_service_account_id(change->service);
    if (*candidate->active_id && strcmp(candidate->active_id, id)) {
        g_task_return_new_error(stage, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                                "This ARL belongs to a different Deezer account.");
        return;
    }
    g_strlcpy(candidate->active_id, id, sizeof candidate->active_id);
    change->art_uri = g_strdup(geezer_service_account_art_uri(change->service));
    change->limits = geezer_service_quality_limits(change->service);
    g_clear_pointer(&change->service, geezer_service_free);
    if (change->action == GEEZER_ACCOUNT_RENEW && !change->renewal) {
        GeezerConfig saved = {0};
        if (geezer_profile_load(candidate->active_id, &saved, &error)) {
            g_free(candidate->quality);
            candidate->quality = g_steal_pointer(&saved.quality);
            candidate->disable_listening_history = saved.disable_listening_history;
            candidate->show_lyrics = saved.show_lyrics;
        }
        geezer_config_clear(&saved);
    }
    if (!error && change->activate && !change->renewal)
        change->incoming = geezer_session_load(candidate->active_id, TRUE, &error);
    if (error) g_task_return_error(stage, error);
    else g_task_return_boolean(stage, TRUE);
}

#ifdef GEEZER_TESTING
static gboolean (*test_remove_profile)(const gchar *, GError **);

void geezer_account_test_set_remove_profile(gboolean (*remove_profile)(const gchar *, GError **))
{ test_remove_profile = remove_profile; }
#endif

static gboolean persist(Change *change, GError **error)
{
    gchar *id = change->candidate.active_id;
    if (change->action == GEEZER_ACCOUNT_REMOVE) {
        if (change->activate && !geezer_config_select(NULL, error)) return FALSE;
        gboolean (*remove_profile)(const gchar *, GError **) = geezer_profile_remove;
#ifdef GEEZER_TESTING
        if (test_remove_profile) remove_profile = test_remove_profile;
#endif
        if (geezer_session_remove(id, remove_profile, &change->rollback, error)) return TRUE;
        if (change->rollback == GEEZER_SESSION_ROLLBACK_FAILED) g_clear_pointer(&change->outgoing, geezer_session_free);
        if (change->activate) geezer_config_select(id, NULL);
        return FALSE;
    }
    if (change->outgoing && !geezer_session_save(change->outgoing, error)) return FALSE;
    if (change->action != GEEZER_ACCOUNT_SWITCH) {
        GeezerProfile profile = {.id=id, .name=change->name, .art_uri=change->art_uri};
        if (!geezer_profile_save(&profile, &change->candidate, change->action == GEEZER_ACCOUNT_RENEW, error)) {
            if (g_error_matches(*error, G_FILE_ERROR, G_FILE_ERROR_EXIST)) {
                g_clear_error(error);
                g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_EXISTS, "Account already saved. Use Change ARL instead.");
            }
            return FALSE;
        }
    }
    if (!change->activate || change->renewal || geezer_config_select(id, error)) return TRUE;
    if (change->action == GEEZER_ACCOUNT_ADD) geezer_profile_remove(id, NULL);
    return FALSE;
}

static void save(GTask *stage, gpointer source G_GNUC_UNUSED, gpointer data, GCancellable *cancel G_GNUC_UNUSED)
{
    Change *change = data;
    GError *error = NULL;
    gboolean ok = persist(change, &error);
    change->large_queue = (change->incoming && change->incoming->items->len >= 1000) ||
                          (change->outgoing && change->outgoing->items->len >= 1000);
    if (ok || change->action != GEEZER_ACCOUNT_REMOVE)
        g_clear_pointer(&change->outgoing, geezer_session_free);
    if (ok) g_task_return_boolean(stage, TRUE);
    else g_task_return_error(stage, error);
}

/* Quit cancels the outer task, not the disk commit. Keep the task pending
 * through the exit save so it shares the application's existing deadline. */
static void save_on_exit(GTask *task, gpointer source G_GNUC_UNUSED, gpointer data, GCancellable *cancel G_GNUC_UNUSED)
{
    Change *change = data;
    g_autoptr(GError) error = NULL;
    gboolean ok = change->rollback == GEEZER_SESSION_ABSENT ?
        geezer_session_save_if_absent(change->outgoing, &error) : geezer_session_save(change->outgoing, &error);
    if (!ok) g_message("Geezer could not save playback: %s", error->message);
    g_task_return_error_if_cancelled(task);
}

static void saved(GObject *source G_GNUC_UNUSED, GAsyncResult *result, gpointer data)
{
    g_autoptr(GTask) task = data;
    GeezerController *controller = g_task_get_source_object(task);
    Change *change = g_task_get_task_data(task);
    GError *error = NULL;
    if (change->held) geezer_controller_hold_session(controller, FALSE);
    if (!g_task_propagate_boolean(G_TASK(result), &error)) {
        /* Decide on delivery: Quit may have arrived after the worker finished.
         * Never infer removal failure from cancellation of the outer task. */
        if (change->outgoing && g_cancellable_is_cancelled(g_task_get_cancellable(task))) {
            g_error_free(error);
            g_task_run_in_thread(task, save_on_exit);
            return;
        }
        if (change->resume && geezer_controller_state(controller) == GEEZER_PLAYER_PAUSED)
            geezer_controller_play(controller);
        g_task_return_error(task, error);
        return;
    }
    if (g_task_return_error_if_cancelled(task)) return;
    GeezerConfig *candidate = &change->candidate;
    gboolean remove = change->action == GEEZER_ACCOUNT_REMOVE;
    GeezerProfile *profile = NULL;
    for (guint i = 0; i < change->profiles->len; ++i) {
        profile = g_ptr_array_index(change->profiles, i);
        if (!strcmp(profile->id, candidate->active_id)) {
            if (remove) g_ptr_array_remove_index(change->profiles, i);
            break;
        }
        profile = NULL;
    }
    if (!remove) {
        if (!profile) {
            profile = g_new0(GeezerProfile, 1);
            profile->id = g_strdup(candidate->active_id);
            g_ptr_array_add(change->profiles, profile);
        }
        g_set_str(&profile->name, change->name ? change->name : profile->id);
        g_set_str(&profile->art_uri, change->art_uri);
        if (profile->history_save_failed) candidate->disable_listening_history = TRUE;
        if (profile->lyrics_save_failed) candidate->show_lyrics = FALSE;
    }
    if (change->activate) {
        GeezerConfig config = *geezer_controller_config(controller);
        g_strlcpy(config.active_id, remove ? "" : candidate->active_id, sizeof config.active_id);
        config.arl = candidate->arl;
        config.quality = candidate->quality;
        config.disable_listening_history = candidate->disable_listening_history;
        config.show_lyrics = candidate->show_lyrics;
        geezer_controller_activate_account(controller, &config, change->name, change->art_uri, change->limits);
        if (change->incoming) geezer_controller_restore_session(controller, change->incoming);
    }
    g_task_return_boolean(task, TRUE);
}

static void commit(GTask *task)
{
    GeezerController *controller = g_task_get_source_object(task);
    Change *change = g_task_get_task_data(task);
    if (change->activate) {
        if (!geezer_controller_can_switch(controller)) {
            g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_BUSY, "An account or playback change is pending. Try again in a moment.");
            return;
        }
        if (!change->renewal && geezer_controller_authenticated(controller)) {
            change->resume = geezer_controller_state(controller) == GEEZER_PLAYER_PLAYING;
            if (change->resume) geezer_controller_pause(controller);
            /* Removal needs a snapshot only if it fails during Quit. Capture
             * before the hold, but never require a valid queue to remove it. */
            gboolean capture = geezer_controller_has_session(controller);
            if (capture) change->outgoing = geezer_controller_snapshot(controller);
            if (!geezer_controller_can_switch(controller) ||
                (capture && !change->outgoing && change->action != GEEZER_ACCOUNT_REMOVE)) {
                if (change->resume) geezer_controller_play(controller);
                g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED, "Could not capture the current queue. Try again.");
                return;
            }
        }
        /* A concurrent Quit must not rewrite the outgoing queue or recreate
         * a removed profile. Same-ID renewal does not own the playback file. */
        if (!change->renewal) {
            geezer_controller_hold_session(controller, TRUE);
            change->held = TRUE;
        }
    }
    run_stage(task, save, saved);
}

static void verified(GObject *source G_GNUC_UNUSED, GAsyncResult *result, gpointer data)
{
    g_autoptr(GTask) task = data;
    GError *error = NULL;
    if (!g_task_propagate_boolean(G_TASK(result), &error)) g_task_return_error(task, error);
    else if (!g_task_return_error_if_cancelled(task)) commit(task);
}

static void start_verification(GTask *task)
{
    Change *change = g_task_get_task_data(task);
    change->service = geezer_controller_account_service(g_task_get_source_object(task), change->candidate.arl,
                                                       g_task_get_cancellable(task));
    if (change->service) run_stage(task, verify, verified);
    else g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED, "Could not start account verification.");
}

static void profile_read(GObject *source G_GNUC_UNUSED, GAsyncResult *result, gpointer data)
{
    g_autoptr(GTask) task = data;
    GError *error = NULL;
    if (!g_task_propagate_boolean(G_TASK(result), &error)) g_task_return_error(task, error);
    else if (!g_task_return_error_if_cancelled(task)) start_verification(task);
}

GTask *geezer_account_change(GeezerController *controller, GPtrArray *profiles,
                             GeezerAccountAction action, const gchar *id, const gchar *arl)
{
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    GTask *task = g_task_new(controller, cancel, NULL, NULL);
    Change *change = g_new0(Change, 1);
    g_task_set_task_data(task, change, change_free);
    change->action = action;
    change->profiles = g_ptr_array_ref(profiles);
    const GeezerConfig *current = geezer_controller_config(controller);
    change->activate = action == GEEZER_ACCOUNT_SWITCH || (action == GEEZER_ACCOUNT_ADD ?
        !geezer_controller_authenticated(controller) : !g_strcmp0(id, current->active_id));
    change->renewal = action == GEEZER_ACCOUNT_RENEW && !g_strcmp0(id, geezer_controller_account_id(controller));
    if (id) g_strlcpy(change->candidate.active_id, id, sizeof change->candidate.active_id);
    /* Preserve even unsaved privacy opt-outs on credential renewal. */
    change->candidate.disable_listening_history = change->renewal && current->disable_listening_history;
    change->candidate.show_lyrics = change->renewal && current->show_lyrics;
    change->candidate.quality = g_strdup(change->renewal ? current->quality : geezer_quality_name(GEEZER_QUALITY_128));
    change->candidate.arl = g_strdup(arl);
    if (action == GEEZER_ACCOUNT_REMOVE) commit(task);
    else if (action == GEEZER_ACCOUNT_SWITCH) run_stage(task, read_profile, profile_read);
    else start_verification(task);
    return task;
}
