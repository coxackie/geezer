#ifndef GEEZER_CONTROLLER_PRIVATE_H
#define GEEZER_CONTROLLER_PRIVATE_H

#ifdef GEEZER_TESTING
#include "controller.h"
#include "service-private.h"

/* Force an unverified reset and exercise the startup authentication lane. */
void geezer_controller_set_account(GeezerController *self, const GeezerConfig *config);

/* The fixture owns userdata until all controller jobs have completed. Each
 * job snapshots the hook; it cannot change the production HTTP transport. */
void geezer_controller_test_set_transport(GeezerController *controller,
    GeezerTestTransport transport, gpointer userdata);
void geezer_controller_test_favourite_write_options(GeezerController *controller, GeezerTestWriteOption observe);
typedef enum {
    GEEZER_TEST_READ_ACCOUNT, GEEZER_TEST_READ_PAGE, GEEZER_TEST_READ_SUGGEST,
    GEEZER_TEST_READ_PLAYBACK, GEEZER_TEST_READ_COLLECTION
} GeezerTestReadLane;
void geezer_controller_test_expire_preload(GeezerController *controller);
/* Inspect the single eligible successor without exposing its signed URI. */
void geezer_controller_test_preparation(GeezerController *controller,
    guint64 *token, guint64 *serial, gboolean *resolving, gboolean *ready, gboolean *failed);
/* Includes completed workers awaiting delivery. PAGE is shared by navigation,
 * sorted discography replacements, retries and continuation. */
void geezer_controller_test_read_counts(GeezerController *controller,
    GeezerTestReadLane lane, guint *admitted, guint *pending, guint *idle);
#endif

#endif
