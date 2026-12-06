/*
 * MIT License
 *
 * Copyright (c) 2023 Frédéric Bour <frederic.bour@lakaban.net>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to
 * deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */

#ifndef BIBTEX_H_
#define BIBTEX_H_

#include <stdbool.h>
#include <stdint.h>
#include "state.h"

enum
{
  MAX_BIBTEX_RERUNS = 5
};

enum bibtex_outcome
{
  BIBTEX_NO_AUX,
  BIBTEX_UNCHANGED,
  BIBTEX_UPDATED
};

typedef struct
{
  bool detected;
  bool has_run;
  bool converged;
  bool unavailable;
  int rerun_count;
  uint64_t input_hash;
} bibtex_state_t;

typedef struct
{
  filesystem_t *fs;
  const char *doc_name;
  const char *inclusion_path;
  bool use_texlive;
  bool stream_mode;
} bibtex_env_t;

bool bibtex_is_dep_path(const char *path);
bool bibtex_is_pending(const bibtex_state_t *state, bool engine_finishing);
void bibtex_observe_aux(bibtex_state_t *state, const fileentry_t *entry);
void bibtex_on_rollback(bibtex_state_t *state);
bool bibtex_on_file_changed(bibtex_state_t *state, const char *path);
bool bibtex_refresh_dep(fz_context *ctx,
                        const bibtex_env_t *env,
                        fileentry_t *entry);
enum bibtex_outcome bibtex_run(fz_context *ctx,
                               bibtex_state_t *state,
                               const bibtex_env_t *env);

#endif // BIBTEX_H_
