#include "runtime/registers/tag.h"

#include <gtest/gtest.h>

using commpass::registers::Tag;

TEST(RegisterTag, PackUnpackRoundTrip) {
  // The mask keeps the value within the sequence's bits.
  const Tag tag = Tag::make(0x0000'7fff'ffff'ffffULL & Tag::MAX_SEQ, 0xbeef);
  // The same mask: the sequence the tag was made from.
  EXPECT_EQ(tag.seq(), 0x0000'7fff'ffff'ffffULL & Tag::MAX_SEQ);
  EXPECT_EQ(tag.wid(), 0xbeef);
}

TEST(RegisterTag, IntegerOrderIsLexicographic) {
  // seq dominates; wid breaks ties. Both must fall out of the raw compare.
  EXPECT_LT(Tag::make(1, 9), Tag::make(2, 0));
  EXPECT_LT(Tag::make(2, 1), Tag::make(2, 2));
  EXPECT_EQ(Tag::make(3, 4), Tag::make(3, 4));
  EXPECT_GT(Tag::make(3, 5), Tag::make(3, 4));
}

TEST(RegisterTag, ZeroIsSmallest) {
  EXPECT_LT(Tag{}, Tag::make(0, 1));
  EXPECT_LT(Tag{}, Tag::make(1, 0));
}
