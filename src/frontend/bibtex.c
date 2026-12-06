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

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <mupdf/fitz.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "bibtex.h"

#define FNV1A_OFFSET_BASIS 14695981039346656037ULL
#define FNV1A_PRIME 1099511628211ULL

enum bibtex_exec_status
{
  BIBTEX_EXEC_OK,
  BIBTEX_EXEC_NOT_FOUND,
  BIBTEX_EXEC_FAILED
};

typedef struct
{
  fileentry_t *entry;
  fz_buffer *data;
  char alias[64];
} staged_ref_t;

typedef struct
{
  staged_ref_t *items;
  int count;
  int capacity;
} staged_list_t;

typedef struct
{
  char jobname[512];
  char bbl_path[600];
  staged_list_t aux_files;
  staged_list_t deps;
  bool has_citations;
  bool has_bibdata;
  bool has_bibstyle;
  bool has_aliases;
  uint64_t aux_hash;
} bibtex_plan_t;

static bool has_suffix(const char *str, const char *suffix)
{
  size_t str_len = strlen(str);
  size_t suffix_len = strlen(suffix);
  if (str_len < suffix_len)
    return false;
  return strcmp(str + str_len - suffix_len, suffix) == 0;
}

static bool format_with_ext(char *out,
                            size_t out_size,
                            const char *name,
                            const char *ext)
{
  int written;
  if (has_suffix(name, ext))
    written = snprintf(out, out_size, "%s", name);
  else
    written = snprintf(out, out_size, "%s%s", name, ext);
  return written > 0 && (size_t)written < out_size;
}

static bool next_line(const uint8_t *data,
                      size_t len,
                      size_t *offset,
                      const uint8_t **line,
                      size_t *line_len)
{
  if (*offset >= len)
    return false;

  size_t start = *offset;
  size_t end = start;
  while (end < len && data[end] != '\n')
    end++;

  *line = data + start;
  *line_len = end - start;
  *offset = (end < len) ? (end + 1) : end;
  return true;
}

static bool line_starts_with(const uint8_t *line, size_t len, const char *prefix)
{
  size_t prefix_len = strlen(prefix);
  if (len < prefix_len)
    return false;
  return memcmp(line, prefix, prefix_len) == 0;
}

static bool extract_brace_arg(const uint8_t *line,
                              size_t len,
                              const char *prefix,
                              const uint8_t **arg_out,
                              size_t *arg_len_out)
{
  size_t prefix_len = strlen(prefix);
  if (len <= prefix_len || memcmp(line, prefix, prefix_len) != 0)
    return false;

  size_t end = prefix_len;
  while (end < len && line[end] != '}')
    end++;
  if (end >= len)
    return false;

  *arg_out = line + prefix_len;
  *arg_len_out = end - prefix_len;
  return true;
}

static void trim_slice(const uint8_t **data, size_t *len)
{
  const uint8_t *cursor = *data;
  size_t remaining = *len;

  while (remaining > 0 && (*cursor == ' ' || *cursor == '\t'))
  {
    cursor++;
    remaining--;
  }
  while (remaining > 0 &&
         (cursor[remaining - 1] == ' ' ||
          cursor[remaining - 1] == '\t' ||
          cursor[remaining - 1] == '\r'))
  {
    remaining--;
  }

  *data = cursor;
  *len = remaining;
}

static bool copy_slice(const uint8_t *data,
                       size_t len,
                       char *out,
                       size_t out_size)
{
  if (len == 0 || len >= out_size)
    return false;
  memcpy(out, data, len);
  out[len] = '\0';
  return true;
}

static bool next_csv_item(const uint8_t *data,
                          size_t len,
                          size_t *offset,
                          const uint8_t **item,
                          size_t *item_len)
{
  if (*offset >= len)
    return false;

  size_t start = *offset;
  size_t end = start;
  while (end < len && data[end] != ',')
    end++;

  *item = data + start;
  *item_len = end - start;
  *offset = (end < len) ? (end + 1) : end;
  trim_slice(item, item_len);
  return true;
}

static uint64_t fnv1a_update(uint64_t hash, const uint8_t *data, size_t len)
{
  for (size_t i = 0; i < len; i++)
  {
    hash ^= data[i];
    hash *= FNV1A_PRIME;
  }
  return hash;
}

static bool is_safe_relpath(const char *path)
{
  if (!path || !path[0] || path[0] == '/')
    return false;

  const char *cursor = path;
  while (*cursor)
  {
    bool is_parent_ref =
      cursor[0] == '.' && cursor[1] == '.' &&
      (cursor[2] == '/' || cursor[2] == '\0');
    if (is_parent_ref)
      return false;

    while (*cursor && *cursor != '/')
      cursor++;
    while (*cursor == '/')
      cursor++;
  }
  return true;
}

static const char *strip_dot_slash(const char *path)
{
  while (path[0] == '.' && path[1] == '/')
  {
    path += 2;
    while (*path == '/')
      path++;
  }
  return path;
}

static bool join_path(char out[PATH_MAX],
                      const char *dir,
                      size_t dir_len,
                      const char *rel)
{
  int written;
  if (dir_len > 0 && dir[dir_len - 1] == '/')
    written = snprintf(out, PATH_MAX, "%.*s%s", (int)dir_len, dir, rel);
  else
    written = snprintf(out, PATH_MAX, "%.*s/%s", (int)dir_len, dir, rel);
  return written > 0 && written < PATH_MAX;
}

