#pragma once

/*
 * The commpass frame header on the wire (layer 2, net): the three facts its three readers share. The readers are the
 * C++ header (`frame_header.h`), the generated kernel-side programs (through `net::FrameHeader`'s constants) and the
 * embedded AF_XDP redirect. The redirect (`src/xdp/socket_redirect.c`) includes this file. The facts are the header's
 * size and the two bytes that open it. Plain C, no namespace, so a BPF program compiled at build time reads the one
 * definition.
 */

// NOLINTBEGIN(cppcoreguidelines-macro-to-enum,modernize-macro-to-enum): plain C, read by a BPF program compiled at
// build time
/** The frame header's bytes: in front of every payload, after the transport headers. */
#define COMMPASS_FRAME_HDR 8
/** The first byte of a frame: tells a frame from a bootstrap straggler and from noise. */
#define COMMPASS_FRAME_MAGIC 0xC5
/** The second byte: the header's version. */
#define COMMPASS_FRAME_VERSION 1
// NOLINTEND(cppcoreguidelines-macro-to-enum,modernize-macro-to-enum)
