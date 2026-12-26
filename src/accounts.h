#ifndef GEEZER_ACCOUNTS_H
#define GEEZER_ACCOUNTS_H

#include "controller.h"

typedef enum {
    GEEZER_ACCOUNT_ADD, GEEZER_ACCOUNT_RENEW, GEEZER_ACCOUNT_SWITCH, GEEZER_ACCOUNT_REMOVE
} GeezerAccountAction;

/* Admit one change at a time, exclusive with preference saves. The returned
 * task owns its inputs and updates profiles and the controller on their main
 * context before completing. Cancellation stops verification, never a commit. */
GTask *geezer_account_change(GeezerController *controller, GPtrArray *profiles,
                             GeezerAccountAction action, const gchar *id, const gchar *arl);


#ifdef GEEZER_TESTING
/* Set before admitting removal in an isolated fixture. Runs on the commit worker. */
void geezer_account_test_set_remove_profile(gboolean (*remove_profile)(const gchar *, GError **));
#endif

#endif
