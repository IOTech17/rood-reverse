/* --clean-movies: a 24-bit picture (the movies) cleaned up and enlarged. */
#pragma once
#include <stdint.h>

extern int pc_movie_on;

enum { PC_MOVIE_MAX = 4 }; /* times enlarged, at most */

/* The w x h RGB picture, k times larger each way: RGB, valid until the next
 * call. NULL: no memory. */
const uint8_t* pc_movie_clean(const uint8_t* rgb, int w, int h, int k);