static const char *search_tree(const char *dir,
                               const char *rel,
                               int depth,
                               char buffer[PATH_MAX],
                               struct stat *st)
{
  if (join_path(buffer, dir, strlen(dir), rel) && stat(buffer, st) == 0)
    return buffer;
  if (depth <= 0)
    return NULL;

  DIR *dp = opendir(dir);
  if (!dp)
    return NULL;

  struct dirent *ent;
  char child[PATH_MAX];
  while ((ent = readdir(dp)) != NULL)
  {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
      continue;
    if (!join_path(child, dir, strlen(dir), ent->d_name))
      continue;

    struct stat child_st;
    if (lstat(child, &child_st) == 0 && S_ISDIR(child_st.st_mode))
    {
      const char *found = search_tree(child, rel, depth - 1, buffer, st);
      if (found)
      {
        closedir(dp);
        return found;
      }
    }
  }

  closedir(dp);
  return NULL;
}

static const char *lookup_env_path(const char *env_var,
                                   const char *rel,
                                   char buffer[PATH_MAX],
                                   struct stat *st)
{
  const char *env_val = getenv(env_var);
  if (!env_val || !env_val[0])
    return NULL;

  const char *cursor = env_val;
  for (;;)
  {
    const char *colon = strchr(cursor, ':');
    size_t seg_len = colon ? (size_t)(colon - cursor) : strlen(cursor);

    size_t bangs = 0;
    while (bangs < seg_len && cursor[bangs] == '!')
      bangs++;
    const char *dir = cursor + bangs;
    size_t dir_len = seg_len - bangs;

    bool recursive = dir_len >= 2 &&
                     dir[dir_len - 1] == '/' &&
                     dir[dir_len - 2] == '/';
    while (dir_len > 1 && dir[dir_len - 1] == '/')
      dir_len--;

    if (dir_len > 0)
    {
      if (recursive && dir_len < PATH_MAX)
      {
        char base[PATH_MAX];
        memcpy(base, dir, dir_len);
        base[dir_len] = '\0';
        const char *found = search_tree(base, rel, 16, buffer, st);
        if (found)
          return found;
      }
      else if (join_path(buffer, dir, dir_len, rel) && stat(buffer, st) == 0)
      {
        return buffer;
      }
    }

    if (!colon)
      break;
    cursor = colon + 1;
  }
  return NULL;
}

static const char *lookup_disk_path(const char *inclusion_path,
                                    const char *path,
                                    char buffer[PATH_MAX],
                                    struct stat *st)
{
  if (stat(path, st) == 0)
    return path;

  if (path[0] == '/')
    return NULL;

  const char *rel = strip_dot_slash(path);
  if (inclusion_path && inclusion_path[0])
  {
    const char *dir = inclusion_path;
    while (*dir)
    {
      size_t dir_len = strlen(dir);
      if (join_path(buffer, dir, dir_len, rel) && stat(buffer, st) == 0)
        return buffer;
      dir += dir_len + 1;
    }
  }

  if (has_suffix(rel, ".bib"))
    return lookup_env_path("BIBINPUTS", rel, buffer, st);
  if (has_suffix(rel, ".bst"))
    return lookup_env_path("BSTINPUTS", rel, buffer, st);
  return NULL;
}

static void derive_jobname(const char *doc_name, char *out, size_t out_size)
{
  const char *base = doc_name;
  for (const char *cursor = doc_name; *cursor; cursor++)
  {
    if (*cursor == '/')
      base = cursor + 1;
  }

  size_t len = strlen(base);
  if (len > 4 && strcmp(base + len - 4, ".tex") == 0)
    len -= 4;
  if (len >= out_size)
    len = out_size - 1;
  memcpy(out, base, len);
  out[len] = '\0';
}

static bool staged_list_contains(const staged_list_t *list,
                                 const fileentry_t *entry)
{
  for (int i = 0; i < list->count; i++)
  {
    if (list->items[i].entry == entry)
      return true;
  }
  return false;
}

static bool staged_list_add(fz_context *ctx,
                            staged_list_t *list,
                            fileentry_t *entry,
                            fz_buffer *data)
{
  if (staged_list_contains(list, entry))
    return true;

  if (list->count == list->capacity)
  {
    int next_cap = list->capacity > 0 ? list->capacity * 2 : 16;
    staged_ref_t *grown = realloc(list->items, (size_t)next_cap * sizeof(*grown));
    if (!grown)
      return false;
    list->items = grown;
    list->capacity = next_cap;
  }

  staged_ref_t *slot = &list->items[list->count];
  slot->entry = entry;
  slot->data = data ? fz_keep_buffer(ctx, data) : NULL;
  slot->alias[0] = '\0';

  list->count++;
  return true;
}

static const char *staged_list_alias(const staged_list_t *list, const char *path)
{
  const char *normalized = strip_dot_slash(path);
  for (int i = 0; i < list->count; i++)
  {
    if (list->items[i].alias[0] &&
        strcmp(strip_dot_slash(list->items[i].entry->path), normalized) == 0)
    {
      return list->items[i].alias;
    }
  }
  return NULL;
}

