#include "xdp/programs/subprogs/receive.h"

#include "utils/constants.h"
#include "xdp/gen/snippets.h"

/*
 * The receive program's C (layer 6, xdp): the frame filter, the tag, the sender gate, the bounds check, the
 * condition, the updates, the verdict.
 */

namespace commpass::xdp {

gen::CodeBuilder Receive::generate_code(int state_fd, std::span<const system::RemoteSystem> remotes, std::uint16_t tag,
                                        std::size_t packet_size, std::size_t state_size,
                                        const meta::Condition &condition, const meta::Updates &updates,
                                        meta::ReceiveAction action, std::uint16_t self_position,
                                        std::uint16_t local_port) noexcept {
  std::string_view return_action;
  switch (action) {
    case meta::ReceiveAction::DROP: return_action = "RETURN_NOW | XDP_DROP"; break;
    case meta::ReceiveAction::PASS:
      // No RETURN_NOW: a packet still wanted in user space must reach the AF_XDP redirect program, which runs behind
      // the routines.
      return_action = "XDP_PASS";
      break;
    case meta::ReceiveAction::RETX: return_action = "RETURN_NOW | XDP_TX"; break;
  }

  return gen::CodeBuilder()
      .filter_port(local_port)
      .setup_state(state_size, state_fd)
      .add_function(snippets::member_endpoint_function(remotes))
      // The echo swaps the addresses and names this node as the sender. Only a RETX program calls it; in the others
      // the compiler drops it.
      .add_function(snippets::addr_swap_function(self_position))
      // The prologue (the frame check, the tag, the sender, the bounds, the state) is spelled in each of the three
      // sub-programs. Each pastes its own text and the golden test pins all three, so a shared piece would be a
      // second place to read the one the compiler sees.
      .add_function(gen::Function{
          .section = "recv",
          .return_type = "int",
          .name = "receive",
          .parameters = "struct xdp_md *ctx",
          .body =
              fmt::format(R"(
void *data_start = (void *)(long)ctx->data;
void *data_end = (void *)(long)ctx->data_end;

// Check if packet is a Commpass frame of this routine's payload type.
if (!is_commpass_frame(data_start, data_end))
  return XDP_PASS;
{tag_check}

// The sender position the header names, from the endpoint the peer list
// gives it, as the quorum program does: another cluster's
// frame, a forged sender or this node's own frame passes to the stack.
struct iphdr *ip = (struct iphdr *)(data_start + sizeof (struct ethhdr));
struct udphdr *udp = (struct udphdr *)(data_start + sizeof (struct ethhdr) + sizeof (struct iphdr));
__u32 position = {sender_position};
if (!sender_is_member(position, ip->saddr, udp->source))
  return XDP_PASS;

__u32 packet_size = {packet_size};
__u8 *packet = (__u8*)data_start + sizeof (struct ethhdr) + sizeof (struct iphdr) + sizeof (struct udphdr) + COMMPASS_FRAME_HDR;
if ((void*)(packet + packet_size) > data_end)
  return XDP_PASS;

int key = 0;
__u8 *state = bpf_map_lookup_elem(&state_map, &key);
if (!state)
  return XDP_PASS;

if (!({condition})) {{
  return XDP_PASS;
}}

{updates}
{echo}
return {action};
          )",
                          fmt::arg("tag_check", snippets::tag_check(tag)),
                          fmt::arg("sender_position", snippets::SENDER_POSITION), fmt::arg("packet_size", packet_size),
                          fmt::arg("condition", condition.to_string()), fmt::arg("updates", updates.to_string()),
                          fmt::arg("echo", action == meta::ReceiveAction::RETX ? "swap_eth_ip_addr(data_start);" : ""),
                          fmt::arg("action", return_action))});
}

Receive::Receive(int state_fd, std::span<const system::RemoteSystem> remotes, std::uint16_t tag,
                 std::size_t packet_size, std::size_t state_size, const meta::Condition &condition,
                 const meta::Updates &updates, meta::ReceiveAction action, std::uint16_t self_position,
                 std::uint16_t local_port)
    : SubProgram(generate_code(state_fd, remotes, tag, packet_size, state_size,
                               checked(condition, updates, tag, packet_size, state_size), updates, action,
                               self_position, local_port),
                 "receive") {}

}  // namespace commpass::xdp
