/*
 * A six-line function without a doc block: under the threshold.
 * The tests use it.
 */

int run(int n) {
  int total = 0;
  for (int i = 0; i < n; ++i) {
    total += i;
  }
  return total;
}