static void free_plan(fz_context *ctx, bibtex_plan_t *plan)
{
  for (int i = 0; i < plan->aux_files.count; i++)
  {
    if (plan->aux_files.items[i].data)
      fz_drop_buffer(ctx, plan->aux_files.items[i].data);
  }
  for (int i = 0; i < plan->deps.count; i++)
  {
    if (plan->deps.items[i].data)
      fz_drop_buffer(ctx, plan->deps.items[i].data);
  }
  free(plan->aux_files.items);
  free(plan->deps.items);
  plan->aux_files.items = NULL;
  plan->deps.items = NULL;
}

static fz_buffer *resolve_aux_data(fz_context *ctx,
                                   const bibtex_env_t *env,
                                   fileentry_t *entry)
{
  if (entry->saved.level == FILE_WRITE && entry->saved.data)
    return entry->saved.data;
  if (entry->edit_data)
    return entry->edit_data;
  if (entry->saved.level == FILE_READ && entry->saved.data)
    return entry->saved.data;
  bibtex_refresh_dep(ctx, env, entry);
  return entry->fs_data;
}

static fileentry_t *lookup_sub_aux(fz_context *ctx,
                                   const bibtex_env_t *env,
                                   const char *path)
{
  fileentry_t *entry = filesystem_lookup(env->fs, path);
  if (entry)
    return entry;
  if (env->stream_mode)
    return NULL;

  struct stat st;
  char path_buf[PATH_MAX];
  if (!lookup_disk_path(env->inclusion_path, path, path_buf, &st))
    return NULL;
  return filesystem_lookup_or_create(ctx, env->fs, path);
}

static bool append_dep_name(fz_context *ctx,
                            filesystem_t *fs,
                            bibtex_plan_t *plan,
                            const char *raw_name,
                            const char *ext)
{
  char full_path[PATH_MAX];
  if (!format_with_ext(full_path, sizeof(full_path), raw_name, ext))
    return true;

  fileentry_t *entry = filesystem_lookup_or_create(ctx, fs, full_path);
  return staged_list_add(ctx, &plan->deps, entry, NULL);
}

static bool scan_aux_file(fz_context *ctx,
                          const bibtex_env_t *env,
                          bibtex_plan_t *plan,
                          const fileentry_t *aux,
                          const fz_buffer *aux_data)
{
  const uint8_t *data = aux_data->data;
  size_t len = aux_data->len;
  uint64_t aux_hash = fnv1a_update(FNV1A_OFFSET_BASIS,
                                   (const uint8_t *)aux->path,
                                   strlen(aux->path));

  size_t offset = 0;
  const uint8_t *line;
  size_t line_len;
  while (next_line(data, len, &offset, &line, &line_len))
  {
    const uint8_t *arg;
    size_t arg_len;
    bool is_bib_line = false;

    if (extract_brace_arg(line, line_len, "\\@input{", &arg, &arg_len))
    {
      is_bib_line = true;
      trim_slice(&arg, &arg_len);
      char sub_path[PATH_MAX];
      if (copy_slice(arg, arg_len, sub_path, sizeof(sub_path)))
      {
        fileentry_t *sub = lookup_sub_aux(ctx, env, sub_path);
        if (sub && !staged_list_contains(&plan->aux_files, sub))
        {
          fz_buffer *sub_data = resolve_aux_data(ctx, env, sub);
          if (sub_data && !staged_list_add(ctx, &plan->aux_files, sub, sub_data))
            return false;
        }
      }
    }
    else if (line_starts_with(line, line_len, "\\citation{"))
    {
      plan->has_citations = true;
      is_bib_line = true;
    }
    else if (extract_brace_arg(line, line_len, "\\bibstyle{", &arg, &arg_len))
    {
      plan->has_bibstyle = true;
      is_bib_line = true;
      trim_slice(&arg, &arg_len);
      char style[PATH_MAX];
      if (copy_slice(arg, arg_len, style, sizeof(style)) &&
          !append_dep_name(ctx, env->fs, plan, style, ".bst"))
      {
        return false;
      }
    }
    else if (extract_brace_arg(line, line_len, "\\bibdata{", &arg, &arg_len))
    {
      plan->has_bibdata = true;
      is_bib_line = true;
      size_t item_offset = 0;
      const uint8_t *item;
      size_t item_len;
      while (next_csv_item(arg, arg_len, &item_offset, &item, &item_len))
      {
        char db[PATH_MAX];
        if (copy_slice(item, item_len, db, sizeof(db)) &&
            !append_dep_name(ctx, env->fs, plan, db, ".bib"))
        {
          return false;
        }
      }
    }

    if (is_bib_line)
      aux_hash = fnv1a_update(aux_hash, line, line_len);
  }

  plan->aux_hash ^= aux_hash;
  return true;
}

