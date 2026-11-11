#include <string.h>
#include <linux/udp.h>
#include <linux/ip.h>
#include <linux/in.h>
#include <linux/if_ether.h>
#include <linux/bpf.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_endian.h>

#define COMMPASS_FRAME_HDR 8
#define COMMPASS_PORT 13254
#define TIMEOUT_NS 1000000ULL
struct timeout_val {
  struct bpf_timer timer;
  __u8 initialized;
};


struct {
  __uint(type, 2);
  __uint(map_flags, 1024);
  __type(key, int);
  __type(value, __u8[8]);
  __uint(max_entries, 1);
  __uint(pinning, LIBBPF_PIN_NONE);
} state_map SEC(".maps");


struct {
  __uint(type, 2);
  __uint(map_flags, 0);
  __type(key, int);
  __type(value, struct timeout_val);
  __uint(max_entries, 1);
  __uint(pinning, LIBBPF_PIN_NONE);
} timeout_map SEC(".maps");


static inline __attribute__((always_inline)) int is_commpass_frame(void *data_start, void *data_end) {

    if (data_start + sizeof (struct ethhdr) + sizeof (struct iphdr) + sizeof (struct udphdr) + COMMPASS_FRAME_HDR > data_end)
      return 0;
    if (bpf_ntohs(((struct ethhdr *)data_start)->h_proto) != ETH_P_IP)
      return 0;
    if (((struct iphdr *)(data_start + sizeof (struct ethhdr)))->protocol != IPPROTO_UDP)
      return 0;
    struct udphdr *udp = (struct udphdr *)(data_start + sizeof (struct ethhdr) + sizeof (struct iphdr));
    if (udp->dest != bpf_htons(COMMPASS_PORT))
      return 0;
    __u8 *hdr = (__u8 *)(data_start + sizeof (struct ethhdr) + sizeof (struct iphdr) + sizeof (struct udphdr));
    if (hdr[0] != 197 || hdr[1] != 1)
      return 0;
    return 1;
    
}

static inline __attribute__((always_inline)) int sender_is_member(__u32 position, __u32 saddr, __u16 sport) {

  switch (position) {
    case 0: return saddr == 16777226U && sport == bpf_htons(13254);
    case 1: return saddr == 33554442U && sport == bpf_htons(13254);
    default: return 0;
  }
    
}

static inline __attribute__((always_inline)) void swap_eth_ip_addr(void *data) {

struct ethhdr *eth = data;
struct iphdr *ip = (struct iphdr *)(eth + 1);
struct udphdr *udp = (struct udphdr *)(ip + 1);

__u8 tmp[ETH_ALEN];
__builtin_memcpy(tmp, eth->h_dest, ETH_ALEN);
__builtin_memcpy(eth->h_dest, eth->h_source, ETH_ALEN);
__builtin_memcpy(eth->h_source, tmp, ETH_ALEN);

__u32 saddr = ip->saddr;
ip->saddr = ip->daddr;
ip->daddr = saddr;
/* The IP header checksum stays valid: swapping two fields does not change the
   one's-complement sum. Zeroing it made every Linux IP receiver drop the echo
   (an AF_XDP receiver skips the check, which is why only it ever saw one). */

__u16 sport = udp->source;
udp->source = udp->dest;
udp->dest = sport;
udp->check = 0;

/* The frame header follows the UDP header; its sender field is at byte 4 (magic, version, tag, then the
   sender): the echo names this node. */
__u8 *fh = (__u8 *)(udp + 1);
*(__be16 *)(fh + 4) = bpf_htons(2);
    
}

static int timeout_expired(void *map, int *key, struct timeout_val *val) {

int skey = 0;
__u8 *state = bpf_map_lookup_elem(&state_map, &skey);
if (!state)
  return 0;

(*(__s32 *) ((state) + 4)) = 1;

bpf_timer_start(&val->timer, TIMEOUT_NS, 0);
return 0;
          
}

SEC("recv")
int receive(struct xdp_md *ctx) {

void *data_start = (void *)(long)ctx->data;
void *data_end = (void *)(long)ctx->data_end;

if (!is_commpass_frame(data_start, data_end))
  return XDP_PASS;
// The frame header's tag (bytes 2-3) against this routine's payload type
if (bpf_ntohs(*(__be16 *)((__u8 *)data_start + sizeof (struct ethhdr) + sizeof (struct iphdr) + sizeof (struct udphdr) + 2)) != 23415)
  return XDP_PASS;

// The sender position the header names, from the endpoint the peer list
// gives it, as the quorum program does: another cluster's
// frame, a forged sender or this node's own frame passes to the stack.
struct iphdr *ip = (struct iphdr *)(data_start + sizeof (struct ethhdr));
struct udphdr *udp = (struct udphdr *)(data_start + sizeof (struct ethhdr) + sizeof (struct iphdr));
__u32 position = bpf_ntohs(*(__be16 *)((__u8 *)data_start + sizeof (struct ethhdr) + sizeof (struct iphdr) + sizeof (struct udphdr) + 4));
if (!sender_is_member(position, ip->saddr, udp->source))
  return XDP_PASS;

__u32 packet_size = 8;
__u8 *packet = (__u8*)data_start + sizeof (struct ethhdr) + sizeof (struct iphdr) + sizeof (struct udphdr) + COMMPASS_FRAME_HDR;
if ((void*)(packet + packet_size) > data_end)
  return XDP_PASS;

int key = 0;
__u8 *state = bpf_map_lookup_elem(&state_map, &key);
if (!state)
  return XDP_PASS;

if (!((*(__s32 *) ((packet) + 0)) == 3)) {
  return XDP_PASS;
}

(*(__s32 *) ((state) + 4)) = 0;

struct timeout_val *tv = bpf_map_lookup_elem(&timeout_map, &key);
if (!tv)
  return XDP_PASS;
if (!tv->initialized) {
  bpf_timer_init(&tv->timer, &timeout_map, 1 /* CLOCK_MONOTONIC */);
  bpf_timer_set_callback(&tv->timer, timeout_expired);
  tv->initialized = 1;
}
bpf_timer_start(&tv->timer, TIMEOUT_NS, 0);
swap_eth_ip_addr(data_start);
return RETURN_NOW | XDP_TX;
          
}

SEC("syscall")
int arm(void *ctx) {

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
          
}


char _license[] SEC("license") = "GPL";
