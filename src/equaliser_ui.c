#include "equaliser_ui.h"
#include "equaliser_response.h"
#include "control_hint.h"
#include <adwaita.h>
#include <math.h>
#include <string.h>

#define PREVIEW_RATE 44100

/* Rounded labels in GStreamer's equalizer-10bands property order. */
static const guint hz[GEEZER_EQ_BANDS] = {29, 59, 119, 237, 474, 947, 1890, 3770, 7520, 15000};

typedef struct {
    GeezerPlayer *player;
    AdwSwitchRow *enabled;
    AdwPreferencesGroup *options;
    AdwComboRow *preset;
    GSimpleAction *delete; /* Borrowed from the menu button's action group. */
    AdwSpinRow *preamp;
    GtkRange *bands[GEEZER_EQ_BANDS];
    GtkWidget *plot;
    int rate;
    gboolean syncing;
} Editor;

static Editor *get_editor(GtkBuilder *builder)
{
    return g_object_get_data(G_OBJECT(builder), "editor");
}

static void editor_free(gpointer data)
{
    Editor *editor = data;
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(editor->plot), NULL, NULL, NULL);
    g_object_unref(editor->plot);
    g_object_unref(editor->player);
    g_free(editor);
}

static void update_band_hint(GtkRange *range, gpointer unused G_GNUC_UNUSED)
{
    double gain = round(gtk_range_get_value(range) * 10) / 10;
    char text[32];
    g_snprintf(text, sizeof text, "%s%.1f dB", gain > 0 ? "+" : gain < 0 ? "−" : "", fabs(gain));
    geezer_control_hint(GTK_WIDGET(range), text);
    gtk_accessible_update_property(GTK_ACCESSIBLE(range), GTK_ACCESSIBLE_PROPERTY_VALUE_TEXT, text, -1);
}

static void render(Editor *editor, const GeezerEqualiser *eq)
{
    const gdouble *bands = geezer_equaliser_bands(eq);
    editor->syncing = TRUE;
    adw_switch_row_set_active(editor->enabled, eq->enabled);
    gtk_widget_set_visible(GTK_WIDGET(editor->options), eq->enabled);
    adw_combo_row_set_selected(editor->preset, eq->preset);
    g_simple_action_set_enabled(editor->delete, geezer_equaliser_named(eq, eq->preset) != NULL);
    adw_spin_row_set_value(editor->preamp, geezer_equaliser_preamp(eq));
    for (guint i = 0; i < GEEZER_EQ_BANDS; i++)
        gtk_range_set_value(editor->bands[i], bands[i]);
    editor->syncing = FALSE;
    gtk_widget_queue_draw(editor->plot);
}

static void apply(Editor *editor, const GeezerEqualiser *eq)
{
    geezer_player_set_equaliser(editor->player, eq);
    render(editor, eq);
}

static void fork_custom(GeezerEqualiser *eq)
{
    if (eq->preset == GEEZER_EQ_CUSTOM) return;
    memcpy(eq->custom, geezer_equaliser_bands(eq), sizeof eq->custom);
    eq->custom_preamp_db = geezer_equaliser_preamp(eq);
    eq->preset = GEEZER_EQ_CUSTOM;
}

static void option_changed(GtkWidget *widget, GParamSpec *spec G_GNUC_UNUSED, GtkBuilder *builder)
{
    Editor *editor = get_editor(builder);
    if (editor->syncing) return;
    GeezerEqualiser eq = geezer_player_get_equaliser(editor->player);
    if (widget == GTK_WIDGET(editor->enabled)) {
        eq.enabled = adw_switch_row_get_active(editor->enabled);
    } else if (widget == GTK_WIDGET(editor->preamp)) {
        gdouble value = round(adw_spin_row_get_value(editor->preamp) * 10) / 10;
        if (value == geezer_equaliser_preamp(&eq)) return;
        fork_custom(&eq);
        eq.custom_preamp_db = value;
    } else {
        guint index = adw_combo_row_get_selected(editor->preset);
        if (index >= geezer_equaliser_count(&eq) || index == eq.preset) return;
        eq.preset = index;
    }
    apply(editor, &eq);
}