static bool collect_plan(fz_context *ctx,
                         const bibtex_env_t *env,
                         bibtex_plan_t *plan)
{
  memset(plan, 0, sizeof(*plan));
  plan->aux_hash = FNV1A_OFFSET_BASIS;

  derive_jobname(env->doc_name, plan->jobname, sizeof(plan->jobname));

  char root_aux_path[600];
  snprintf(root_aux_path, sizeof(root_aux_path), "%s.aux", plan->jobname);
  snprintf(plan->bbl_path, sizeof(plan->bbl_path), "%s.bbl", plan->jobname);

  fileentry_t *root = filesystem_lookup(env->fs, root_aux_path);
  if (!root || root->saved.level != FILE_WRITE || !root->saved.data)
    return false;

  if (!staged_list_add(ctx, &plan->aux_files, root, root->saved.data))
    return false;

  for (int i = 0; i < plan->aux_files.count; i++)
  {
    const fileentry_t *entry = plan->aux_files.items[i].entry;
    const fz_buffer *data = plan->aux_files.items[i].data;
    if (!scan_aux_file(ctx, env, plan, entry, data))
    {
      free_plan(ctx, plan);
      return false;
    }
  }
  return true;
}

static enum bibtex_outcome clear_stale_bbl(fz_context *ctx,
                                           bibtex_state_t *state,
                                           filesystem_t *fs,
                                           const char *bbl_path)
{
  fileentry_t *bbl = filesystem_lookup(fs, bbl_path);
  if (bbl && bbl->edit_data && bbl->edit_data_from_bibtex)
  {
    fz_drop_buffer(ctx, bbl->edit_data);
    bbl->edit_data = NULL;
    bbl->edit_data_from_bibtex = false;
    state->has_run = false;
    state->input_hash = 0;
    fprintf(stderr, "[bibtex] cleared stale %s\n", bbl->path);
    return BIBTEX_UPDATED;
  }

  if (state->detected)
    state->converged = true;
  return BIBTEX_UNCHANGED;
}

static uint64_t hash_plan(fz_context *ctx,
                          const bibtex_env_t *env,
                          bibtex_plan_t *plan)
{
  uint64_t hash = plan->aux_hash;

  for (int i = 0; i < plan->deps.count; i++)
  {
    staged_ref_t *ref = &plan->deps.items[i];
    fileentry_t *dep = ref->entry;
    bibtex_refresh_dep(ctx, env, dep);

    fz_buffer *data = dep->edit_data ? dep->edit_data : dep->fs_data;
    if (ref->data)
      fz_drop_buffer(ctx, ref->data);
    ref->data = data ? fz_keep_buffer(ctx, data) : NULL;

    uint8_t is_present = data ? 1 : 0;
    uint64_t dep_hash = fnv1a_update(FNV1A_OFFSET_BASIS,
                                     (const uint8_t *)dep->path,
                                     strlen(dep->path));
    dep_hash = fnv1a_update(dep_hash, &is_present, 1);
    if (data)
      dep_hash = fnv1a_update(dep_hash, data->data, data->len);

    hash ^= dep_hash;
  }

  return hash;
}

static bool write_staged_file(const char *dir,
                              const char *rel_path,
                              const uint8_t *data,
                              size_t len)
{
  if (!is_safe_relpath(rel_path))
    return false;

  char full_path[PATH_MAX];
  int written = snprintf(full_path, sizeof(full_path), "%s/%s", dir, rel_path);
  if (written <= 0 || (size_t)written >= sizeof(full_path))
    return false;

  for (char *slash = full_path + strlen(dir) + 1; *slash; slash++)
  {
    if (*slash == '/')
    {
      *slash = '\0';
      if (mkdir(full_path, 0700) != 0 && errno != EEXIST)
        return false;
      *slash = '/';
    }
  }

  FILE *file = fopen(full_path, "wb");
  if (!file)
    return false;

  bool wrote_all = (len == 0 || fwrite(data, 1, len, file) == len);
  bool closed_ok = (fclose(file) == 0);
  return wrote_all && closed_ok;
}

static void remove_tree(const char *path)
{
  DIR *dir = opendir(path);
  if (!dir)
  {
    unlink(path);
    return;
  }

  struct dirent *entry;
  char child[PATH_MAX];
  while ((entry = readdir(dir)) != NULL)
  {
    bool is_dot = strcmp(entry->d_name, ".") == 0 ||
                  strcmp(entry->d_name, "..") == 0;
    if (is_dot)
      continue;

    int written = snprintf(child, sizeof(child), "%s/%s", path, entry->d_name);
    if (written <= 0 || (size_t)written >= sizeof(child))
      continue;

    struct stat st;
    if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode))
      remove_tree(child);
    else
      unlink(child);
  }

  closedir(dir);
  rmdir(path);
}

static void append_alias_stem(fz_context *ctx,
                              fz_buffer *out,
                              const char *alias,
                              const char *ext)
{
  size_t len = strlen(alias);
  size_t ext_len = strlen(ext);
  if (len > ext_len && strcmp(alias + len - ext_len, ext) == 0)
    len -= ext_len;
  fz_append_data(ctx, out, alias, len);
}

static void append_rewritten_bibdata(fz_context *ctx,
                                     fz_buffer *out,
                                     const uint8_t *arg,
                                     size_t arg_len,
                                     const staged_list_t *deps)
{
  fz_append_string(ctx, out, "\\bibdata{");
  bool first = true;
  size_t item_offset = 0;
  const uint8_t *item;
  size_t item_len;

  while (next_csv_item(arg, arg_len, &item_offset, &item, &item_len))
  {
    if (item_len == 0)
      continue;

    if (!first)
      fz_append_byte(ctx, out, ',');
    first = false;

    char db[PATH_MAX];
    char full[PATH_MAX];
    const char *alias = NULL;
    if (copy_slice(item, item_len, db, sizeof(db)) &&
        format_with_ext(full, sizeof(full), db, ".bib"))
    {
      alias = staged_list_alias(deps, full);
    }

    if (alias)
      append_alias_stem(ctx, out, alias, ".bib");
    else
      fz_append_data(ctx, out, item, item_len);
  }
  fz_append_byte(ctx, out, '}');
}

