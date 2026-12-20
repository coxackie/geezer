#include "preferences.h"
#include "accounts.h"
#include "control_hint.h"
#include "equaliser_ui.h"
#include "identity.h"
#include <string.h>

/* Only the application owns this object. The controller outlives it; the
 * window and its header are borrowed only between attach and detach. Workers
 * own their inputs, and completion signals are disconnected on disposal. */
struct _GeezerPreferences {
    GObject parent;
    GeezerApplication *app;
    GeezerController *controller;
    GtkWindow *window;
    GtkWidget *account_button;
    GtkLabel *account_name;
    AdwAvatar *account_avatar;
    GPtrArray *profiles; /* No credentials; NULL until startup enumeration finishes. */
    GTask *account_task;
    GeezerAccountAction account_action;
    GtkListBox *accounts; /* Weak, exists only while the Accounts subpage is on the stack. */
    GtkBuilder *builder; /* Owns the open dialog and its controls, not the save operation. */
    GtkCssProvider *accent_css;
    gboolean syncing_preferences;
    guint pending_preferences; /* One bit per edited setting, including the single admitted writer. */
    guint preference_values[GEEZER_PREF_COUNT]; /* For EQ this is the edit revision, not a preset index. */
    guint eq_save_source;
    gboolean quitting, prompted;
    guint prompt_source;
};
typedef GObjectClass GeezerPreferencesClass;
G_DEFINE_TYPE(GeezerPreferences, geezer_preferences, G_TYPE_OBJECT)

typedef struct { GeezerPreference key; guint value; GeezerEqualiser eq; gchar id[33]; } PreferenceEdit;

static void refresh_account_page(GeezerPreferences *self);
static void show_preferences(GeezerPreferences *self, gboolean account);
static void fill_accounts(GeezerPreferences *self, GtkListBox *list, gboolean quick);

static void update_account_identity(GeezerPreferences *self, const gchar *name, const gchar *art_uri)
{
    if (!self->account_button) return;
    gchar *valid = g_utf8_make_valid(name && *name ? name : "Connect", -1);
    gtk_label_set_text(self->account_name, valid);
    adw_avatar_set_text(self->account_avatar, name && *name ? valid : NULL);
    adw_avatar_set_show_initials(self->account_avatar, name && *name);
    gchar *description = name && *name ? g_strdup_printf("Account: %s", valid) :
                                         g_strdup("Connect your Deezer account");
    gtk_widget_set_tooltip_text(self->account_button, description);
    gtk_accessible_update_property(GTK_ACCESSIBLE(self->account_button),
        GTK_ACCESSIBLE_PROPERTY_LABEL, description, -1);
    g_free(description);
    g_free(valid);
    geezer_application_bind_image(self->app, GTK_WIDGET(self->account_avatar), art_uri);
}

static AdwPreferencesDialog *preferences_dialog(GeezerPreferences *self)
{
    return self->builder ? ADW_PREFERENCES_DIALOG(gtk_builder_get_object(self->builder, "preferences")) : NULL;
}

static void account_notice(GeezerPreferences *self, const gchar *message)
{
    if (self->builder) adw_preferences_dialog_add_toast(preferences_dialog(self), adw_toast_new(message));
    else geezer_application_notice(self->app, message);
}

static void account_saved(GTask *task, GParamSpec *spec G_GNUC_UNUSED, GeezerPreferences *self)
{
    if (self->account_task != task) return;
    g_autoptr(GError) error = NULL;
    g_task_propagate_boolean(task, &error);
    g_clear_object(&self->account_task);
    if (self->quitting) return;
    geezer_application_refresh_spinner(self->app);
    AdwPreferencesDialog *dialog = preferences_dialog(self);
    if (dialog) {
        gtk_widget_set_sensitive(GTK_WIDGET(dialog), TRUE);
        adw_dialog_set_can_close(ADW_DIALOG(dialog), TRUE);
    }
    if (error) account_notice(self, error->message);
    else if (dialog) {
        if (!self->accounts) adw_dialog_close(ADW_DIALOG(dialog)); /* First connection. */
        else {
            if (!self->profiles->len) refresh_account_page(self);
            else if (self->account_action != GEEZER_ACCOUNT_SWITCH) fill_accounts(self, self->accounts, FALSE);
            if (!self->profiles->len || self->account_action != GEEZER_ACCOUNT_REMOVE)
                adw_preferences_dialog_pop_subpage(dialog);
        }
    }
}

static void change_account(GeezerPreferences *self, GeezerAccountAction action, const gchar *id, const gchar *arl)
{
    if (self->account_task || self->quitting || !self->profiles) return;
    if (self->pending_preferences || self->eq_save_source || geezer_application_connecting(self->app)) {
        account_notice(self, "An account or preference change is pending. Try again in a moment.");
        return;
    }
    AdwPreferencesDialog *dialog = preferences_dialog(self);
    if (dialog) {
        adw_dialog_set_can_close(ADW_DIALOG(dialog), FALSE);
        gtk_widget_set_sensitive(GTK_WIDGET(dialog), FALSE);
    }
    self->account_action = action;
    self->account_task = geezer_account_change(self->controller, self->profiles, action, id, arl);
    g_signal_connect_object(self->account_task, "notify::completed", G_CALLBACK(account_saved), self, 0);
    geezer_application_refresh_spinner(self->app);
}

static void account_submit(GtkButton *button, GeezerPreferences *self)
{
    const gchar *id = g_object_get_data(G_OBJECT(button), "profile-id");
    GtkEditable *entry = g_object_get_data(G_OBJECT(button), "entry");
    GeezerConfig input = {.arl = g_strstrip(g_strdup(gtk_editable_get_text(entry)))};
    if (!geezer_config_valid_arl(input.arl))
        account_notice(self, "Enter the ARL token itself, without a cookie name or quotation marks.");
    else change_account(self, id ? GEEZER_ACCOUNT_RENEW : GEEZER_ACCOUNT_ADD, id, input.arl);
    geezer_config_clear(&input);
}

