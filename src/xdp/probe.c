/*
 * The XDP support probe (layer 6, xdp): the smallest XDP program there is. `xdp::probe_support` attaches it to an
 * interface in each mode, best first, and detaches it again to learn which mode the interface takes. Compiled at
 * build time by clang's BPF target and embedded as `PROBE_ELF` (cmake/embed_bytes.cmake), so the bytes the probe
 * loads are always these lines.
 *
 * No system header: the two facts the program needs are the kernel's ABI, so a build on any distribution needs no
 * BPF include path. A program in the "xdp" section is an XDP program, and XDP_PASS is the verdict 2.
 */

#define SEC(name) __attribute__((section(name), used))
#define XDP_PASS 2

struct xdp_md;

SEC("xdp")

int xdp_main(struct xdp_md *ctx) {
  (void) ctx;
  return XDP_PASS;
}

/* libbpf refuses a program without a licence section; GPL unlocks every helper (none is used here). */
char probe_license[] SEC("license") = "GPL";