static bool append_rewritten_line(fz_context *ctx,
                                  fz_buffer *out,
                                  const uint8_t *line,
                                  size_t line_len,
                                  const bibtex_plan_t *plan)
{
  const uint8_t *arg;
  size_t arg_len;

  if (extract_brace_arg(line, line_len, "\\@input{", &arg, &arg_len))
  {
    trim_slice(&arg, &arg_len);
    char sub_path[PATH_MAX];
    if (copy_slice(arg, arg_len, sub_path, sizeof(sub_path)))
    {
      const char *alias = staged_list_alias(&plan->aux_files, sub_path);
      if (alias)
      {
        fz_append_printf(ctx, out, "\\@input{%s}", alias);
        return true;
      }
    }
  }
  else if (extract_brace_arg(line, line_len, "\\bibstyle{", &arg, &arg_len))
  {
    trim_slice(&arg, &arg_len);
    char style[PATH_MAX];
    char full[PATH_MAX];
    const char *alias = NULL;
    if (copy_slice(arg, arg_len, style, sizeof(style)) &&
        format_with_ext(full, sizeof(full), style, ".bst"))
    {
      alias = staged_list_alias(&plan->deps, full);
    }
    if (alias)
    {
      fz_append_string(ctx, out, "\\bibstyle{");
      append_alias_stem(ctx, out, alias, ".bst");
      fz_append_byte(ctx, out, '}');
      return true;
    }
  }
  else if (extract_brace_arg(line, line_len, "\\bibdata{", &arg, &arg_len))
  {
    append_rewritten_bibdata(ctx, out, arg, arg_len, &plan->deps);
    return true;
  }

  return false;
}

static fz_buffer *rewrite_aux_aliases(fz_context *ctx,
                                      const fz_buffer *src,
                                      const bibtex_plan_t *plan)
{
  fz_buffer *out = fz_new_buffer(ctx, src->len + 64);
  const uint8_t *data = src->data;
  size_t len = src->len;
  size_t offset = 0;
  const uint8_t *line;
  size_t line_len;

  while (next_line(data, len, &offset, &line, &line_len))
  {
    bool had_newline = (line + line_len) < (data + len) &&
                       line[line_len] == '\n';
    if (!append_rewritten_line(ctx, out, line, line_len, plan))
      fz_append_data(ctx, out, line, line_len);
    if (had_newline)
      fz_append_byte(ctx, out, '\n');
  }
  return out;
}

static bool plan_needs_aliases(const bibtex_plan_t *plan)
{
  for (int i = 0; i < plan->aux_files.count; i++)
  {
    if (!is_safe_relpath(plan->aux_files.items[i].entry->path))
      return true;
  }
  for (int i = 0; i < plan->deps.count; i++)
  {
    if (!is_safe_relpath(plan->deps.items[i].entry->path))
      return true;
  }
  return false;
}

static bool reserve_alias_dir(bibtex_plan_t *plan, const char *tmpdir)
{
  char dir_path[PATH_MAX];
  int written = snprintf(dir_path, sizeof(dir_path), "%s/_txp_XXXXXX", tmpdir);
  if (written <= 0 || (size_t)written >= sizeof(dir_path))
    return false;
  if (!mkdtemp(dir_path))
    return false;

  const char *alias_dir = dir_path + strlen(tmpdir) + 1;
  for (int i = 0; i < plan->aux_files.count; i++)
  {
    staged_ref_t *ref = &plan->aux_files.items[i];
    if (!is_safe_relpath(ref->entry->path))
      snprintf(ref->alias, sizeof(ref->alias), "%s/a%d.aux", alias_dir, i);
  }
  for (int i = 0; i < plan->deps.count; i++)
  {
    staged_ref_t *ref = &plan->deps.items[i];
    if (!is_safe_relpath(ref->entry->path))
    {
      const char *ext = has_suffix(ref->entry->path, ".bst") ? ".bst" : ".bib";
      snprintf(ref->alias, sizeof(ref->alias), "%s/d%d%s", alias_dir, i, ext);
    }
  }
  plan->has_aliases = true;
  return true;
}