static gboolean show_arl_help(GtkLabel *label, const char *uri G_GNUC_UNUSED, gpointer data G_GNUC_UNUSED)
{
    AdwDialog *help = adw_alert_dialog_new("Find your Deezer ARL",
        "1. Sign in to your own account at www.deezer.com in Chrome or another Chromium-based browser.\n\n"
        "2. In the Deezer tab, press Ctrl+Shift+I. Open Application (under » if hidden), then Storage → Cookies and select the Deezer site.\n\n"
        "3. Filter for arl. Select the row named exactly arl and copy only its Value. If it's missing, check you're signed in and reload the tab.\n\n"
        "4. Paste the value into Geezer’s ARL token field and use the button below it. Don’t include arl=, quotes or other cookies.\n\n"
        "Treat your ARL like a password. Never share it in messages, screenshots or bug reports.");
    adw_alert_dialog_add_response(ADW_ALERT_DIALOG(help), "close", "Close");
    adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(help), "close");
    adw_dialog_present(help, GTK_WIDGET(label));
    return TRUE;
}

static GtkWidget *setup_credentials(GeezerPreferences *self, GtkBuilder *builder, const gchar *id)
{
    GObject *save = gtk_builder_get_object(builder, "connect_account");
    GObject *entry = gtk_builder_get_object(builder, "arl");
    g_object_set_data_full(save, "entry", g_object_ref(entry), g_object_unref);
    g_object_set_data_full(save, "profile-id", g_strdup(id), g_free);
    g_signal_connect_object(save, "clicked", G_CALLBACK(account_submit), self, 0);
    g_signal_connect(gtk_builder_get_object(builder, "arl_help"), "activate-link", G_CALLBACK(show_arl_help), NULL);
    return GTK_WIDGET(gtk_editable_get_delegate(GTK_EDITABLE(entry)));
}

static void push_accounts_page(GeezerPreferences *self, const gchar *title, AdwPreferencesGroup *group)
{
    AdwToolbarView *view = ADW_TOOLBAR_VIEW(adw_toolbar_view_new());
    adw_toolbar_view_add_top_bar(view, adw_header_bar_new());
    GtkWidget *content = adw_preferences_page_new();
    adw_preferences_page_add(ADW_PREFERENCES_PAGE(content), group);
    adw_toolbar_view_set_content(view, content);
    adw_preferences_dialog_push_subpage(preferences_dialog(self), adw_navigation_page_new(GTK_WIDGET(view), title));
}

static void edit_arl(GeezerPreferences *self, const gchar *id)
{
    /* Instantiate only the same credential group as first use. Popping the
     * page destroys the entry, so every visit starts blank and masked. */
    g_autoptr(GtkBuilder) builder = gtk_builder_new();
    const gchar *objects[] = {"credentials", NULL};
    gtk_builder_add_objects_from_resource(builder, GEEZER_APP_PATH "/preferences.ui", objects, NULL);
    GtkWidget *text = setup_credentials(self, builder, id);
    gtk_button_set_label(GTK_BUTTON(gtk_builder_get_object(builder, "connect_account")), id ? "Save" : "Add account");
    push_accounts_page(self, id ? "Change ARL" : "Add account",
                       ADW_PREFERENCES_GROUP(gtk_builder_get_object(builder, "credentials")));
    gtk_widget_grab_focus(text);
}

static void remove_response(AdwAlertDialog *dialog, const gchar *response, GeezerPreferences *self)
{
    if (!strcmp(response, "remove") && self->accounts)
        change_account(self, GEEZER_ACCOUNT_REMOVE, g_object_get_data(G_OBJECT(dialog), "profile-id"), NULL);
}

static void account_menu_action(GSimpleAction *action, GVariant *value, gpointer data)
{
    GeezerPreferences *self = data;
    if (!self->accounts || self->account_task) return;
    const gchar *id = g_variant_get_string(value, NULL);
    if (!strcmp(g_action_get_name(G_ACTION(action)), "renew")) {
        edit_arl(self, id);
        return;
    }
    g_autofree gchar *body = g_strdup_printf("This removes account %s, its settings and its queue from this device only. Nothing changes on Deezer.", id);
    AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new("Remove from Geezer?", body));
    adw_alert_dialog_add_responses(dialog, "cancel", "Cancel", "remove", "Remove", NULL);
    adw_alert_dialog_set_response_appearance(dialog, "remove", ADW_RESPONSE_DESTRUCTIVE);
    adw_alert_dialog_set_close_response(dialog, "cancel");
    g_object_set_data_full(G_OBJECT(dialog), "profile-id", g_strdup(id), g_free);
    g_signal_connect_object(dialog, "response", G_CALLBACK(remove_response), self, 0);
    adw_dialog_present(ADW_DIALOG(dialog), GTK_WIDGET(self->accounts));
}

static void show_accounts(GeezerPreferences *self)
{
    if (!self->builder) show_preferences(self, TRUE);
    if (!self->builder || self->accounts) return;
    GtkWidget *list = gtk_list_box_new();
    g_set_weak_pointer(&self->accounts, GTK_LIST_BOX(list));
    gtk_list_box_set_selection_mode(self->accounts, GTK_SELECTION_NONE);
    gtk_widget_add_css_class(list, "boxed-list");
    const char *names[] = {"renew", "remove"};
    g_autoptr(GSimpleActionGroup) group = g_simple_action_group_new();
    for (guint i = 0; i < G_N_ELEMENTS(names); ++i) {
        g_autoptr(GSimpleAction) action = g_simple_action_new(names[i], G_VARIANT_TYPE_STRING);
        g_signal_connect_object(action, "activate", G_CALLBACK(account_menu_action), self, 0);
        g_action_map_add_action(G_ACTION_MAP(group), G_ACTION(action));
    }
    gtk_widget_insert_action_group(list, "profile", G_ACTION_GROUP(group));
    fill_accounts(self, self->accounts, FALSE);
    AdwPreferencesGroup *section = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
    adw_preferences_group_add(section, list);
    push_accounts_page(self, "Accounts", section);
}

