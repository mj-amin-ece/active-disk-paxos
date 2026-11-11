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
#define QUORUM_ROUNDS 2
// One round of the kernel-side quorum: the key it holds, whether it is open
// and whether it fired, its tally, and one vote bit per cluster position.
struct quorum_round {
  __u64 key;
  __u8 open;
  __u8 done;
  __u8 tally;
  __u8 bits[1];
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
  __uint(map_flags, 1024);
  __type(key, int);
  __type(value, struct quorum_round);
  __uint(max_entries, 2);
  __uint(pinning, LIBBPF_PIN_NONE);
} quorum_map SEC(".maps");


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

static inline __attribute__((always_inline)) __u8 quorum_add(__u32 position, __u64 key) {

    // The sender's POSITION, from the frame header: a position
    // the cluster does not have can never set a bit. Returning 0 (no vote
    // counted) keeps the caller's `tally != threshold` test true, so the
    // stranger's packet is dropped. The bound is also what proves to the
    // verifier that `block` stays inside the 3 positions the bitmap was sized for.
    if (position >= 3) {
      return 0;
    }
    // The round's entry: the key modulo the table's size (2 rounds).
    __u32 entry = key % QUORUM_ROUNDS;
    struct quorum_round *r = bpf_map_lookup_elem(&quorum_map, &entry);
    if (!r) {
      return 0; // fail closed: -1 would come back as 255 and pass any threshold
    }
    if (!r->open || r->key < key) {
      // A greater key claims the entry: the round it displaces is forgotten.
      r->key = key;
      r->open = 1;
      r->done = 0;
      r->tally = 0;
      __builtin_memset(r->bits, 0, sizeof(r->bits));
    } else if (r->key > key) {
      return 0; // a late vote for a round a greater key displaced
    }
    if (r->done) {
      return 0; // the round fired: nothing more for its key
    }
    // The voter's bit: byte position / 8 of the bitmap, bit position % 8 of that byte.
    __u32 block = position / 8;
    __u32 bit = position % 8;
    if (r->bits[block] & (1 << bit)) {
      return 0; // this sender voted already
    }
    r->bits[block] |= (1 << bit);
    r->tally++; // __u8 tally: wraps after 256 distinct voters, far past any supported cluster
    if (r->tally == 2) {
      r->done = 1;
    }
    return r->tally; // the tally after a NEW vote: the caller fires on the threshold exactly
    
}

static inline __attribute__((always_inline)) int sender_is_member(__u32 position, __u32 saddr, __u16 sport) {

  switch (position) {
    case 0: return saddr == 16777226U && sport == bpf_htons(13254);
    case 1: return saddr == 33554442U && sport == bpf_htons(13254);
    default: return 0;
  }
    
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
// gives it: another cluster's frame, a forged sender or this node's own frame
// casts no vote (and passes on).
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

// The frame's round: the key read from the payload (0 for the one-round
// form). The key modulo the table's size decides the entry it takes.
__u64 round_key = (__u64)((*(__s32 *) ((packet) + 0)));
// The tally after this frame's vote, or 0 when it counted nothing: a
// stranger's position, a repeat voter, a late key, a round that fired.
__u8 q = quorum_add(position, round_key);
if (q != 2)
  return RETURN_NOW | XDP_DROP;

(*(__s32 *) ((packet) + 4)) = 100;

return XDP_PASS; // the firing frame passes on, so a user-space routine of the type may see it too.
          
}


char _license[] SEC("license") = "GPL";
