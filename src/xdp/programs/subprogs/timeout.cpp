#include "xdp/programs/subprogs/timeout.h"

#include "utils/constants.h"
#include "utils/error.h"
#include "xdp/gen/snippets.h"

#include <bpf/libbpf.h>
#include <cerrno>
#include <cstring>
#include <fmt/format.h>

/*
 * The timeout program's C (layer 6, xdp): the timer's map, the expiry callback, the arrival path that re-arms it,
 * and the arming at registration. The arming is a syscall program and the run of it; under RETX the arrival path
 * echoes a frame with its addresses swapped.
 */

namespace commpass::xdp {

namespace {
// The value of the timer's map as the generated C declares it: `struct timeout_val { struct bpf_timer timer; __u8
// initialized; }`. The kernel's 16-byte timer, the flag byte, padded to the 8-byte alignment of the timer.
constexpr std::size_t TIMER_ALIGNMENT = 8;
constexpr std::size_t TIMEOUT_VALUE_BYTES =
    ((sizeof(struct bpf_timer) + sizeof(std::uint8_t) + TIMER_ALIGNMENT - 1) / TIMER_ALIGNMENT) * TIMER_ALIGNMENT;
// The timer and one alignment unit for the flag.
static_assert(TIMEOUT_VALUE_BYTES == sizeof(struct bpf_timer) + TIMER_ALIGNMENT);

/** The dispatcher's verdict for a matching packet, as the generated C returns it. */
std::string_view return_action_text(meta::ReceiveAction action) {
  switch (action) {
    case meta::ReceiveAction::DROP: return "RETURN_NOW | XDP_DROP";
    case meta::ReceiveAction::PASS: return "XDP_PASS";
    case meta::ReceiveAction::RETX: return "RETURN_NOW | XDP_TX";
  }
  return "RETURN_NOW | XDP_DROP";
}

/**
 * The expiry path: the timer's callback, which runs in softirq with no packet, over the state only. It re-arms the
 * timer, so a continued silence fires once per window.
 */
gen::Function expiry_function(const meta::Updates &expiry_updates) {
  return {.qualifiers = "static",
          .return_type = "int",
          .name = "timeout_expired",
          .parameters = "void *map, int *key, struct timeout_val *val",
          .body = fmt::format(R"(
int skey = 0;
__u8 *state = bpf_map_lookup_elem(&state_map, &skey);
if (!state)
  return 0;

{}
bpf_timer_start(&val->timer, TIMEOUT_NS, 0);
return 0;
          )",
                              expiry_updates.to_string())};
}

/**
 * The arming path: a syscall program the registration runs once through BPF_PROG_RUN. The timer then runs from the
 * start, and a peer that never sends is suspected after one window. It needs the kernel's syscall programs (5.14);
 * without them the first matching packet arms the timer, as the arrival path does anyway.
 */
gen::Function arm_function() {
  return {.section = "syscall", .return_type = "int", .name = "arm", .parameters = "void *ctx", .body = R"(
int key = 0;
struct timeout_val *tv = bpf_map_lookup_elem(&timeout_map, &key);
if (!tv)
  return 1;
if (!tv->initialized) {
  bpf_timer_init(&tv->timer, &timeout_map, 1 /* CLOCK_MONOTONIC */);
  bpf_timer_set_callback(&tv->timer, timeout_expired);
  tv->initialized = 1;
}
bpf_timer_start(&tv->timer, TIMEOUT_NS, 0);
return 0;
          )"};
}

/**
 * The arrival path of a timeout program: a matching frame runs the packet updates and re-arms the deadline;
 * everything else passes through untouched. The prologue (the frame check, the tag, the sender, the bounds, the
 * state) is spelled in each of the three sub-programs. Each pastes its own text and the golden test pins all three,
 * so a shared piece would be a second place to read the one the compiler sees.
 */
gen::Function arrival_function(std::uint16_t tag, std::size_t packet_size, const meta::Condition &condition,
                               const meta::Updates &packet_updates, meta::ReceiveAction action,
                               std::string_view return_action) {
  return gen::Function{
      .section = "recv",
      .return_type = "int",
      .name = "receive",
      .parameters = "struct xdp_md *ctx",
      .body = fmt::format(R"(
void *data_start = (void *)(long)ctx->data;
void *data_end = (void *)(long)ctx->data_end;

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
struct timeout_val *tv = bpf_map_lookup_elem(&timeout_map, &key);
if (!tv)
  return XDP_PASS;
if (!tv->initialized) {{
  bpf_timer_init(&tv->timer, &timeout_map, 1 /* CLOCK_MONOTONIC */);
  bpf_timer_set_callback(&tv->timer, timeout_expired);
  tv->initialized = 1;
}}
bpf_timer_start(&tv->timer, TIMEOUT_NS, 0);
{echo}
return {action};
          )",
                          fmt::arg("tag_check", snippets::tag_check(tag)),
                          fmt::arg("sender_position", snippets::SENDER_POSITION), fmt::arg("packet_size", packet_size),
                          fmt::arg("condition", condition.to_string()), fmt::arg("updates", packet_updates.to_string()),
                          fmt::arg("echo", action == meta::ReceiveAction::RETX ? "swap_eth_ip_addr(data_start);" : ""),
                          fmt::arg("action", return_action))};
}
}  // namespace

