#ifndef GEEZER_DISCOGRAPHY_FIXTURE_H
#define GEEZER_DISCOGRAPHY_FIXTURE_H

#include "json.h"
#include <glib.h>

/* Caller owns the document. The returned edges array and nodes belong to it.
 * Keep request matching and provider order in the individual transport tests. */
static inline cJSON *discography_fixture_connection(const gchar *artist_id,
    gboolean more, const gchar *end_cursor, cJSON **edges)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *data = cJSON_AddObjectToObject(root, "data");
    cJSON *artist = cJSON_AddObjectToObject(data, "artist");
    cJSON_AddStringToObject(artist, "id", artist_id);
    cJSON *albums = cJSON_AddObjectToObject(artist, "albums");
    *edges = cJSON_AddArrayToObject(albums, "edges");
    cJSON *info = cJSON_AddObjectToObject(albums, "pageInfo");
    cJSON_AddBoolToObject(info, "hasNextPage", more);
    if (end_cursor) cJSON_AddStringToObject(info, "endCursor", end_cursor);
    else cJSON_AddNullToObject(info, "endCursor");
    return root;
}

static inline cJSON *discography_fixture_node(cJSON *edges, const gchar *id,
    const gchar *title, const gchar *type)
{
    cJSON *edge = cJSON_CreateObject();
    cJSON_AddItemToArray(edges, edge);
    cJSON *node = cJSON_AddObjectToObject(edge, "node");
    cJSON_AddStringToObject(node, "id", id);
    cJSON_AddStringToObject(node, "displayTitle", title);
    cJSON_AddStringToObject(node, "type", type);
    return node;
}

#endif
