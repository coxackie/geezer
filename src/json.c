#include "json.h"
#include <glib.h>

/* cJSON 1.7.19 writes global parse-error state even on success. Numeric
 * parsing and printing may also consult localeconv(). Serialize only the
 * conversions we own, never I/O or operations on a worker's private tree. */
static GMutex conversion_lock;

cJSON *geezer_json_parse(const char *text)
{
    g_mutex_lock(&conversion_lock);
    cJSON *tree = cJSON_Parse(text);
    g_mutex_unlock(&conversion_lock);
    return tree;
}

cJSON *geezer_json_parse_document(const char *text, size_t size)
{
    g_mutex_lock(&conversion_lock);
    cJSON *tree = cJSON_ParseWithLengthOpts(text, size, NULL, 1);
    g_mutex_unlock(&conversion_lock);
    return tree;
}

char *geezer_json_print(const cJSON *value)
{
    g_mutex_lock(&conversion_lock);
    char *text = cJSON_PrintUnformatted(value);
    g_mutex_unlock(&conversion_lock);
    return text;
}
