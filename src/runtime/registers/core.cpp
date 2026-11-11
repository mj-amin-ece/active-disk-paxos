#include "runtime/registers/core.h"

/*
 * The reply cache's two operations (layer 8, runtime): the verdict on a request's op id, and the store of the
 * reply just executed. The class doc in `runtime/registers/core.h` gives the exactly-once argument.
 */

namespace commpass::registers {

ReplayVerdict ReplyCache::check(std::uint64_t op_id, std::uint16_t reg_id) const {
  // Staleness is decided on the op id alone: an older id is an op the client already finished, on whatever register
  // it named.
  if (op_id == 0 || op_id < m_op_id) {
    return ReplayVerdict::DROP;
  }
  // A replay must be the same op on the same register. The cached id on another register is not a retransmission
  // of anything this entry answered.
  return op_id == m_op_id && reg_id == m_reg_id ? ReplayVerdict::REPLAY : ReplayVerdict::EXECUTE;
}

void ReplyCache::store(std::uint64_t op_id, std::uint16_t reg_id, MsgType type, std::uint64_t detail,
                       std::span<const std::uint8_t> value) {
  m_op_id = op_id;
  m_reg_id = reg_id;
  m_type = type;
  m_detail = detail;
  m_value.assign(value.begin(), value.end());
}

}  // namespace commpass::registers