static void band_changed(GtkRange *range, GtkBuilder *builder)
{
    Editor *editor = get_editor(builder);
    if (editor->syncing) return;
    GeezerEqualiser eq = geezer_player_get_equaliser(editor->player);
    const gdouble *bands = geezer_equaliser_bands(&eq);
    guint i = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(range), "band"));
    /* The step increment handles keys; pointer drags can land between steps. */
    gdouble gain = round(gtk_range_get_value(range) * 10) / 10;
    if (gain == bands[i]) {
        gtk_range_set_value(range, gain);
        return;
    }
    fork_custom(&eq);
    eq.custom[i] = gain;
    apply(editor, &eq);
}

static const char *save_error(const GeezerEqualiser *eq, const char *name)
{
    if (!geezer_equaliser_name_valid(name)) return "Choose a valid name other than a built-in preset or Custom.";
    if (geezer_equaliser_count(eq) >= GEEZER_EQ_COUNT + GEEZER_EQ_MAX_NAMED &&
        geezer_equaliser_find_name(eq, name) < 0)
        return "All preset slots are in use. Enter a saved name to replace it.";
    return NULL;
}

static void name_changed(GtkEditable *entry, GtkBuilder *builder)
{
    AdwAlertDialog *dialog = ADW_ALERT_DIALOG(gtk_widget_get_ancestor(GTK_WIDGET(entry), ADW_TYPE_ALERT_DIALOG));
    if (!dialog) return;
    GeezerEqualiser eq = geezer_player_get_equaliser(get_editor(builder)->player);
    const char *error = save_error(&eq, gtk_editable_get_text(entry));
    adw_alert_dialog_set_response_enabled(dialog, "save", error == NULL);
    adw_alert_dialog_set_body(dialog, error ? error : "Save the current bands and preamp under this name.");
}

static void preset_response(AdwAlertDialog *dialog, const char *response, GtkBuilder *builder);

static AdwAlertDialog *preset_dialog(GtkBuilder *builder, const char *title, const char *body,
                                     const char *action, const char *label)
{
    AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new(title, body));
    gboolean saving = g_str_equal(action, "save");
    adw_alert_dialog_add_responses(dialog, "cancel", "Cancel", action, label, NULL);
    adw_alert_dialog_set_default_response(dialog, saving ? action : "cancel");
    adw_alert_dialog_set_close_response(dialog, "cancel");
    adw_alert_dialog_set_response_appearance(dialog, action, saving ? ADW_RESPONSE_SUGGESTED : ADW_RESPONSE_DESTRUCTIVE);
    g_signal_connect_object(dialog, "response", G_CALLBACK(preset_response), builder, 0);
    return dialog;
}

static void confirm_preset(GtkBuilder *builder, const char *name, gboolean deleting)
{
    g_autofree char *title = g_strdup_printf("%s “%s”?", deleting ? "Delete" : "Replace", name);
    AdwAlertDialog *dialog = preset_dialog(builder, title,
        deleting ? "The current sound will be kept as Custom." : "Replace its saved bands and preamp with the current settings.",
        deleting ? "delete" : "replace", deleting ? "Delete" : "Replace");
    g_object_set_data_full(G_OBJECT(dialog), "preset-name", g_strdup(name), g_free);
    adw_dialog_present(ADW_DIALOG(dialog), GTK_WIDGET(get_editor(builder)->preset));
}