static void account_activated(AdwActionRow *row, GeezerPreferences *self)
{
    g_autofree gchar *id = g_strdup(g_object_get_data(G_OBJECT(row), "profile-id"));
    GtkWidget *popup = gtk_widget_get_ancestor(GTK_WIDGET(row), GTK_TYPE_POPOVER);
    if (popup) gtk_popover_popdown(GTK_POPOVER(popup));
    if (!id) {
        if (popup) show_accounts(self);
        else edit_arl(self, NULL);
    } else if (g_strcmp0(id, geezer_controller_account_id(self->controller)))
        change_account(self, GEEZER_ACCOUNT_SWITCH, id, NULL);
    else if (!popup) adw_preferences_dialog_pop_subpage(preferences_dialog(self));
}

static void fill_accounts(GeezerPreferences *self, GtkListBox *list, gboolean quick)
{
    geezer_cancel_widget_images(GTK_WIDGET(list));
    gtk_list_box_remove_all(list);
    for (guint i = 0; i <= self->profiles->len; ++i) {
        GeezerProfile *profile = i < self->profiles->len ? g_ptr_array_index(self->profiles, i) : NULL;
        AdwActionRow *row = ADW_ACTION_ROW(adw_action_row_new());
        adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
        adw_action_row_set_title_lines(row, 1);
        adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), profile ? profile->name : quick ? "Manage accounts" : "Add account");
        gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), TRUE);
        g_signal_connect_object(row, "activated", G_CALLBACK(account_activated), self, 0);
        gtk_list_box_append(list, GTK_WIDGET(row));
        if (!profile) {
            adw_action_row_add_prefix(row, gtk_image_new_from_icon_name(quick ? "preferences-system-symbolic" : "list-add-symbolic"));
            break;
        }
        g_object_set_data_full(G_OBJECT(row), "profile-id", g_strdup(profile->id), g_free);
        for (guint j = 0; j < self->profiles->len; ++j) {
            GeezerProfile *other = g_ptr_array_index(self->profiles, j);
            if (profile != other && !strcmp(profile->name, other->name)) {
                adw_action_row_set_subtitle(row, profile->id);
                break;
            }
        }
        GtkWidget *avatar = adw_avatar_new(quick ? 28 : 36, profile->name, TRUE);
        geezer_application_bind_image(self->app, avatar, profile->art_uri);
        adw_action_row_add_prefix(row, avatar);
        if (!g_strcmp0(profile->id, geezer_controller_account_id(self->controller))) {
            GtkWidget *tick = gtk_image_new_from_icon_name("object-select-symbolic");
            gtk_widget_add_css_class(tick, "accent");
            gtk_widget_set_tooltip_text(tick, "Active account");
            adw_action_row_add_suffix(row, tick);
        }
        if (quick) continue;
        g_autoptr(GMenu) menu = g_menu_new();
        g_autofree char *renew = g_strconcat("profile.renew::", profile->id, NULL);
        g_autofree char *remove = g_strconcat("profile.remove::", profile->id, NULL);
        g_menu_append(menu, "Change ARL", renew);
        g_menu_append(menu, "Remove from Geezer", remove);
        GtkWidget *button = gtk_menu_button_new();
        gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(button), "view-more-symbolic");
        gtk_menu_button_set_menu_model(GTK_MENU_BUTTON(button), G_MENU_MODEL(menu));
        gtk_widget_set_tooltip_text(button, "Account options");
        gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
        gtk_widget_add_css_class(button, "flat");
        adw_action_row_add_suffix(row, button);
    }
}

void geezer_preferences_present(GeezerPreferences *self, gboolean account)
{
    if (!account || !self->account_button || self->builder || !self->profiles || self->profiles->len < 2) {
        show_preferences(self, account);
        return;
    }
    if (self->account_task || self->quitting) return;
    GtkWidget *popup = gtk_popover_new();
    GtkWidget *list = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
    gtk_widget_add_css_class(list, "navigation-sidebar");
    fill_accounts(self, GTK_LIST_BOX(list), TRUE);
    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroll), 400);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroll), TRUE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), list);
    gtk_popover_set_child(GTK_POPOVER(popup), scroll);
    gtk_widget_set_parent(popup, self->account_button);
    g_signal_connect(popup, "closed", G_CALLBACK(gtk_widget_unparent), NULL);
    gtk_popover_popup(GTK_POPOVER(popup));
}

static void apply_color_style(GeezerColorStyle style)
{
    AdwColorScheme scheme = style == GEEZER_COLOR_DARK ? ADW_COLOR_SCHEME_FORCE_DARK :
                            style == GEEZER_COLOR_LIGHT ? ADW_COLOR_SCHEME_FORCE_LIGHT : ADW_COLOR_SCHEME_DEFAULT;
    adw_style_manager_set_color_scheme(adw_style_manager_get_default(), scheme);
}

static void quality_option_update(GeezerController *controller, GtkListItem *item)
{
    guint i = gtk_list_item_get_position(item);
    if (i >= GEEZER_QUALITY_COUNT) return;
    gboolean allowed = !(geezer_controller_quality_limits(controller) & (1u << i));
    gtk_list_item_set_selectable(item, allowed);
    gtk_list_item_set_activatable(item, allowed);
    gtk_list_item_set_focusable(item, allowed);
    gtk_widget_set_sensitive(gtk_list_item_get_child(item), allowed);
}

