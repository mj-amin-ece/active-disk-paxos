/*
 * A fixture of the comment check: a C source (the embedded BPF programs are C), with a long function without a doc
 * block and one with it.
 */
#include <stdint.h>

static uint32_t undocumented_long_function(uint32_t a, uint32_t b) {
  uint32_t c = a;
  c += b;
  c += 1;
  c += 2;
  c += 3;
  c += 4;
  c += 5;
  c += 6;
  c += 7;
  c += 8;
  return c;
}

/** Adds b and the first eight numbers to a. */
static uint32_t documented_long_function(uint32_t a, uint32_t b) {
  uint32_t c = a;
  c += b;
  c += 1;
  c += 2;
  c += 3;
  c += 4;
  c += 5;
  c += 6;
  c += 7;
  c += 8;
  return c;
}
