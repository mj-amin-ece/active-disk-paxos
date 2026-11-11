/*
 * The AF_XDP redirect (layer 6, xdp): the sub-program that sends this process's frames into the AF_XDP socket of
 * the queue they arrived on. Compiled at build time by clang's BPF target with BTF and embedded in the library.
 * The port is a word of the read-only data, set by `xdp::SocketRedirect` before loading
 * (`bpf_map__set_initial_value`), so one object serves every instance. The XSK map is the object's, keyed by the
 * receive queue index with an entry per queue a NIC can have (one socket per queue of the set). The frame filter
 * is the one the generated programs run (`is_commpass_frame`): Ethernet, IPv4, UDP to the port, the header's
 * magic and version (`net/header/frame_wire.h`, the definition the C++ header shares).
 */

#include <linux/bpf.h>
#include <linux/if_ether.h>
#include <linux/in.h>
#include <linux/ip.h>
#include <linux/udp.h>

/* After the kernel headers: the helpers' prototypes use their integer types (the blocks stay in this order). */
#include "net/header/frame_wire.h"

#include <bpf/bpf_endian.h>
#include <bpf/bpf_helpers.h>

/* A slot's verdict with this bit set decides the packet: the dispatcher returns it, the bit stripped. */
#define RETURN_NOW (1u << 31)
/* The XSK map's entries: a socket per queue index a NIC can have (the queue set's 64 bits). */
#define MAX_QUEUES 64

/* The instance's UDP port, set before the load: only the frames addressed to it are redirected. */
const volatile __u16 commpass_port = 0;

struct {
  __uint(type, BPF_MAP_TYPE_XSKMAP);
  __uint(max_entries, MAX_QUEUES);
  __type(key, int);
  __type(value, int);
} xsk_map SEC(".maps");

/** Whether the packet is a commpass frame of this process: the transport headers in bounds, UDP to the port, the
 * magic and the version. */
static __always_inline int is_commpass_frame(void *data_start, void *data_end) {
  if (data_start + sizeof(struct ethhdr) + sizeof(struct iphdr) + sizeof(struct udphdr) + COMMPASS_FRAME_HDR > data_end)
    return 0;
  if (bpf_ntohs(((struct ethhdr *) data_start)->h_proto) != ETH_P_IP)
    return 0;
  if (((struct iphdr *) (data_start + sizeof(struct ethhdr)))->protocol != IPPROTO_UDP)
    return 0;
  struct udphdr *udp = (struct udphdr *) (data_start + sizeof(struct ethhdr) + sizeof(struct iphdr));
  if (udp->dest != bpf_htons(commpass_port))
    return 0;
  __u8 *hdr = (__u8 *) (data_start + sizeof(struct ethhdr) + sizeof(struct iphdr) + sizeof(struct udphdr));
  if (hdr[0] != COMMPASS_FRAME_MAGIC || hdr[1] != COMMPASS_FRAME_VERSION)
    return 0;
  return 1;
}

SEC("freplace")

/** The slot's program: a commpass frame of this process goes through the XSK map to the AF_XDP socket of its queue.
 * Every other packet passes to the kernel. */
int redirect(struct xdp_md *ctx) {
  void *data_start = (void *) (long) ctx->data;
  void *data_end = (void *) (long) ctx->data_end;
  if (!is_commpass_frame(data_start, data_end))
    return XDP_PASS;
  int verdict = bpf_redirect_map(&xsk_map, ctx->rx_queue_index, 0);
  if (verdict == XDP_REDIRECT)
    return RETURN_NOW | verdict;
  return verdict;
}

char _license[] SEC("license") = "GPL";