static void quality_option_setup(GtkListItemFactory *factory, GtkListItem *item, GeezerController *controller)
{
    (void)factory;
    GtkWidget *label = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_list_item_set_child(item, label);
    g_signal_connect_object(controller, "account-changed", G_CALLBACK(quality_option_update), item, 0);
}

static void quality_option_bind(GtkListItemFactory *factory, GtkListItem *item, GeezerController *controller)
{
    (void)factory;
    GtkStringObject *option = gtk_list_item_get_item(item);
    gtk_label_set_text(GTK_LABEL(gtk_list_item_get_child(item)), gtk_string_object_get_string(option));
    quality_option_update(controller, item);
}

static guint preference_value(GeezerPreferences *self, GeezerPreference key)
{
    if (self->pending_preferences & (1u << key)) return self->preference_values[key];
    const GeezerConfig *config = geezer_controller_config(self->controller);
    if (key == GEEZER_PREF_STYLE) return config->color_style;
    if (key == GEEZER_PREF_ACCENT) return config->accent_color;
    if (key == GEEZER_PREF_QUEUE_CONTINUATION) return config->queue_continuation;
    if (key == GEEZER_PREF_NORMALISE_VOLUME) return config->normalise_volume;
    if (key == GEEZER_PREF_QUIT_ON_CLOSE) return config->quit_on_close;
    if (key == GEEZER_PREF_SEND_LISTENING_HISTORY) return !config->disable_listening_history;
    if (key == GEEZER_PREF_SHOW_LYRICS) return config->show_lyrics;
    GeezerQuality quality = geezer_quality_from_name(config->quality);
    return (guint)quality < GEEZER_QUALITY_COUNT ? quality : GEEZER_QUALITY_128;
}

static void refresh_accent(GeezerPreferences *self)
{
    AdwStyleManager *style = adw_style_manager_get_for_display(gdk_display_get_default());
    guint choice = preference_value(self, GEEZER_PREF_ACCENT);
    g_autofree gchar *css = NULL;
    if (choice && !adw_style_manager_get_high_contrast(style)) {
        /* Only the System swatch must bypass the app-wide accent. */
        g_autoptr(GdkRGBA) system = adw_style_manager_get_accent_color_rgba(style);
        g_autofree char *swatch = gdk_rgba_to_string(system);
        css = g_strdup_printf(":root { --accent-bg-color: var(--accent-%s); }"
                              ".accent-swatch.system { background-color: %s; }", geezer_accent_names[choice], swatch);
    }
    gtk_css_provider_load_from_string(self->accent_css, css ? css : "");
}

static gboolean accent_check(GBinding *binding G_GNUC_UNUSED, const GValue *selected, GValue *opacity, gpointer option)
{
    g_value_set_double(opacity, g_value_get_object(selected) == option ? 1.0 : 0.0);
    return TRUE;
}

static void accent_item_bind(GtkListItemFactory *factory G_GNUC_UNUSED, GtkListItem *item, AdwComboRow *row)
{
    GtkStringObject *option = gtk_list_item_get_item(item);
    const gchar *name = gtk_string_object_get_string(option);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *swatch = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0), *label = gtk_label_new(name);
    g_autofree gchar *key = g_ascii_strdown(name, -1);
    gtk_widget_add_css_class(swatch, "accent-swatch");
    gtk_widget_add_css_class(swatch, key);
    gtk_widget_set_valign(swatch, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(box), swatch);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_widget_set_hexpand(label, TRUE);
    gtk_box_append(GTK_BOX(box), label);
    gtk_list_item_set_child(item, box);
    if (gtk_widget_get_ancestor(box, GTK_TYPE_POPOVER)) {
        GtkWidget *check = g_object_new(GTK_TYPE_IMAGE, "icon-name", "object-select-symbolic",
                                        "accessible-role", GTK_ACCESSIBLE_ROLE_PRESENTATION, NULL);
        gtk_box_append(GTK_BOX(box), check);
        g_object_bind_property_full(row, "selected-item", check, "opacity", G_BINDING_SYNC_CREATE,
                                    accent_check, NULL, g_object_ref(option), g_object_unref);
    }
}

static void setup_accent(AdwComboRow *row)
{
    g_autoptr(GtkStringList) names = gtk_string_list_new(NULL);
    for (guint i = 0; geezer_accent_names[i]; ++i) {
        gchar *label = g_strdup(geezer_accent_names[i]);
        label[0] = g_ascii_toupper(label[0]);
        gtk_string_list_take(names, label);
    }
    g_autoptr(GtkListItemFactory) factory = gtk_signal_list_item_factory_new();
    g_signal_connect_object(factory, "bind", G_CALLBACK(accent_item_bind), row, 0);
    adw_combo_row_set_factory(row, factory);
    adw_combo_row_set_model(row, G_LIST_MODEL(names));
}

/* Only local, single-value settings. The EQ has its own editor and Private
 * Profile is a remote operation, not a saved switch. */
static const struct {
    const char *id;
    /* Opt-outs apply immediately. Only a successful, still-current save can opt in. */
    void (*opt_in)(GeezerController *, gboolean);
    const char *off_message;
} rows[GEEZER_PREF_COUNT] = {
    [GEEZER_PREF_STYLE] = {"color_style"},
    [GEEZER_PREF_ACCENT] = {"accent_color"},
    [GEEZER_PREF_QUALITY] = {"streaming_quality"},
    [GEEZER_PREF_QUIT_ON_CLOSE] = {"quit_on_close"},
    [GEEZER_PREF_NORMALISE_VOLUME] = {"normalise_volume"},
    [GEEZER_PREF_SEND_LISTENING_HISTORY] = {"send_listening_history", geezer_controller_set_send_listening_history,
        "Listening history is off for this session."},
    [GEEZER_PREF_SHOW_LYRICS] = {"show_lyrics", geezer_controller_set_show_lyrics,
        "Lyrics are off for this session."},
    [GEEZER_PREF_QUEUE_CONTINUATION] = {"queue_continuation", geezer_controller_set_queue_continuation,
        "Queue continuation is off for this session."}
};