static void preset_response(AdwAlertDialog *dialog, const char *response, GtkBuilder *builder)
{
    if (g_str_equal(response, "cancel")) return;
    Editor *editor = get_editor(builder);
    GeezerEqualiser eq = geezer_player_get_equaliser(editor->player);
    gboolean saving = g_str_equal(response, "save"), deleting = g_str_equal(response, "delete");
    const char *name = saving ? gtk_editable_get_text(GTK_EDITABLE(adw_alert_dialog_get_extra_child(dialog)))
                              : g_object_get_data(G_OBJECT(dialog), "preset-name");
    if (!name || save_error(&eq, name)) return;
    gint index = geezer_equaliser_find_name(&eq, name);
    if (saving && index >= 0) {
        confirm_preset(builder, name, FALSE);
        return;
    }
    if (!saving && (index < 0 || (deleting && (guint)index != eq.preset))) return;

    /* The snapshot borrows the player's immutable library. Only library edits copy it. */
    g_autoptr(GArray) library = eq.named ? g_array_copy(eq.named) : g_array_new(FALSE, FALSE, sizeof(GeezerNamedPreset));
    gboolean existing = index >= 0;
    if (deleting) {
        fork_custom(&eq);
        g_array_remove_index(library, index - GEEZER_EQ_COUNT);
    } else {
        GeezerNamedPreset preset = { .preamp_db = geezer_equaliser_preamp(&eq) };
        g_strlcpy(preset.name, name, sizeof preset.name);
        memcpy(preset.bands, geezer_equaliser_bands(&eq), sizeof preset.bands);
        if (existing) g_array_index(library, GeezerNamedPreset, index - GEEZER_EQ_COUNT) = preset;
        else {
            index = geezer_equaliser_count(&eq);
            g_array_append_val(library, preset);
        }
        eq.preset = index;
    }
    eq.named = library->len ? library : NULL;
    const char *items[] = { deleting ? NULL : name, NULL };
    editor->syncing = TRUE;
    gtk_string_list_splice(GTK_STRING_LIST(adw_combo_row_get_model(editor->preset)), index, existing, items);
    apply(editor, &eq);
}

static void preset_action(GSimpleAction *action, GVariant *parameter G_GNUC_UNUSED, GtkBuilder *builder)
{
    Editor *editor = get_editor(builder);
    GeezerEqualiser eq = geezer_player_get_equaliser(editor->player);
    if (g_str_equal(g_action_get_name(G_ACTION(action)), "reset")) {
        eq.preset = GEEZER_EQ_FLAT;
        eq.custom_preamp_db = 0;
        memset(eq.custom, 0, sizeof eq.custom);
        apply(editor, &eq);
        return;
    }
    if (action == editor->delete) {
        const GeezerNamedPreset *preset = geezer_equaliser_named(&eq, eq.preset);
        if (preset) confirm_preset(builder, preset->name, TRUE);
        return;
    }
    AdwAlertDialog *dialog = preset_dialog(builder, "Save preset", "Enter a name for the current bands and preamp.", "save", "Save");
    GtkWidget *entry = gtk_entry_new();
    gtk_widget_set_name(entry, "eq-preset-name");
    gtk_entry_set_max_length(GTK_ENTRY(entry), GEEZER_EQ_NAME_BYTES);
    gtk_accessible_update_property(GTK_ACCESSIBLE(entry), GTK_ACCESSIBLE_PROPERTY_LABEL, "Preset name", -1);
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "Preset name");
    gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
    adw_alert_dialog_set_extra_child(dialog, entry);
    adw_dialog_set_focus(ADW_DIALOG(dialog), entry);
    adw_alert_dialog_set_response_enabled(dialog, "save", FALSE);
    g_signal_connect_object(entry, "changed", G_CALLBACK(name_changed), builder, 0);
    adw_dialog_present(ADW_DIALOG(dialog), GTK_WIDGET(editor->preset));
}

