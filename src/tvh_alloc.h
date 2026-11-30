/*
 *  Tvheadend - memory allocation wrappers
 *  Copyright (C) 2026 Christian Hewitt
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef TVHEADEND_ALLOC_H
#define TVHEADEND_ALLOC_H

#include <stdlib.h>
#include <string.h>

/*
 * These abort with a message naming the caller when the allocation
 * fails, so the result never needs to be checked for NULL.
 */

void tvh_alloc_fail(const char *fn, size_t nmemb, size_t size,
                    const char *file, int line)
  __attribute__((noreturn, cold));

static inline void *
tvh_malloc0(size_t size, const char *file, int line)
{
  void *p = malloc(size);
  if (__builtin_expect(p == NULL && size, 0))
    tvh_alloc_fail("malloc", 1, size, file, line);
  return p;
}

static inline void *
tvh_calloc0(size_t nmemb, size_t size, const char *file, int line)
{
  void *p = calloc(nmemb, size);
  if (__builtin_expect(p == NULL && nmemb && size, 0))
    tvh_alloc_fail("calloc", nmemb, size, file, line);
  return p;
}

static inline void *
tvh_realloc0(void *ptr, size_t size, const char *file, int line)
{
  void *p = realloc(ptr, size);
  if (__builtin_expect(p == NULL && size, 0))
    tvh_alloc_fail("realloc", 1, size, file, line);
  return p;
}

static inline char *
tvh_strdup0(const char *s, const char *file, int line)
{
  char *p = strdup(s);
  if (__builtin_expect(p == NULL, 0))
    tvh_alloc_fail("strdup", 1, strlen(s) + 1, file, line);
  return p;
}

static inline char *
tvh_strndup0(const char *s, size_t n, const char *file, int line)
{
  char *p = strndup(s, n);
  if (__builtin_expect(p == NULL, 0))
    tvh_alloc_fail("strndup", 1, strnlen(s, n) + 1, file, line);
  return p;
}

#define tvh_malloc(size)        tvh_malloc0((size), __FILE__, __LINE__)
#define tvh_calloc(nmemb, size) tvh_calloc0((nmemb), (size), __FILE__, __LINE__)
#define tvh_realloc(ptr, size)  tvh_realloc0((ptr), (size), __FILE__, __LINE__)
#define tvh_strdup(s)           tvh_strdup0((s), __FILE__, __LINE__)
#define tvh_strndup(s, n)       tvh_strndup0((s), (n), __FILE__, __LINE__)

#endif /* TVHEADEND_ALLOC_H */
