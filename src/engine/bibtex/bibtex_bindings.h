#ifndef BIBTEX_BINDINGS_H
#define BIBTEX_BINDINGS_H

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include "tectonic_bridge_core.h"

typedef struct {
  int min_crossrefs;
} BibtexConfig;

#ifdef __cplusplus
extern "C" {
#endif // __cplusplus

extern tt_history_t tt_engine_bibtex_main(const BibtexConfig *cfg,
                                          const char *aux_name);

#ifdef __cplusplus
} // extern "C"
#endif // __cplusplus

#endif /* BIBTEX_BINDINGS_H */