static void add_preset_menu(Editor *editor, GtkBuilder *builder)
{
    static const struct { const char *name, *label; } items[] = {
        {"save", "Save as"}, {"delete", "Delete preset"}, {"reset", "Reset equaliser"}
    };
    g_autoptr(GSimpleActionGroup) group = g_simple_action_group_new();
    g_autoptr(GMenu) menu = g_menu_new();
    for (guint i = 0; i < G_N_ELEMENTS(items); ++i) {
        g_autoptr(GSimpleAction) action = g_simple_action_new(items[i].name, NULL);
        g_autofree char *name = g_strconcat("preset.", items[i].name, NULL);
        g_signal_connect_object(action, "activate", G_CALLBACK(preset_action), builder, 0);
        g_action_map_add_action(G_ACTION_MAP(group), G_ACTION(action));
        g_menu_append(menu, items[i].label, name);
    }
    editor->delete = G_SIMPLE_ACTION(g_action_map_lookup_action(G_ACTION_MAP(group), "delete"));
    GtkWidget *button = g_object_new(GTK_TYPE_MENU_BUTTON, "name", "eq-preset-actions", "icon-name", "view-more-symbolic",
        "menu-model", menu, "tooltip-text", "Preset actions", "has-frame", FALSE, "valign", GTK_ALIGN_CENTER, NULL);
    gtk_accessible_update_property(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_PROPERTY_LABEL, "Preset actions", -1);
    gtk_widget_insert_action_group(button, "preset", G_ACTION_GROUP(group));
    adw_action_row_add_suffix(ADW_ACTION_ROW(editor->preset), button);
    /* ComboRow adds its arrow first; keep it at the trailing edge. */
    GtkWidget *suffixes = gtk_widget_get_parent(button);
    if (GTK_IS_BOX(suffixes)) gtk_box_reorder_child_after(GTK_BOX(suffixes), button, NULL);
}

static void preview_rate(GeezerPlayer *player, GtkBuilder *builder)
{
    Editor *editor = get_editor(builder);
    int rate = geezer_player_get_equaliser_rate(player);
    if (rate == editor->rate) return;
    editor->rate = rate;
    g_autofree char *text = g_strdup_printf("Lower the preamp to avoid clipping when boosting bands. "
        "The solid line includes the preamp; the dashed line shows the bands alone. Preview %s %g kHz.",
        rate ? "at" : "assumes", (rate ? rate : PREVIEW_RATE) / 1000.0);
    geezer_control_hint(GTK_WIDGET(editor->preamp), text);
    gtk_accessible_update_property(GTK_ACCESSIBLE(editor->preamp), GTK_ACCESSIBLE_PROPERTY_DESCRIPTION, text, -1);
    gtk_widget_queue_draw(editor->plot);
}

/* Use the actual troughs: the zero marks and theme padding offset the
 * scales within their grid cells. The thumb stops at the rounded ends. */
static gboolean trough(GtkRange *band, GtkWidget *plot, graphene_point_t *centre, double *half)
{
    GdkRectangle rect;
    gtk_range_get_range_rect(band, &rect);
    *half = (rect.height - rect.width) / 2.0;
    graphene_point_t point = GRAPHENE_POINT_INIT(rect.x + rect.width / 2.0, rect.y + rect.height / 2.0);
    return gtk_widget_compute_point(GTK_WIDGET(band), plot, &point, centre);
}

static void draw_response(GtkDrawingArea *area, cairo_t *cr, int width G_GNUC_UNUSED, int height G_GNUC_UNUSED, gpointer data)
{
    Editor *editor = data;
    GtkWidget *plot = GTK_WIDGET(area);
    graphene_point_t first, last;
    double half;
    if (!trough(editor->bands[0], plot, &first, &half) ||
        !trough(editor->bands[GEEZER_EQ_BANDS - 1], plot, &last, &half) || half <= 0 || last.x <= first.x) return;

    GeezerEqualiser eq = geezer_player_get_equaliser(editor->player);
    GeezerEqResponse r = geezer_equaliser_response(geezer_equaliser_bands(&eq), editor->rate ? editor->rate : PREVIEW_RATE);
    /* The first centre lies (1 + step) / 2 times above the low edge. */
    double spacing = (last.x - first.x) / (GEEZER_EQ_BANDS - 1);
    double left = first.x - spacing * log((1 + r.step) / 2) / log(r.step);
    double high = MIN(GEEZER_EQ_MAX_HZ, r.rate / 2);
    double span = spacing * log(high / GEEZER_EQ_MIN_HZ) / log(r.step), mid = first.y, pixels = half / 9;
    cairo_rectangle(cr, left, mid - half, span, 2 * half);
    cairo_clip(cr);
    GdkRGBA ink;
    gtk_widget_get_color(gtk_widget_get_parent(plot), &ink);
    ink.alpha = 0.18;
    gdk_cairo_set_source_rgba(cr, &ink);
    cairo_set_line_width(cr, 1);
    cairo_move_to(cr, left, floor(mid) + 0.5);
    cairo_line_to(cr, left + span, floor(mid) + 0.5);
    cairo_stroke(cr);

    int steps = r.count ? ceil(span * gtk_widget_get_scale_factor(plot)) : 1;
    for (int i = 0; i <= steps; i++) {
        double t = (double)i / steps, hz = GEEZER_EQ_MIN_HZ * pow(high / GEEZER_EQ_MIN_HZ, t);
        cairo_line_to(cr, left + t * span, mid - pixels * geezer_equaliser_db(&r, hz));
    }
    gtk_widget_get_color(plot, &ink);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    double preamp = geezer_equaliser_preamp(&eq);
    if (preamp) {
        cairo_path_t *path = cairo_copy_path(cr);
        ink.alpha = 0.74;
        gdk_cairo_set_source_rgba(cr, &ink);
        cairo_set_line_width(cr, 1.5);
        cairo_set_dash(cr, (double[]){4, 3}, 2, 0);
        cairo_stroke(cr);
        cairo_set_dash(cr, NULL, 0, 0);
        cairo_translate(cr, 0, -pixels * preamp);
        cairo_append_path(cr, path);
        cairo_path_destroy(path);
    }
    ink.alpha = r.count || preamp ? 1 : 0.45;
    gdk_cairo_set_source_rgba(cr, &ink);
    cairo_set_line_width(cr, 2.25);
    cairo_stroke(cr);
}

