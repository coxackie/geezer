#ifndef GEEZER_LYRICS_UI_H
#define GEEZER_LYRICS_UI_H

#include "controller.h"
#include <gtk/gtk.h>

GtkWidget *geezer_lyrics_pane_new(GeezerController *controller);
void geezer_lyrics_pane_update(GtkWidget *pane, gboolean visible);
void geezer_lyrics_pane_reset(GtkWidget *pane);

#endif
