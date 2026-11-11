/*
 * The dispatcher (layer 6, xdp): the one XDP program an interface takes. Compiled at build time by clang's BPF
 * target with BTF and embedded in the library, as the probe is. Its sixteen slot functions are the `freplace`
 * targets a kernel-side routine or an AF_XDP redirect replaces at run time. The `used` word in the data section
 * says which slots hold a program; the main program reads it once per packet and calls those slots alone, in
 * order. User space (xdp::Dispatcher) sets a slot's bit after the slot's link is attached and clears it before the
 * link goes, so a packet never calls into an empty slot.
 */

#include <linux/bpf.h>

/* After the kernel header: the helpers' prototypes use its integer types (the two blocks stay in this order). */
#include <bpf/bpf_helpers.h>

/* A slot's verdict with this bit set decides the packet: the chain returns it, the bit stripped. */
#define RETURN_NOW (1u << 31)
#define MAX_PROGRAMS 16
_Static_assert(MAX_PROGRAMS == 16, "sixteen slots: the SLOT and CALL lines below, one bit each of the used word");

/* The used word: bit `i` set when slot `i` holds a program. Zero at load: the chain calls nothing. */
__u32 used = 0;

/* A slot: a global function (the `freplace` target must be one), kept out of line and never folded away. */
#define SLOT(i)                                                                                                        \
  __attribute__((noinline)) int program_##i(volatile struct xdp_md *ctx) {                                             \
    volatile int verdict = 0;                                                                                          \
    if (!ctx)                                                                                                          \
      return RETURN_NOW | XDP_ABORTED;                                                                                 \
    return verdict;                                                                                                    \
  }

SLOT(0)
SLOT(1)
SLOT(2)
SLOT(3)
SLOT(4)
SLOT(5)
SLOT(6)
SLOT(7)
SLOT(8)
SLOT(9)
SLOT(10)
SLOT(11)
SLOT(12)
SLOT(13)
SLOT(14)
SLOT(15)

/* The slot's call, when its bit is set. */
#define CALL(i)                                                                                                        \
  if (bits & (1u << (i))) {                                                                                            \
    verdict = program_##i(ctx);                                                                                        \
    if (verdict & RETURN_NOW)                                                                                          \
      return verdict & ~RETURN_NOW;                                                                                    \
  }

SEC("xdp")

/** The program the interface runs on every packet. It calls the slots whose bit is set, in order, and returns the
 * first verdict that decides the packet, or XDP_PASS when none does. */
int dispatcher(struct xdp_md *ctx) {
  int verdict;
  if (!ctx)
    return XDP_ABORTED;
  const __u32 bits = used; /* one load per packet */
  CALL(0)
  CALL(1)
  CALL(2)
  CALL(3)
  CALL(4)
  CALL(5)
  CALL(6)
  CALL(7)
  CALL(8)
  CALL(9)
  CALL(10)
  CALL(11)
  CALL(12)
  CALL(13)
  CALL(14)
  CALL(15)
  return XDP_PASS;
}

char _license[] SEC("license") = "GPL";
