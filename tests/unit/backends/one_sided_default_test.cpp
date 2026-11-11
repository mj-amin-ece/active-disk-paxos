#include "backends/backend.h"
#include "backends/one_sided.h"
#include "probe_backend.h"

#include <gtest/gtest.h>

using namespace commpass;

// The register engine asks the backend for the one-sided plane. A backend
// without one returns null, and nothing casts to a concrete backend.
TEST(OneSided, ABackendWithoutThePlaneAnswersNull) {
  register_test::ProbeBackend backend;
  backends::Backend &base = backend;
  EXPECT_EQ(base.one_sided(), nullptr);
}

TEST(OneSided, TheCompletionNamesTheOperationKind) {
  const backends::OneSided::Completion completion{.slot = 3, .op = backends::OneSided::Op::CAS, .ok = true};
  EXPECT_EQ(completion.op, backends::OneSided::Op::CAS);
  static_assert(sizeof(backends::OneSided::Completion) <= 8);
}
