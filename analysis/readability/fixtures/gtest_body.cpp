/*
 * A fixture of the comment check: a test body as gtest's TEST macro expands it, longer than ten lines, which needs no
 * doc block (the test's name is its documentation).
 */
#include <vector>

class Suite_ANameThatSaysWhatItPins_Test {
public:
  void TestBody();
};

void Suite_ANameThatSaysWhatItPins_Test::TestBody() {
  std::vector<int> values;
  values.push_back(1);
  values.push_back(2);
  values.push_back(3);
  values.push_back(4);
  values.push_back(5);
  values.push_back(6);
  values.push_back(7);
  values.push_back(8);
  values.push_back(9);
  (void) values;
}

void helper_without_a_block() {
  std::vector<int> values;
  values.push_back(1);
  values.push_back(2);
  values.push_back(3);
  values.push_back(4);
  values.push_back(5);
  values.push_back(6);
  values.push_back(7);
  values.push_back(8);
  values.push_back(9);
  (void) values;
}