static GtkWidget *band_controls(Editor *editor, GtkBuilder *builder)
{
    GtkGrid *grid = GTK_GRID(gtk_grid_new());
    gtk_grid_set_column_homogeneous(grid, TRUE);
    gtk_widget_set_direction(GTK_WIDGET(grid), GTK_TEXT_DIR_LTR);
    for (guint i = 0; i < GEEZER_EQ_BANDS; i++) {
        GtkWidget *scale = gtk_scale_new_with_range(GTK_ORIENTATION_VERTICAL, -9, 9, 0.1);
        editor->bands[i] = GTK_RANGE(scale);
        g_object_set_data(G_OBJECT(scale), "band", GUINT_TO_POINTER(i));
        g_autofree char *name = g_strdup_printf("eq-band-%u", i);
        g_autofree char *description = g_strdup_printf("%u Hz gain in decibels", hz[i]);
        gtk_widget_set_name(scale, name);
        gtk_accessible_update_property(GTK_ACCESSIBLE(scale), GTK_ACCESSIBLE_PROPERTY_LABEL, description, -1);
        gtk_widget_set_size_request(scale, -1, 140);
        gtk_range_set_inverted(GTK_RANGE(scale), TRUE);
        gtk_scale_set_has_origin(GTK_SCALE(scale), FALSE);
        gtk_scale_add_mark(GTK_SCALE(scale), 0, GTK_POS_LEFT, NULL);
        /* Let the scrollers handle wheels and touchpads; retain native drag and key input. */
        g_autoptr(GListModel) controllers = gtk_widget_observe_controllers(scale);
        for (guint j = 0; j < g_list_model_get_n_items(controllers); j++) {
            g_autoptr(GtkEventController) ctl = g_list_model_get_item(controllers, j);
            if (GTK_IS_EVENT_CONTROLLER_SCROLL(ctl)) gtk_event_controller_set_propagation_phase(ctl, GTK_PHASE_NONE);
        }
        g_autofree char *freq = hz[i] < 1000 ? g_strdup_printf("%u", hz[i]) : g_strdup_printf("%.3gk", hz[i] / 1000.0);
        GtkWidget *label = gtk_label_new(freq);
        gtk_widget_add_css_class(label, "caption");
        gtk_grid_attach(grid, scale, i, 0, 1, 1);
        gtk_grid_attach(grid, label, i, 1, 1, 1);
        update_band_hint(GTK_RANGE(scale), NULL);
        g_signal_connect_object(scale, "value-changed", G_CALLBACK(band_changed), builder, 0);
        g_signal_connect_after(scale, "value-changed", G_CALLBACK(update_band_hint), NULL);
    }
    editor->plot = g_object_ref_sink(gtk_drawing_area_new());
    gtk_widget_set_can_target(editor->plot, FALSE);
    gtk_widget_add_css_class(editor->plot, "accent");
    gtk_widget_add_css_class(editor->plot, "caption");
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(editor->plot), draw_response, editor, NULL);
    GtkOverlay *overlay = GTK_OVERLAY(gtk_overlay_new());
    gtk_overlay_set_child(overlay, editor->plot);
    gtk_overlay_add_overlay(overlay, GTK_WIDGET(grid));
    gtk_overlay_set_measure_overlay(overlay, GTK_WIDGET(grid), TRUE);
    GtkWidget *strip = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(strip), GTK_POLICY_AUTOMATIC, GTK_POLICY_NEVER);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(strip), GTK_WIDGET(overlay));
    return g_object_new(ADW_TYPE_PREFERENCES_ROW, "child", strip, "activatable", FALSE, "focusable", FALSE, NULL);
}

