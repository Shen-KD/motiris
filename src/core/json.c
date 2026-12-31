/* json.c - JSON serialization with public libc allocation ownership. */
#include "motiris.h"

#include <stdlib.h>
#include <string.h>

char *motiris_json_print_malloc(const cJSON *item) {
  if (!item) return NULL;
  char *raw = cJSON_PrintUnformatted(item);
  if (!raw) return NULL;
  size_t length = strlen(raw);
  char *copy = malloc(length + 1);
  if (copy) memcpy(copy, raw, length + 1);
  cJSON_free(raw);
  return copy;
}
