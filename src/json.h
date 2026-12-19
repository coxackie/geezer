#ifndef GEEZER_JSON_H
#define GEEZER_JSON_H

#include <cJSON.h>

/* Use these for all Geezer conversions, including worker fixtures. Callers
 * own results: cJSON_Delete() for trees, cJSON_free() for printed strings. */
cJSON *geezer_json_parse(const char *text);
/* Require a complete document; size includes the terminating NUL. */
cJSON *geezer_json_parse_document(const char *text, size_t size);
char *geezer_json_print(const cJSON *value);

#endif