static void sync_preferences(GeezerPreferences *self)
{
    if (!self->builder) return;
    self->syncing_preferences = TRUE;
    for (GeezerPreference key = 0; key < GEEZER_PREF_COUNT; ++key) {
        if (!rows[key].id) continue;
        GtkWidget *row = GTK_WIDGET(gtk_builder_get_object(self->builder, rows[key].id));
        guint value = preference_value(self, key);
        if (ADW_IS_COMBO_ROW(row)) adw_combo_row_set_selected(ADW_COMBO_ROW(row), value);
        else adw_switch_row_set_active(ADW_SWITCH_ROW(row), value);
        if (key == GEEZER_PREF_QUALITY) {
            guint limits = geezer_controller_quality_limits(self->controller);
            adw_action_row_set_subtitle(ADW_ACTION_ROW(row), (limits & (1u << value)) ?
                "Saved quality unavailable. New streams use MP3 128 kbit/s." :
                limits ? "Disabled formats are unavailable on this account." : "");
        }
        gboolean enabled = !(self->pending_preferences & (1u << key));
        if (geezer_preference_is_account(key) && !geezer_controller_authenticated(self->controller)) enabled = FALSE;
        if (key == GEEZER_PREF_NORMALISE_VOLUME && !geezer_player_has_preamp(geezer_controller_player(self->controller)))
            enabled = FALSE;
        gtk_widget_set_sensitive(row, enabled);
    }
    self->syncing_preferences = FALSE;
}

static void save_preference(GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
    (void)source; (void)cancel;
    const PreferenceEdit *edit = data;
    GError *error = NULL;
    if (geezer_config_save_preference(edit->id, edit->key, edit->value, &edit->eq, &error)) g_task_return_boolean(task, TRUE);
    else g_task_return_error(task, error);
}

static void start_preference_save(GeezerPreferences *self, GeezerPreference key);

static void preference_saved(GTask *task, GParamSpec *spec, GeezerPreferences *self)
{
    (void)spec;
    const PreferenceEdit *edit = g_task_get_task_data(task);
    g_autoptr(GError) error = NULL;
    if (g_task_propagate_boolean(task, &error)) {
        switch (edit->key) {
        case GEEZER_PREF_EQUALISER: geezer_controller_equaliser_saved(self->controller, &edit->eq); break;
        case GEEZER_PREF_STYLE: geezer_controller_set_color_style(self->controller, edit->value); break;
        case GEEZER_PREF_ACCENT: geezer_controller_set_accent_color(self->controller, edit->value); break;
        case GEEZER_PREF_QUALITY: geezer_controller_set_quality(self->controller, edit->value); break;
        case GEEZER_PREF_NORMALISE_VOLUME: geezer_controller_set_normalise_volume(self->controller, edit->value); break;
        case GEEZER_PREF_QUIT_ON_CLOSE: geezer_controller_set_quit_on_close(self->controller, edit->value); break;
        case GEEZER_PREF_SEND_LISTENING_HISTORY:
        case GEEZER_PREF_SHOW_LYRICS:
        case GEEZER_PREF_QUEUE_CONTINUATION:
            if (edit->value && self->preference_values[edit->key])
                rows[edit->key].opt_in(self->controller, TRUE);
            break;
        case GEEZER_PREF_COUNT: g_assert_not_reached();
        }
    }
    if (edit->key == GEEZER_PREF_SEND_LISTENING_HISTORY || edit->key == GEEZER_PREF_SHOW_LYRICS) {
        for (guint i = 0; self->profiles && i < self->profiles->len; ++i) {
            GeezerProfile *profile = g_ptr_array_index(self->profiles, i);
            if (strcmp(profile->id, edit->id)) continue;
            if (edit->key == GEEZER_PREF_SHOW_LYRICS) profile->lyrics_save_failed = error != NULL;
            else profile->history_save_failed = error != NULL;
            break;
        }
    }
    if (self->preference_values[edit->key] == edit->value) {
        self->pending_preferences &= ~(1u << edit->key);
        if (error && edit->key == GEEZER_PREF_ACCENT) refresh_accent(self);
        if (error && edit->key == GEEZER_PREF_STYLE) apply_color_style(preference_value(self, GEEZER_PREF_STYLE));
    }
    if (self->pending_preferences)
        start_preference_save(self, g_bit_nth_lsf(self->pending_preferences, -1));
    sync_preferences(self);
    if (error) {
        if (rows[edit->key].off_message)
            g_prefix_error(&error, "%s Could not save the preference: ", rows[edit->key].off_message);
        AdwDialog *dialog = self->window ? adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self->window)) : NULL;
        if (self->quitting) g_message("Geezer preferences: %s", error->message);
        else if (ADW_IS_PREFERENCES_DIALOG(dialog))
            adw_preferences_dialog_add_toast(ADW_PREFERENCES_DIALOG(dialog), adw_toast_new(error->message));
        else geezer_application_notice(self->app, error->message);
    }
}

static void preference_edit_free(gpointer data)
{
    PreferenceEdit *edit = data;
    g_clear_pointer(&edit->eq.named, g_array_unref);
    g_free(edit);
}

