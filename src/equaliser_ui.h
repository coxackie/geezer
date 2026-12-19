#ifndef GEEZER_EQUALISER_UI_H
#define GEEZER_EQUALISER_UI_H

#include <gtk/gtk.h>
#include "player.h"

G_BEGIN_DECLS

/* Call once per Preferences builder. The player owns the live settings. */
void geezer_equaliser_setup(GtkBuilder *builder, GeezerPlayer *player);

G_END_DECLS
#endif