gen::CodeBuilder Timeout::generate_code(int state_fd, std::span<const system::RemoteSystem> remotes, std::uint16_t tag,
                                        std::uint64_t timeout_ns, std::size_t packet_size, std::size_t state_size,
                                        const meta::Condition &condition, const meta::Updates &expiry_updates,
                                        const meta::Updates &packet_updates, meta::ReceiveAction action,
                                        std::uint16_t self_position, std::uint16_t local_port,
                                        bool arm_at_registration) noexcept {
  gen::CodeBuilder builder;
  builder.filter_port(local_port)
      .setup_state(state_size, state_fd)
      .add_function(snippets::member_endpoint_function(remotes))
      // The echo (RETX) swaps the addresses and names this node as the sender, as the receive program does;
      // otherwise unused and optimised out.
      .add_function(snippets::addr_swap_function(self_position))
      // The timer lives in its own map, declared here so libbpf creates it at load time with BTF. The kernel refuses
      // bpf_timer fields in maps created by a plain userspace bpf_map_create, which has no btf_id. Not mmapable: the
      // kernel rejects BPF_F_MMAPABLE on timer-bearing maps.
      .add_global_declaration(fmt::format("#define TIMEOUT_NS {}ULL", timeout_ns))
      .add_global_declaration(R"(struct timeout_val {
  struct bpf_timer timer;
  __u8 initialized;
};)")
      .add_map(gen::Map{.name = "timeout_map",
                        .map_type = BPF_MAP_TYPE_ARRAY,
                        .flags = 0,
                        .key_type = {"int", sizeof(int)},
                        .value_type = {"struct timeout_val", TIMEOUT_VALUE_BYTES},
                        .max_entries = 1})
      .add_function(expiry_function(expiry_updates))
      .add_function(arrival_function(tag, packet_size, condition, packet_updates, action, return_action_text(action)));

  if (arm_at_registration) {
    builder.add_function(arm_function());
  }
  return builder;
}

Timeout::Timeout(int state_fd, std::span<const system::RemoteSystem> remotes, std::uint16_t tag,
                 std::uint64_t timeout_ns, std::size_t packet_size, std::size_t state_size,
                 const meta::Condition &condition, const meta::Updates &expiry_updates,
                 const meta::Updates &packet_updates, meta::ReceiveAction action, std::uint16_t self_position,
                 std::uint16_t local_port, bool arm_at_registration)
    // The two nested `checked` calls validate the condition with each update list before any C is generated: the
    // inner call with the expiry updates, the outer with the packet updates. Each returns the condition.
    : SubProgram(generate_code(state_fd, remotes, tag, timeout_ns, packet_size, state_size,
                               checked(checked(condition, expiry_updates, tag, packet_size, state_size), packet_updates,
                                       tag, packet_size, state_size),
                               expiry_updates, packet_updates, action, self_position, local_port, arm_at_registration),
                 "receive"),
      m_arms_at_registration(arm_at_registration) {}

void Timeout::arm() {
  if (!m_arms_at_registration) {
    return;
  }

  const struct bpf_program *program = bpf_object__find_program_by_name(m_object.get(), "arm");
  if (program == nullptr) {
    throw EnvironmentError(ErrorCode::XDP_SETUP, "the timeout program has no arm program");
  }

  // A syscall program takes its context from user space: eight zero bytes nobody reads. The run arms the timer in the
  // kernel at once.
  std::uint64_t context = 0;
  bpf_test_run_opts options{};
  options.sz = sizeof(options);
  options.ctx_in = &context;
  options.ctx_size_in = sizeof(context);
  const int status = bpf_prog_test_run_opts(bpf_program__fd(program), &options);
  if (status != 0) {
    throw EnvironmentError(
        ErrorCode::XDP_SETUP,
        fmt::format("the kernel timer could not be armed at registration: {}", std::strerror(-status)));
  }
  if (options.retval != 0) {
    throw EnvironmentError(
        ErrorCode::XDP_SETUP,
        fmt::format("the kernel timer could not be armed at registration: the arm program returned {}",
                    options.retval));
  }
}

}  // namespace commpass::xdp