static void start_preference_save(GeezerPreferences *self, GeezerPreference key)
{
    /* The worker gets only an immutable edit, never credentials, a widget or a
     * controller. Finish one read-modify-write before admitting another. */
    PreferenceEdit *edit = g_new0(PreferenceEdit, 1);
    edit->key = key; edit->value = self->preference_values[key];
    if (geezer_preference_is_account(key)) g_strlcpy(edit->id, geezer_controller_account_id(self->controller), sizeof edit->id);
    if (key == GEEZER_PREF_EQUALISER) {
        GeezerEqualiser eq = geezer_player_get_equaliser(geezer_controller_player(self->controller));
        geezer_equaliser_assign(&edit->eq, &eq);
    }
    g_autoptr(GTask) task = g_task_new(NULL, NULL, NULL, NULL);
    g_task_set_task_data(task, edit, preference_edit_free);
    g_signal_connect_object(task, "notify::completed", G_CALLBACK(preference_saved), self, 0);
    g_task_run_in_thread(task, save_preference);
}

static void queue_preference(GeezerPreferences *self, GeezerPreference key, guint value)
{
    gboolean idle = !self->pending_preferences;
    self->preference_values[key] = value;
    self->pending_preferences |= 1u << key;
    if (idle) start_preference_save(self, key);
}

static gboolean flush_equaliser(gpointer data)
{
    GeezerPreferences *self = data;
    if (self->eq_save_source) {
        g_clear_handle_id(&self->eq_save_source, g_source_remove);
        queue_preference(self, GEEZER_PREF_EQUALISER, self->preference_values[GEEZER_PREF_EQUALISER] + 1);
    }
    return G_SOURCE_REMOVE;
}

static void equaliser_changed(GeezerPreferences *self)
{
    if (self->quitting) return;
    g_clear_handle_id(&self->eq_save_source, g_source_remove);
    self->eq_save_source = g_timeout_add(300, flush_equaliser, self);
}

static void preference_changed(GObject *row, GParamSpec *spec G_GNUC_UNUSED, GeezerPreferences *self)
{
    if (!self->builder || self->syncing_preferences || self->account_task || self->quitting) return;
    GeezerPreference key;
    for (key = 0; key < GEEZER_PREF_COUNT; ++key)
        if (rows[key].id && row == gtk_builder_get_object(self->builder, rows[key].id)) break;
    if (key == GEEZER_PREF_COUNT) return; /* Retired dialog. */
    if (geezer_preference_is_account(key) && !geezer_controller_authenticated(self->controller)) return;
    guint value;
    if (ADW_IS_COMBO_ROW(row)) {
        if (!adw_combo_row_get_selected_item(ADW_COMBO_ROW(row))) return;
        value = adw_combo_row_get_selected(ADW_COMBO_ROW(row));
    } else value = adw_switch_row_get_active(ADW_SWITCH_ROW(row));
    if (value == preference_value(self, key)) return;
    if (key == GEEZER_PREF_QUALITY) {
        if (value >= GEEZER_QUALITY_COUNT) return;
        if (geezer_controller_quality_limits(self->controller) & (1u << value)) {
            sync_preferences(self);
            return;
        }
    }
    queue_preference(self, key, value);
    if (key == GEEZER_PREF_STYLE) apply_color_style(value);
    if (key == GEEZER_PREF_ACCENT) refresh_accent(self);
    if (!value && rows[key].opt_in) rows[key].opt_in(self->controller, FALSE);
    sync_preferences(self);
}


static void sync_profile_privacy(GeezerController *controller, GtkBuilder *builder)
{
    AdwSwitchRow *row = ADW_SWITCH_ROW(gtk_builder_get_object(builder, "private_profile"));
    gboolean connected = geezer_controller_authenticated(controller);
    GeezerProfilePrivacy state = connected ? geezer_controller_profile_privacy(controller) : GEEZER_PROFILE_UNKNOWN;
    gboolean editable = geezer_controller_profile_privacy_editable(controller);
    const char *subtitle;
    switch (state) {
    case GEEZER_PROFILE_PUBLIC:
    case GEEZER_PROFILE_PRIVATE:
        subtitle = "Hide your music and feed from other users.";
        break;
    case GEEZER_PROFILE_BUSY: subtitle = "Checking profile visibility with Deezer…"; break;
    case GEEZER_PROFILE_UNAVAILABLE: subtitle = "Could not verify profile visibility. Reopen Preferences to try again."; break;
    default: subtitle = connected ? "Profile visibility has not been verified." : "Connect to Deezer to check profile visibility."; break;
    }
    adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);
    gtk_widget_set_sensitive(GTK_WIDGET(row), editable);
    adw_switch_row_set_active(row, state == GEEZER_PROFILE_PRIVATE);
}

static void refresh_account_page(GeezerPreferences *self)
{
    GtkBuilder *builder = self->builder;
    if (!builder) return;
    GeezerController *controller = self->controller;
    gboolean connected = geezer_controller_authenticated(controller);
    gboolean saved = connected || (self->profiles && self->profiles->len);
    GtkLabel *label = GTK_LABEL(gtk_builder_get_object(builder, "profile_name"));
    const gchar *name = geezer_controller_account_name(controller);
    g_autofree gchar *valid = g_utf8_make_valid(name && *name ? name : "Connect to Deezer", -1);
    gtk_label_set_text(label, valid);
    adw_avatar_set_text(ADW_AVATAR(gtk_builder_get_object(builder, "profile_avatar")), connected ? gtk_label_get_text(label) : NULL);
    gtk_widget_set_visible(GTK_WIDGET(gtk_builder_get_object(builder, "change_account")), saved);
    gtk_widget_set_visible(GTK_WIDGET(gtk_builder_get_object(builder, "credentials")), !saved);
    GtkEditable *entry = GTK_EDITABLE(gtk_builder_get_object(builder, "arl"));
    if (saved) gtk_editable_set_text(entry, "");
    else adw_dialog_set_focus(ADW_DIALOG(preferences_dialog(self)), GTK_WIDGET(gtk_editable_get_delegate(entry)));
    sync_profile_privacy(controller, builder);
    if (connected && (!self->account_task || self->accounts))
        geezer_controller_request_profile_privacy(controller, GEEZER_PROFILE_UNKNOWN);
}

