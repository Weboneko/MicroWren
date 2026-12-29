#include "mwren.h"

#include <string.h>

int mw_version_number(void) {
  return MW_VERSION_NUMBER;
}

const char *mw_version_string(void) {
  return MW_VERSION_STRING;
}

void mw_config_init(MwConfig *config) {
  if (config == NULL) {
    return;
  }
  memset(config, 0, sizeof(*config));
  config->initial_heap_size = 16u * 1024u;
}
