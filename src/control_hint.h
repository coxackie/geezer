#ifndef GEEZER_CONTROL_HINT_H
#define GEEZER_CONTROL_HINT_H

#include <gtk/gtk.h>

G_BEGIN_DECLS

/* Install or update a visual hint on the GTK thread. The control keeps its
 * own focus, input handling and accessible description/value. */
void geezer_control_hint(GtkWidget *widget, const char *text);

G_END_DECLS
#endif
