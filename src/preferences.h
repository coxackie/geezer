#ifndef GEEZER_PREFERENCES_H
#define GEEZER_PREFERENCES_H

#include "application.h"
#include "controller.h"

typedef struct _GeezerPreferences GeezerPreferences;

/* One main-context object per application session. The application owns the
 * reference and detaches each window before destroying its widget tree. */
GeezerPreferences *geezer_preferences_new(GeezerApplication *application, GeezerController *controller);
GtkWidget *geezer_preferences_attach(GeezerPreferences *self, GtkWindow *window, AdwBreakpoint *compact);
void geezer_preferences_detach(GeezerPreferences *self);
void geezer_preferences_take_profiles(GeezerPreferences *self, GPtrArray *profiles);
void geezer_preferences_maybe_prompt(GeezerPreferences *self);
void geezer_preferences_present(GeezerPreferences *self, gboolean account);
gboolean geezer_preferences_changing_account(GeezerPreferences *self);
gboolean geezer_preferences_quit_on_close(GeezerPreferences *self);
void geezer_preferences_prepare_quit(GeezerPreferences *self);
gboolean geezer_preferences_pending(GeezerPreferences *self);

#ifdef GEEZER_TESTING
void geezer_preferences_test_profile(GeezerPreferences *self, const gchar *name, const gchar *art_uri);
#endif

#endif
