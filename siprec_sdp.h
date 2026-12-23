/*
 * siprec_sdp.h — parser for the SRS's SDP answer (RFC 7866 §7).
 *
 * mod_sofia generates the SRC offer; this unit extracts the
 * negotiated RTP endpoint(s) and payload type from the answer.
 *
 * Pure C, no FreeSWITCH dependency. Unit-testable.
 */
#ifndef SIPREC_SDP_H
#define SIPREC_SDP_H

#include <stddef.h>
#include <stdint.h>

/* ──────────────────────────────────────────────────────────── *
 * SDP answer parsing (SRS → SRC)                              *
 * ──────────────────────────────────────────────────────────── */

/* Maximum recorded streams per SIPREC dialog. SIPREC v1 models
 * a 2-leg call as one stream per direction (caller-spoken /
 * callee-spoken). This is also the size of the fixed arrays
 * siprec_invite_ctx_t.negotiated[] and siprec_media_ctx_t.
 * streams[]; both MUST be sized to this constant so the parser's
 * sizeof-based out_max stays in lockstep with the media path's
 * stream_idx (READ→0, WRITE→1) mapping. _Static_assert in
 * siprec_invite.c + siprec_media.c enforces the lockstep. */
#define SIPREC_MAX_STREAMS 2

/* Sentinel for siprec_negotiated_t.pt meaning "the SRS answer
 * carried no parseable payload type for this stream" (e.g. the
 * single-endpoint channel-var fallback path, which has no SDP
 * to read a PT from). The media fork treats this as "no
 * negotiated codec" and falls back to the original call's
 * read-codec-derived default. 0xFF is outside the 7-bit RTP
 * payload-type space (RFC 3550 §5.1) so it can never collide
 * with a real PT. */
#define SIPREC_PT_UNSET 0xFF

/* Address family of a negotiated RTP endpoint, from
 * siprec_sdp_addr_kind: an IPv4 or IPv6 literal, or neither. */
#define SIPREC_ADDR_NONE 0
#define SIPREC_ADDR_IPV4 4
#define SIPREC_ADDR_IPV6 6

/* siprec_sdp_addr_kind: classify an IP address literal as IPv4, IPv6 or
 * neither (SIPREC_ADDR_NONE for NULL/empty/garbage). Pure C, so the RTP
 * fork can pick the socket family and the tests can cover it without
 * FreeSWITCH. */
int siprec_sdp_addr_kind(const char *ip);

/* Per-stream negotiated remote endpoint state — the row type
 * siprec_sdp_parse_remote_streams writes, also embedded in
 * siprec_invite_ctx_t.negotiated[]. The struct is named (rather
 * than anonymous in both places) because two textually-separate
 * anonymous structs are nominally distinct types in C even when
 * their members match — a named tag is the only way to share the
 * type across translation units. */
typedef struct siprec_negotiated_s {
    /* IPv4 or IPv6 literal (RFC 4566 §5.7 connection address). */
    char     remote_ip[64];
    uint16_t remote_port;

    /* Payload type the SRS selected in its SDP answer — the
     * first PT token on this stream's m=audio line (RFC 3264
     * §6: the answerer's primary codec). The RTP fork MUST
     * encode and stamp THIS payload type; deriving the codec
     * from the original call leg would let the advertised codec
     * and the bytes on the wire diverge. v1's encoder supports the
     * static G.711 types 0 (PCMU) and 8 (PCMA); any other
     * answered value, or no SDP at all, is stored as
     * SIPREC_PT_UNSET and the fork falls back to the
     * read-codec default. */
    uint8_t  pt;

    /* 0-based index of this stream's m= line among ALL m= lines of
     * the answer. Answers keep the offer's m= order (RFC 3264 §6), so
     * this says which offered stream (and so which a=label) the
     * endpoint belongs to even when an earlier stream was declined
     * with port 0 and skipped. */
    int      mline;
} siprec_negotiated_t;

/* siprec_sdp_parse_remote_streams: walk the SRS-side SDP answer
 * and extract one (ip, port, pt) per m=audio block.
 *
 * RFC 4566 §5.7: a session-level c= applies to every m= block
 * unless the block has its own c= override. RFC 3264 §6: the
 * first payload type on the answer's m= line is the codec the
 * SRS selected. The transport token (RTP/AVP, RTP/SAVP, …) is
 * skipped without assuming its spelling.
 *
 * Returns the number of streams written into `out` (0..out_max).
 * Streams with port=0 are rejected per RFC 3264 §5.1 and skipped
 * — they consume an m= slot in the answer but are not active
 * media. A block whose m= line carries no parseable PT gets
 * out[].pt = SIPREC_PT_UNSET. out[].mline records which m= line
 * each stream came from.
 *
 * Both IPv4 and IPv6 connection lines (c=IN IP4 / c=IN IP6) are
 * parsed; siprec_sdp_addr_kind classifies the result so the fork can
 * open the matching socket family.
 *
 * Pure C, no FreeSWITCH dependency — unit-tested in
 * siprec_test.c. */
int siprec_sdp_parse_remote_streams(
    const char *sdp,
    siprec_negotiated_t *out,
    size_t out_max);

/* siprec_sdp_separate_append: build the rtp_append_audio_sdp value that
 * turns mod_sofia's single-m=audio offer into the two labelled streams
 * of separate-streams mode (RFC 7866 §8.5).
 *
 * mod_sofia appends this text inside its audio m= section and then
 * emits that section's a=ptime and direction line. So the text first
 * finishes stream 1 (a=label:1 and its own direction), then opens
 * stream 2 (m=audio, PCMU/PCMA, a=label:2); mod_sofia's trailing ptime
 * and direction (set through origination_audio_mode) land in stream 2.
 * Stream 2 advertises `port`, the local port its RTP is sent from, so
 * an SRS behind NAT can open its mapping toward it (Twilio's offer names
 * the real source port of every stream); 0 (no socket reserved) falls
 * back to 9. `direction` is "sendonly" or "inactive" and must match the
 * origination_audio_mode used for the same offer.
 *
 * Writes into buf like snprintf and returns its result: the length
 * the full text needs, or a negative value on error. The caller treats
 * a return >= len as truncation. Pure C, unit-tested. */
int siprec_sdp_separate_append(char *buf, size_t len, const char *direction,
    const char *label1, const char *label2, unsigned port);

#endif /* SIPREC_SDP_H */
