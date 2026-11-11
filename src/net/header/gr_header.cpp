#include "net/header/gr_header.h"

#include <cstring>

/*
 * The global routing header's one setter (layer 2, net): every field zero.
 */

namespace commpass::net {

GRHeader &GRHeader::reset() {
  memset(&m_header, 0, sizeof(m_header));
  return *this;
}
}  // namespace commpass::net