static void privacy_changed(AdwSwitchRow *row, GParamSpec *spec G_GNUC_UNUSED, GeezerPreferences *self)
{
    if (self->builder && !self->quitting && G_OBJECT(row) == gtk_builder_get_object(self->builder, "private_profile"))
        geezer_controller_request_profile_privacy(self->controller, adw_switch_row_get_active(row) ? GEEZER_PROFILE_PRIVATE : GEEZER_PROFILE_PUBLIC);
}

static void preferences_closed(AdwDialog *dialog, GeezerPreferences *self)
{
    if (self->builder && G_OBJECT(dialog) == gtk_builder_get_object(self->builder, "preferences")) {
        flush_equaliser(self);
        g_clear_weak_pointer(&self->accounts);
        g_clear_object(&self->builder);
    }
}

static void preference_hint(GtkBuilder *builder, const char *id, const char *text, const char *unavailable)
{
    GtkWidget *row = GTK_WIDGET(gtk_builder_get_object(builder, id));
    g_autofree char *detail = unavailable ? g_strconcat(text, " ", unavailable, NULL) : NULL;
    if (unavailable) adw_action_row_set_subtitle(ADW_ACTION_ROW(row), unavailable);
    /* AdwActionRow's described-by subtitle takes precedence even when empty. */
    gtk_accessible_reset_relation(GTK_ACCESSIBLE(row), GTK_ACCESSIBLE_RELATION_DESCRIBED_BY);
    gtk_accessible_update_property(GTK_ACCESSIBLE(row), GTK_ACCESSIBLE_PROPERTY_DESCRIPTION, detail ? detail : text, -1);
    geezer_control_hint(row, text);
}

static void playback_page_mapped(GtkWidget *page, GeezerPreferences *self)
{
    g_signal_handlers_disconnect_by_data(page, self);
    if (self->builder && gtk_builder_get_object(self->builder, "playback") == G_OBJECT(page))
        geezer_equaliser_setup(self->builder, geezer_controller_player(self->controller));
}

static void show_preferences(GeezerPreferences *self, gboolean account)
{
    if (!self->window) g_application_activate(G_APPLICATION(self->app));
    if (!self->window || self->quitting || self->account_task) return;
    if (!self->builder) {
        GtkBuilder *builder = self->builder = gtk_builder_new_from_resource(GEEZER_APP_PATH "/preferences.ui");
        g_object_bind_property(self->account_avatar, "custom-image", gtk_builder_get_object(builder, "profile_avatar"),
                               "custom-image", G_BINDING_SYNC_CREATE);
        g_signal_connect_object(gtk_builder_get_object(builder, "change_account"), "clicked", G_CALLBACK(show_accounts), self, G_CONNECT_SWAPPED);
        setup_credentials(self, builder, NULL);
        setup_accent(ADW_COMBO_ROW(gtk_builder_get_object(builder, "accent_color")));
        preference_hint(builder, "quit_on_close", "Stop playback and quit when the main window closes.", NULL);
        preference_hint(builder, "queue_continuation", "Play related tracks from Deezer when the last queued track finishes.", NULL);
        preference_hint(builder, "normalise_volume", "Reduce loud tracks in mixed playback. Tracks played from albums keep their original levels.",
                        geezer_player_has_preamp(geezer_controller_player(self->controller)) ? NULL : "Requires the GStreamer audioamplify plug-in.");
        sync_preferences(self);
        g_signal_connect_object(gtk_builder_get_object(builder, "playback"), "map", G_CALLBACK(playback_page_mapped), self, 0);
        g_signal_connect_object(gtk_builder_get_object(builder, "preferences"), "closed", G_CALLBACK(preferences_closed), self, 0);
        g_signal_connect_object(gtk_builder_get_object(builder, "private_profile"), "notify::active", G_CALLBACK(privacy_changed), self, 0);
        g_signal_connect_object(self->controller, "profile-privacy-changed", G_CALLBACK(sync_profile_privacy), builder, 0);
        refresh_account_page(self);

        AdwComboRow *quality = ADW_COMBO_ROW(gtk_builder_get_object(builder, "streaming_quality"));
        g_autoptr(GtkListItemFactory) factory = gtk_signal_list_item_factory_new();
        g_signal_connect_object(factory, "setup", G_CALLBACK(quality_option_setup), self->controller, 0);
        g_signal_connect_object(factory, "bind", G_CALLBACK(quality_option_bind), self->controller, 0);
        adw_combo_row_set_list_factory(quality, factory);
        for (GeezerPreference key = 0; key < GEEZER_PREF_COUNT; ++key) {
            if (!rows[key].id) continue;
            GObject *row = gtk_builder_get_object(builder, rows[key].id);
            g_signal_connect_object(row, ADW_IS_COMBO_ROW(row) ? "notify::selected" : "notify::active",
                                    G_CALLBACK(preference_changed), self, 0);
        }
    }
    AdwPreferencesDialog *dialog = preferences_dialog(self);
    if (account) adw_preferences_dialog_set_visible_page_name(dialog, "account");
    adw_dialog_present(ADW_DIALOG(dialog), GTK_WIDGET(self->window));
}

static gboolean prompt_account(gpointer data)
{
    GeezerPreferences *self = data;
    self->prompt_source = 0;
    if (self->window && !self->quitting && !self->builder && !geezer_controller_queue(self->controller)->len)
        show_preferences(self, TRUE);
    return G_SOURCE_REMOVE;
}