static bool stage_plan(fz_context *ctx,
                       bibtex_plan_t *plan,
                       bool use_texlive,
                       char tmpdir[PATH_MAX])
{
  const char *tmpbase = getenv("TMPDIR");
  if (!tmpbase || !tmpbase[0])
    tmpbase = "/tmp";

  int written = snprintf(tmpdir, PATH_MAX, "%s/texpresso-bib-XXXXXX", tmpbase);
  if (written <= 0 || written >= PATH_MAX)
    return false;
  if (!mkdtemp(tmpdir))
    return false;

  // Stage ordinary paths first so the OS resolves any case or directory
  // conflicts when mkdtemp reserves a private alias directory below.
  for (int i = 0; i < plan->deps.count; i++)
  {
    const staged_ref_t *ref = &plan->deps.items[i];
    if (!ref->data || !is_safe_relpath(ref->entry->path))
      continue;
    const char *rel = strip_dot_slash(ref->entry->path);
    if (!write_staged_file(tmpdir, rel, ref->data->data, ref->data->len))
    {
      remove_tree(tmpdir);
      return false;
    }
  }

  for (int i = 0; i < plan->aux_files.count; i++)
  {
    const staged_ref_t *ref = &plan->aux_files.items[i];
    if (!is_safe_relpath(ref->entry->path))
      continue;
    const char *rel = strip_dot_slash(ref->entry->path);
    if (!write_staged_file(tmpdir, rel, (const uint8_t *)"", 0))
    {
      remove_tree(tmpdir);
      return false;
    }
  }

  if (!use_texlive)
  {
    // Tectonic requires a primary .tex path even when --pass bibtex_first -r 0
    // executes only the BibTeX pass.
    char tex_stub[600];
    snprintf(tex_stub, sizeof(tex_stub), "%s.tex", plan->jobname);
    if (!write_staged_file(tmpdir, tex_stub, (const uint8_t *)"", 0))
    {
      remove_tree(tmpdir);
      return false;
    }
  }

  if (plan_needs_aliases(plan))
  {
    if (!reserve_alias_dir(plan, tmpdir))
    {
      remove_tree(tmpdir);
      return false;
    }
    for (int i = 0; i < plan->deps.count; i++)
    {
      const staged_ref_t *ref = &plan->deps.items[i];
      if (!ref->data || !ref->alias[0])
        continue;
      if (!write_staged_file(tmpdir, ref->alias, ref->data->data, ref->data->len))
      {
        remove_tree(tmpdir);
        return false;
      }
    }
  }

  for (int i = 0; i < plan->aux_files.count; i++)
  {
    const staged_ref_t *ref = &plan->aux_files.items[i];
    const char *rel = ref->alias[0] ? ref->alias : strip_dot_slash(ref->entry->path);
    bool ok;

    if (plan->has_aliases)
    {
      fz_buffer *rewritten = rewrite_aux_aliases(ctx, ref->data, plan);
      ok = write_staged_file(tmpdir, rel, rewritten->data, rewritten->len);
      fz_drop_buffer(ctx, rewritten);
    }
    else
    {
      ok = write_staged_file(tmpdir, rel, ref->data->data, ref->data->len);
    }
    if (!ok)
    {
      remove_tree(tmpdir);
      return false;
    }
  }

  return true;
}

static void append_kpathsea_segment(char *dst,
                                    size_t cap,
                                    size_t *pos,
                                    const char *cwd,
                                    const char *seg,
                                    size_t seg_len)
{
  size_t bangs = 0;
  while (bangs < seg_len && seg[bangs] == '!')
    bangs++;

  const char *path = seg + bangs;
  size_t path_len = seg_len - bangs;

  if (bangs > 0 && *pos < cap)
  {
    int written = snprintf(dst + *pos, cap - *pos, "%.*s", (int)bangs, seg);
    if (written > 0)
      *pos += (size_t)written < cap - *pos ? (size_t)written : cap - *pos - 1;
  }

  if (path_len > 0 && *pos < cap)
  {
    bool is_relative = cwd[0] &&
                       path[0] != '/' &&
                       path[0] != '~' &&
                       path[0] != '$';
    int written;
    if (is_relative)
      written = snprintf(dst + *pos, cap - *pos, "%s/%.*s",
                         cwd, (int)path_len, path);
    else
      written = snprintf(dst + *pos, cap - *pos, "%.*s",
                         (int)path_len, path);
    if (written > 0)
      *pos += (size_t)written < cap - *pos ? (size_t)written : cap - *pos - 1;
  }

  if (*pos + 1 < cap)
  {
    dst[(*pos)++] = ':';
    dst[*pos] = '\0';
  }
}

static void set_kpathsea_env(const char *var,
                             const char *tmpdir,
                             const char *cwd,
                             const char *inclusion_path,
                             bool stream_mode)
{
  if (stream_mode)
  {
    // In -stream mode, restrict user files to staged VFS inputs while keeping
    // the trailing ':' so distribution styles (e.g. plain.bst) remain usable.
    char value[PATH_MAX + 4];
    size_t pos = 0;
    value[0] = '\0';
    append_kpathsea_segment(value, sizeof(value), &pos, cwd, tmpdir, strlen(tmpdir));
    setenv(var, value, 1);
    return;
  }

  const char *existing = getenv(var);
  size_t cwd_len = strlen(cwd);
  size_t capacity = strlen(tmpdir) + cwd_len + 16;

  for (const char *inc = inclusion_path; inc && *inc; inc += strlen(inc) + 1)
    capacity += cwd_len + 1 + strlen(inc) + 1;

  if (existing)
  {
    size_t seg_count = 1;
    for (const char *cursor = existing; *cursor; cursor++)
    {
      if (*cursor == ':')
        seg_count++;
    }
    capacity += strlen(existing) + seg_count * (cwd_len + 2) + 2;
  }

  char *value = malloc(capacity);
  if (!value)
    return;

  size_t pos = 0;
  value[0] = '\0';
  append_kpathsea_segment(value, capacity, &pos, cwd, tmpdir, strlen(tmpdir));
  if (cwd_len > 0)
    append_kpathsea_segment(value, capacity, &pos, cwd, cwd, cwd_len);

  for (const char *inc = inclusion_path; inc && *inc; inc += strlen(inc) + 1)
    append_kpathsea_segment(value, capacity, &pos, cwd, inc, strlen(inc));

  // Resolve relative caller search paths against cwd before chdir(tmpdir)
  // while keeping a trailing ':' so Kpathsea system defaults still apply.
  if (existing && existing[0])
  {
    const char *cursor = existing;
    for (;;)
    {
      const char *colon = strchr(cursor, ':');
      size_t seg_len = colon ? (size_t)(colon - cursor) : strlen(cursor);
      if (!colon && seg_len == 0)
        break;
      append_kpathsea_segment(value, capacity, &pos, cwd, cursor, seg_len);
      if (!colon)
        break;
      cursor = colon + 1;
    }
  }

  setenv(var, value, 1);
  free(value);
}

