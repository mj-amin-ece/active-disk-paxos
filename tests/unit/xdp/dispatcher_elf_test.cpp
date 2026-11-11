// The dispatcher as an embedded program. The object compiled at build time from src/xdp/dispatcher.c opens from
// memory without a compiler, names its entry, and carries the used word in its data section. The chain reads that
// word once per packet.
#include "xdp/programs/dispatcher.h"

#include <bpf/btf.h>
#include <bpf/libbpf.h>
#include <cstdint>
#include <fmt/format.h>
#include <gtest/gtest.h>

TEST(DispatcherElf, TheEmbeddedObjectOpensNamesItsEntryAndCarriesTheUsedWord) {
  const auto elf = commpass::xdp::Dispatcher::embedded_object();
  ASSERT_GT(elf.size(), 0U);
  struct bpf_object *object = bpf_object__open_mem(elf.data(), elf.size(), nullptr);
  ASSERT_NE(object, nullptr) << "the embedded object does not open";
  EXPECT_NE(bpf_object__find_program_by_name(object, "dispatcher"), nullptr) << "the entry";

  struct bpf_map *bss = bpf_object__find_map_by_name(object, ".bss");
  ASSERT_NE(bss, nullptr) << "the used word lives in the object's data section";
  EXPECT_EQ(bpf_map__value_size(bss), sizeof(std::uint32_t)) << "one word";

  bpf_object__close(object);
}

// The sixteen freplace targets are in the object's BTF by name.
TEST(DispatcherElf, TheObjectCarriesTheSixteenSlotFunctions) {
  const auto elf = commpass::xdp::Dispatcher::embedded_object();
  struct bpf_object *object = bpf_object__open_mem(elf.data(), elf.size(), nullptr);
  ASSERT_NE(object, nullptr);
  const struct btf *btf = bpf_object__btf(object);
  ASSERT_NE(btf, nullptr) << "compiled with -g";

  for (int slot = 0; slot < 16; ++slot) {
    EXPECT_GT(btf__find_by_name_kind(btf, fmt::format("program_{}", slot).c_str(), BTF_KIND_FUNC), 0)
        << "slot " << slot;
  }
  EXPECT_LT(btf__find_by_name_kind(btf, "program_16", BTF_KIND_FUNC), 0) << "sixteen, not more";

  bpf_object__close(object);
}
