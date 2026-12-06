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

#include "kitty.h"
#include "base64.h"
#include <stdbool.h>
#include <stdlib.h>
#include <zlib.h>

#define KITTY_IMAGE_ID 1
#define KITTY_PLACEMENT_ID 1
#define KITTY_CHUNK_SIZE 4096

struct kitty_state
{
  unsigned char *rgb;
  size_t rgb_cap;
  unsigned char *zbuf;
  size_t zbuf_cap;
  char *b64;
  size_t b64_cap;
};

static bool ensure_buf(void **ptr, size_t *cap, size_t need)
{
  if (*cap >= need)
    return true;
  void *p = realloc(*ptr, need);
  if (!p)
    return false;
  *ptr = p;
  *cap = need;
  return true;
}

kitty_state *kitty_new(void)
{
  return calloc(1, sizeof(kitty_state));
}

void kitty_free(kitty_state *st)
{
  if (!st)
    return;
  free(st->rgb);
  free(st->zbuf);
  free(st->b64);
  free(st);
}

void kitty_present(kitty_state *st, SDL_Renderer *sdl, FILE *out)
{
  if (!st || !sdl || !out)
    return;

  int w = 0, h = 0;
  if (SDL_GetRendererOutputSize(sdl, &w, &h) != 0 || w <= 0 || h <= 0)
    return;

  size_t pitch = (size_t)w * 3;
  size_t raw_len = pitch * (size_t)h;
  if (!ensure_buf((void **)&st->rgb, &st->rgb_cap, raw_len))
    return;

  if (SDL_RenderReadPixels(sdl, NULL, SDL_PIXELFORMAT_RGB24, st->rgb, (int)pitch) != 0)
  {
    fprintf(stderr, "[kitty] SDL_RenderReadPixels failed: %s\n", SDL_GetError());
    return;
  }

  uLongf zbound = compressBound((uLong)raw_len);
  if (!ensure_buf((void **)&st->zbuf, &st->zbuf_cap, (size_t)zbound))
    return;

  uLongf zlen = zbound;
  int zrc = compress2(st->zbuf, &zlen, st->rgb, (uLong)raw_len, Z_BEST_SPEED);
  if (zrc != Z_OK)
  {
    fprintf(stderr, "[kitty] compress2 failed: %d\n", zrc);
    return;
  }

  size_t b64_need = (((size_t)zlen + 2) / 3) * 4 + 1;
  if (!ensure_buf((void **)&st->b64, &st->b64_cap, b64_need))
    return;

  size_t b64_len = base64_encode(st->zbuf, (size_t)zlen, st->b64);

  // Save cursor, jump home, transmit + display in place, then restore cursor.
  fputs("\x1b""7\x1b[H", out);

  size_t offset = 0;
  bool first = true;
  while (offset < b64_len)
  {
    size_t chunk = b64_len - offset;
    if (chunk > KITTY_CHUNK_SIZE)
      chunk = KITTY_CHUNK_SIZE;
    int more = (offset + chunk < b64_len) ? 1 : 0;

    if (first)
    {
      fprintf(out, "\x1b_Ga=T,f=24,s=%d,v=%d,o=z,i=%d,p=%d,q=2,C=1,m=%d;",
              w, h, KITTY_IMAGE_ID, KITTY_PLACEMENT_ID, more);
      first = false;
    }
    else
    {
      fprintf(out, "\x1b_Gm=%d;", more);
    }

    fwrite(st->b64 + offset, 1, chunk, out);
    fputs("\x1b\\", out);
    offset += chunk;
  }

  fputs("\x1b""8", out);
  fflush(out);
}

void kitty_clear(FILE *out)
{
  if (!out)
    return;
  fprintf(out, "\x1b_Ga=d,d=I,i=%d,q=2;\x1b\\", KITTY_IMAGE_ID);
  fflush(out);
}