static enum bibtex_exec_status execute_bibtex(const bibtex_env_t *env,
                                              const bibtex_plan_t *plan,
                                              const char *tmpdir)
{
  char cwd[PATH_MAX];
  if (!getcwd(cwd, sizeof(cwd)))
    cwd[0] = '\0';

  char tex_stub[600];
  snprintf(tex_stub, sizeof(tex_stub), "%s.tex", plan->jobname);

  pid_t pid = fork();
  if (pid == -1)
    return BIBTEX_EXEC_FAILED;

  if (pid == 0)
  {
    if (chdir(tmpdir) != 0)
      _exit(127);
    dup2(STDERR_FILENO, STDOUT_FILENO);

    if (env->use_texlive)
    {
      set_kpathsea_env("BIBINPUTS", tmpdir, cwd, env->inclusion_path, env->stream_mode);
      set_kpathsea_env("BSTINPUTS", tmpdir, cwd, env->inclusion_path, env->stream_mode);
      char *args[] = { "bibtex", (char *)plan->jobname, NULL };
      execvp(args[0], args);
    }
    else
    {
      char *args[] = {
        "tectonic", "-X", "compile",
        "--keep-intermediates",
        "--outfmt", "xdv",
        "--pass", "bibtex_first",
        "-r", "0",
        tex_stub,
        NULL
      };
      execvp(args[0], args);
    }
    _exit(127);
  }

  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
  {
  }

  if (!WIFEXITED(status))
    return BIBTEX_EXEC_FAILED;

  int exit_code = WEXITSTATUS(status);
  if (exit_code == 127)
    return BIBTEX_EXEC_NOT_FOUND;

  // BibTeX exits 1 on warnings and 2 on non-fatal errors while still writing .bbl.
  bool succeeded = env->use_texlive ? (exit_code <= 2) : (exit_code == 0);
  return succeeded ? BIBTEX_EXEC_OK : BIBTEX_EXEC_FAILED;
}

static enum bibtex_outcome apply_result(fz_context *ctx,
                                        bibtex_state_t *state,
                                        filesystem_t *fs,
                                        const bibtex_plan_t *plan,
                                        const char *tmpdir,
                                        enum bibtex_exec_status exec_status,
                                        uint64_t input_hash,
                                        bool use_texlive)
{
  if (exec_status == BIBTEX_EXEC_NOT_FOUND)
  {
    fprintf(stderr, "[bibtex] %s not found; disabling automatic BibTeX\n",
            use_texlive ? "bibtex" : "tectonic");
    state->unavailable = true;
    return BIBTEX_UNCHANGED;
  }

  if (exec_status != BIBTEX_EXEC_OK)
    return BIBTEX_UNCHANGED;

  char bbl_disk[PATH_MAX];
  snprintf(bbl_disk, sizeof(bbl_disk), "%s/%s", tmpdir, plan->bbl_path);

  fz_buffer *generated = NULL;
  fz_var(generated);
  struct stat st;
  if (stat(bbl_disk, &st) == 0)
  {
    fz_try(ctx)
    {
      generated = fz_read_file(ctx, bbl_disk);
    }
    fz_catch(ctx)
    {
      generated = NULL;
    }
  }

  fileentry_t *bbl = filesystem_lookup_or_create(ctx, fs, plan->bbl_path);
  bool editor_owned = bbl->edit_data &&
                      !bbl->edit_data_from_bibtex &&
                      !bbl->edit_data_from_convergence;
  enum bibtex_outcome outcome = BIBTEX_UNCHANGED;

  if (editor_owned)
  {
    if (generated)
      fz_drop_buffer(ctx, generated);
  }
  else if (generated)
  {
    fz_buffer *prev = bbl->edit_data ? bbl->edit_data : bbl->fs_data;
    bool changed = !prev ||
                   prev->len != generated->len ||
                   memcmp(prev->data, generated->data, prev->len) != 0;
    if (bbl->edit_data)
      fz_drop_buffer(ctx, bbl->edit_data);

    // Stored under edit_data_from_bibtex so clear_convergence_stash preserves
    // the generated bibliography across prose edits.
    bbl->edit_data = generated;
    bbl->edit_data_from_bibtex = true;
    bbl->edit_data_from_convergence = false;
    fprintf(stderr, "[bibtex] generated %s (%d bytes, changed=%d)\n",
            bbl->path, (int)generated->len, changed ? 1 : 0);
    if (changed)
      outcome = BIBTEX_UPDATED;
  }
  else if (bbl->edit_data && bbl->edit_data_from_bibtex)
  {
    fz_drop_buffer(ctx, bbl->edit_data);
    bbl->edit_data = NULL;
    bbl->edit_data_from_bibtex = false;
    outcome = BIBTEX_UPDATED;
  }

  state->input_hash = input_hash;
  state->has_run = true;
  return outcome;
}

