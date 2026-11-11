#include "commpass.h"
#include "system/system.h"
#include "utils/error.h"
#include "utils/logger.h"

#include <gtest/gtest.h>
#include <optional>
#include <unistd.h>
#include <utility>

using namespace commpass;

TEST(SingleNode, LogLevelOptionApplies) {
  const LogLevel before = Logger::get().level();
  Logger::get().set_level(LogLevel::WARNING);
  {
    const Commpass instance = Commpass::init("lo", {}, Commpass::Options{.log_level = LogLevel::ERROR});
    EXPECT_EQ(Logger::get().level(), LogLevel::ERROR);
  }
  Logger::get().set_level(before);
}

TEST(SingleNode, IsMovableAndItsReferencesSurvive) {
  std::optional<Commpass> holder;
  Commpass first = Commpass::init("lo");
  const system::LocalSystem *local = &first.local_system();
  holder.emplace(std::move(first));
  EXPECT_EQ(&holder->local_system(), local);
  holder->stop();
  holder->run();  // returns at once: stop() is set
}
