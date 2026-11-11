/*
 * A twelve-line function without a doc block, and a documented one.
 * The tests use it.
 */

int run(int n) {
  int total = 0;
  for (int i = 0; i < n; ++i) {
    if (i % 2 == 0) {
      total += i;
    } else {
      total -= 1;
    }
  }
  total *= 2;
  total += n;
  return total;
}

/** Documented: the same body, with its block. */
int run_documented(int n) {
  int total = 0;
  for (int i = 0; i < n; ++i) {
    if (i % 2 == 0) {
      total += i;
    } else {
      total -= 1;
    }
  }
  total *= 2;
  total += n;
  return total;
}