bool bibtex_is_dep_path(const char *path)
{
  return has_suffix(path, ".bib") || has_suffix(path, ".bst");
}

bool bibtex_is_pending(const bibtex_state_t *state, bool engine_finishing)
{
  return !engine_finishing &&
         !state->unavailable &&
         state->detected &&
         !state->converged;
}

void bibtex_observe_aux(bibtex_state_t *state, const fileentry_t *entry)
{
  if (state->detected || !has_suffix(entry->path, ".aux"))
    return;

  const uint8_t *data = entry->saved.data->data;
  size_t len = entry->saved.data->len;
  size_t offset = 0;
  const uint8_t *line;
  size_t line_len;
  while (next_line(data, len, &offset, &line, &line_len))
  {
    bool is_bib_cmd = line_starts_with(line, line_len, "\\citation{") ||
                      line_starts_with(line, line_len, "\\bibdata{") ||
                      line_starts_with(line, line_len, "\\bibstyle{");
    if (is_bib_cmd)
    {
      state->detected = true;
      return;
    }
  }
}

void bibtex_on_rollback(bibtex_state_t *state)
{
  state->rerun_count = 0;
  if (state->detected)
    state->converged = false;
}

bool bibtex_on_file_changed(bibtex_state_t *state, const char *path)
{
  bool is_dep = bibtex_is_dep_path(path);
  bool is_bbl = !is_dep && has_suffix(path, ".bbl");
  if (!is_dep && !is_bbl)
    return false;

  if (is_bbl)
    state->has_run = false;
  state->rerun_count = 0;

  if (!state->detected)
    return false;

  state->converged = false;
  return true;
}

bool bibtex_refresh_dep(fz_context *ctx,
                        const bibtex_env_t *env,
                        fileentry_t *entry)
{
  if (env->stream_mode || entry->edit_data)
    return false;

  struct stat st;
  char path_buf[PATH_MAX];
  const char *fs_path = lookup_disk_path(env->inclusion_path, entry->path, path_buf, &st);
  if (!fs_path)
  {
    if (!entry->fs_data)
      return false;
    fz_drop_buffer(ctx, entry->fs_data);
    entry->fs_data = NULL;
    memset(&entry->fs_stat, 0, sizeof(entry->fs_stat));
    return true;
  }

  bool stat_unchanged = entry->fs_data &&
                        entry->fs_stat.st_ino != 0 &&
                        stat_same(&st, &entry->fs_stat);
  if (stat_unchanged)
    return false;

  fz_buffer *fresh = NULL;
  fz_var(fresh);
  fz_try(ctx)
  {
    fresh = fz_read_file(ctx, fs_path);
  }
  fz_catch(ctx)
  {
    return false;
  }

  entry->fs_stat = st;
  bool changed = !entry->fs_data ||
                 entry->fs_data->len != fresh->len ||
                 memcmp(entry->fs_data->data, fresh->data, fresh->len) != 0;
  if (entry->fs_data)
    fz_drop_buffer(ctx, entry->fs_data);
  entry->fs_data = fresh;
  return changed;
}

enum bibtex_outcome bibtex_run(fz_context *ctx,
                               bibtex_state_t *state,
                               const bibtex_env_t *env)
{
  if (state->unavailable || state->rerun_count >= MAX_BIBTEX_RERUNS)
    return BIBTEX_UNCHANGED;

  bibtex_plan_t plan;
  if (!collect_plan(ctx, env, &plan))
    return BIBTEX_NO_AUX;

  if (!plan.has_citations || !plan.has_bibdata || !plan.has_bibstyle)
  {
    enum bibtex_outcome outcome =
      clear_stale_bbl(ctx, state, env->fs, plan.bbl_path);
    free_plan(ctx, &plan);
    return outcome;
  }

  uint64_t input_hash = hash_plan(ctx, env, &plan);
  if (state->has_run && input_hash == state->input_hash)
  {
    free_plan(ctx, &plan);
    return BIBTEX_UNCHANGED;
  }

  char tmpdir[PATH_MAX];
  if (!stage_plan(ctx, &plan, env->use_texlive, tmpdir))
  {
    free_plan(ctx, &plan);
    return BIBTEX_UNCHANGED;
  }

  enum bibtex_exec_status exec_status = execute_bibtex(env, &plan, tmpdir);
  enum bibtex_outcome outcome =
    apply_result(ctx, state, env->fs, &plan, tmpdir, exec_status,
                 input_hash, env->use_texlive);

  remove_tree(tmpdir);
  free_plan(ctx, &plan);
  return outcome;
}