void geezer_preferences_maybe_prompt(GeezerPreferences *self)
{
    if (self->profiles && !geezer_application_connecting(self->app) && self->window && !self->prompted &&
        !geezer_controller_queue(self->controller)->len && !geezer_controller_authenticated(self->controller)) {
        self->prompted = TRUE;
        self->prompt_source = g_idle_add(prompt_account, self);
    }
}

void geezer_preferences_take_profiles(GeezerPreferences *self, GPtrArray *profiles)
{
    self->profiles = profiles ? profiles : g_ptr_array_new_with_free_func((GDestroyNotify)geezer_profile_free);
    refresh_account_page(self);
    geezer_preferences_maybe_prompt(self);
}

static void account_changed(GeezerController *controller, GeezerPreferences *self)
{
    sync_preferences(self);
    gboolean connected = geezer_controller_authenticated(controller);
    update_account_identity(self, connected ? geezer_controller_account_name(controller) : NULL,
        connected ? geezer_controller_account_art_uri(controller) : NULL);
    refresh_account_page(self);
}

GtkWidget *geezer_preferences_attach(GeezerPreferences *self, GtkWindow *window, AdwBreakpoint *compact)
{
    self->window = window;
    self->account_button = gtk_button_new();
    gtk_widget_set_name(self->account_button, "account-button");
    gtk_widget_add_css_class(self->account_button, "flat");
    gtk_widget_set_valign(self->account_button, GTK_ALIGN_START);
    gtk_actionable_set_action_name(GTK_ACTIONABLE(self->account_button), "app.account");
    GtkWidget *identity = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    self->account_avatar = ADW_AVATAR(adw_avatar_new(28, NULL, TRUE));
    gtk_widget_set_name(GTK_WIDGET(self->account_avatar), "account-avatar");
    self->account_name = GTK_LABEL(gtk_label_new(NULL));
    gtk_label_set_xalign(self->account_name, 0);
    gtk_label_set_ellipsize(self->account_name, PANGO_ELLIPSIZE_END);
    gtk_widget_set_name(GTK_WIDGET(self->account_name), "account-name");
    gtk_label_set_max_width_chars(self->account_name, 12);
    gtk_box_append(GTK_BOX(identity), GTK_WIDGET(self->account_avatar));
    gtk_box_append(GTK_BOX(identity), GTK_WIDGET(self->account_name));
    gtk_button_set_child(GTK_BUTTON(self->account_button), identity);
    adw_breakpoint_add_setters(compact, G_OBJECT(self->account_name), "visible", FALSE, NULL);
    account_changed(self->controller, self);
    return self->account_button;
}

void geezer_preferences_detach(GeezerPreferences *self)
{
    g_clear_weak_pointer(&self->accounts);
    g_clear_object(&self->builder);
    self->window = NULL;
    self->account_button = NULL;
    self->account_name = NULL;
    self->account_avatar = NULL;
}

gboolean geezer_preferences_changing_account(GeezerPreferences *self)
{ return self->account_task != NULL; }

gboolean geezer_preferences_quit_on_close(GeezerPreferences *self)
{ return preference_value(self, GEEZER_PREF_QUIT_ON_CLOSE); }

gboolean geezer_preferences_pending(GeezerPreferences *self)
{ return self->eq_save_source || self->pending_preferences || self->account_task; }

void geezer_preferences_prepare_quit(GeezerPreferences *self)
{
    self->quitting = TRUE;
    if (self->account_task) g_cancellable_cancel(g_task_get_cancellable(self->account_task));
    flush_equaliser(self);
}

static void preferences_finalize(GObject *object)
{
    GeezerPreferences *self = (GeezerPreferences *)object;
    g_clear_handle_id(&self->prompt_source, g_source_remove);
    g_clear_handle_id(&self->eq_save_source, g_source_remove);
    gtk_style_context_remove_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(self->accent_css));
    g_object_unref(self->accent_css);
    if (self->account_task) g_cancellable_cancel(g_task_get_cancellable(self->account_task));
    g_clear_object(&self->account_task);
    g_clear_pointer(&self->profiles, g_ptr_array_unref);
    G_OBJECT_CLASS(geezer_preferences_parent_class)->finalize(object);
}

static void geezer_preferences_class_init(GeezerPreferencesClass *klass)
{ klass->finalize = preferences_finalize; }
static void geezer_preferences_init(GeezerPreferences *self G_GNUC_UNUSED) {}

GeezerPreferences *geezer_preferences_new(GeezerApplication *application, GeezerController *controller)
{
    GeezerPreferences *self = g_object_new(geezer_preferences_get_type(), NULL);
    self->app = application;
    self->controller = controller;
    apply_color_style(geezer_controller_config(controller)->color_style);
    GdkDisplay *display = gdk_display_get_default();
    AdwStyleManager *style = adw_style_manager_get_for_display(display);
    self->accent_css = gtk_css_provider_new();
    gtk_style_context_add_provider_for_display(display, GTK_STYLE_PROVIDER(self->accent_css), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_signal_connect_object(style, "notify::high-contrast", G_CALLBACK(refresh_accent), self, G_CONNECT_SWAPPED);
    g_signal_connect_object(style, "notify::accent-color-rgba", G_CALLBACK(refresh_accent), self, G_CONNECT_SWAPPED);
    refresh_accent(self);
    g_signal_connect_object(geezer_controller_player(self->controller), "equaliser-changed",
        G_CALLBACK(equaliser_changed), self, G_CONNECT_SWAPPED);
    g_signal_connect_object(controller, "account-changed", G_CALLBACK(account_changed), self, 0);
    return self;
}

#ifdef GEEZER_TESTING
void geezer_preferences_test_profile(GeezerPreferences *self, const gchar *name, const gchar *art_uri)
{ update_account_identity(self, name, art_uri); }
#endif