void geezer_equaliser_setup(GtkBuilder *builder, GeezerPlayer *player)
{
    AdwSwitchRow *row = ADW_SWITCH_ROW(gtk_builder_get_object(builder, "equaliser_row"));
    if (!geezer_player_has_equaliser(player)) {
        gtk_widget_set_sensitive(GTK_WIDGET(row), FALSE);
        adw_action_row_set_subtitle(ADW_ACTION_ROW(row), "Requires the GStreamer Good Plug-ins equaliser.");
        return;
    }
    Editor *editor = g_new0(Editor, 1);
    g_object_set_data_full(G_OBJECT(builder), "editor", editor, editor_free);
    editor->player = g_object_ref(player);
    editor->enabled = row;
    editor->options = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
    adw_preferences_page_add(ADW_PREFERENCES_PAGE(gtk_builder_get_object(builder, "playback")), editor->options);
    editor->preset = ADW_COMBO_ROW(adw_combo_row_new());
    gtk_widget_set_name(GTK_WIDGET(editor->preset), "eq-preset");
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(editor->preset), "Preset");
    adw_combo_row_set_use_subtitle(editor->preset, TRUE);
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(editor->preset), FALSE);
    adw_action_row_set_subtitle_lines(ADW_ACTION_ROW(editor->preset), 1);
    GeezerEqualiser eq = geezer_player_get_equaliser(player);
    g_autoptr(GtkStringList) model = gtk_string_list_new(geezer_eq_preset_labels);
    for (guint i = GEEZER_EQ_COUNT; i < geezer_equaliser_count(&eq); i++)
        gtk_string_list_append(model, geezer_equaliser_named(&eq, i)->name);
    adw_combo_row_set_model(editor->preset, G_LIST_MODEL(model));
    add_preset_menu(editor, builder);
    adw_preferences_group_add(editor->options, GTK_WIDGET(editor->preset));
    adw_preferences_group_add(editor->options, band_controls(editor, builder));
    editor->preamp = ADW_SPIN_ROW(adw_spin_row_new_with_range(-12, 0, 0.1));
    gtk_widget_set_name(GTK_WIDGET(editor->preamp), "eq-preamp");
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(editor->preamp), "Preamp (dB)");
    gtk_accessible_reset_relation(GTK_ACCESSIBLE(editor->preamp), GTK_ACCESSIBLE_RELATION_DESCRIBED_BY);
    editor->rate = -1;
    preview_rate(player, builder);
    g_signal_connect_object(player, "changed", G_CALLBACK(preview_rate), builder, 0);
    adw_spin_row_set_snap_to_ticks(editor->preamp, TRUE);
    adw_preferences_group_add(editor->options, GTK_WIDGET(editor->preamp));

    render(editor, &eq);
    g_signal_connect_object(editor->enabled, "notify::active", G_CALLBACK(option_changed), builder, 0);
    g_signal_connect_object(editor->preset, "notify::selected", G_CALLBACK(option_changed), builder, 0);
    g_signal_connect_object(editor->preamp, "notify::value", G_CALLBACK(option_changed), builder, 0);
}
