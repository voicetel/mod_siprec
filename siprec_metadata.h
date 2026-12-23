/*
 * siprec_metadata.h — RFC 7865 recording metadata XML builder.
 *
 * The XML half of the multipart MIME body sent on the SIP INVITE
 * from the SRC to the SRS. Spec: RFC 7865 §5.
 *
 * Pure C, no FreeSWITCH dependency. Heap-allocated string output.
 */
#ifndef SIPREC_METADATA_H
#define SIPREC_METADATA_H

#include <stddef.h>
#include <stdint.h>

/* siprec_metadata_stream: one media stream entry. RFC 7865 §5
 * defines stream as the unit of recordable media — for a 2-leg
 * audio call we typically have 2 streams (one per direction). */
typedef struct {
    /* stream_id: referenced from <participantstreamassoc>'s
     * <send>/<recv>. RFC 7865 §6.9: a base64-encoded UUID (see
     * siprec_metadata_uuid_to_id). The builder escapes but does not
     * validate IDs. */
    const char *stream_id;

    /* Mode determines the XML element under <participant> that
     * cross-references this stream — <send> for SRC-to-SRS,
     * <recv> for SRS-to-SRC (currently never; SRC is sendonly).
     * For our SRC-only implementation every stream is "send". */
    enum {
        SIPREC_STREAM_SEND,
        SIPREC_STREAM_RECV,
    } mode;

    /* The participant this stream belongs to. Index into the
     * participants array. */
    size_t participant_idx;

    /* RFC 7865 Appendix A streamtype: only <label> is a typed
     * in-namespace child. The label MUST match the corresponding
     * SDP a=label attribute on the SRC INVITE so the SRS can
     * correlate the metadata stream with the actual RTP session
     * (RFC 7866 §8.5). NULL omits the element (the stream
     * becomes self-closing). */
    const char *label;

    /* 1-based index of the participant who hears this stream, so its
     * <participantstreamassoc> also carries a <recv>; 0 for none. */
    size_t heard_by;
} siprec_metadata_stream_t;

typedef struct {
    /* participant_id — base64-encoded UUID (RFC 7865 §6.9). */
    const char *participant_id;

    /* nameID/aor — the SIP AOR ("Address of Record") of the
     * participant. RFC 7865 §5: "sip:caller@example.com". */
    const char *aor;

    /* Optional display name (RFC 7865 §5 nameID/name).
     * NULL omits the element. */
    const char *display_name;
} siprec_metadata_participant_t;

/* siprec_metadata_datamode: RFC 7865 §5.1 <datamode>.
 *   COMPLETE — full snapshot; the SRS replaces any prior state.
 *   PARTIAL  — delta update (re-INVITE); the SRS merges with
 *              the existing state.
 * v1 sends COMPLETE on initial INVITE and PARTIAL only when
 * driving a re-INVITE that carries a participant change.
 */
typedef enum {
    SIPREC_DATAMODE_COMPLETE = 0,
    SIPREC_DATAMODE_PARTIAL  = 1,
} siprec_metadata_datamode_t;

typedef struct {
    /* session_id — base64-encoded UUID (RFC 7865 §6.9) identifying
     * the recorded session. */
    const char *session_id;

    /* group_id — RFC 7865 Appendix A grouptype — groups
     * participants of the same logical conversation. For a
     * 1-call recording, all participants share one group.
     * NULL omits the <group>. When set, <session> also gains
     * a <group-ref> child (RFC 7865 sessiontype) binding the
     * session to its group. */
    const char *group_id;

    /* ISO-8601 timestamp, e.g. "2026-05-06T03:00:00Z".
     * Emitted as:
     *   <session>'s <start-time> child
     *   <group>'s <associate-time> child (when group_id set)
     *   <participantsessionassoc>'s <associate-time> child
     * NULL omits everywhere. */
    const char *associate_time_utc;

    /* RFC 7865 §5.1 <datamode>. Default (zero value) is
     * COMPLETE. Re-INVITE updates that carry only changed
     * fields should set this to PARTIAL. */
    siprec_metadata_datamode_t datamode;

    /* Optional session-level <reason> (RFC 7865 Appendix A
     * sessiontype). Surfaces inside <session>; common values
     * are "terminated", "paused", "resumed". NULL omits.
     *
     * <group> has no <reason> in the schema (grouptype only
     * declares associate-time / disassociate-time / extension
     * children) so a group-level reason field would be
     * non-conformant — there is none here. */
    const char *session_reason;

    /* Optional name/value pairs for the recording server, percent-encoded
     * as "name=value&name=value". Rendered in <session> as
     * <ExtensionParameters xmlns="http://twilio.com/siprec">, the form
     * Twilio's recording servers read. NULL or "" omits the element. */
    const char *extension_params;

    /* Participants array. */
    const siprec_metadata_participant_t *participants;
    size_t participant_count;

    /* Streams array. Cross-references participants by index. */
    const siprec_metadata_stream_t *streams;
    size_t stream_count;
} siprec_metadata_options_t;

/* RFC 7865 §6.9: every *_id attribute, <group-ref>, <send> and <recv>
 * is typed xs:base64Binary and carries a UUID encoded with standard
 * base64 (RFC 4648 §4). 16 bytes encode to 24 characters. */
#define SIPREC_METADATA_ID_LEN 24

/* siprec_metadata_uuid_to_id: encode a textual UUID as an RFC 7865
 * metadata ID. Accepts the canonical 8-4-4-4-12 form, 32 bare hex
 * digits, either case, or a Twilio-shape CallSid ("CA" + 32 hex), which
 * VoiceML uses as the channel UUID of originated calls.
 * Writes SIPREC_METADATA_ID_LEN characters plus a
 * NUL to `out`. Returns 0 on success, -1 on malformed input (out is
 * then set to ""). */
int siprec_metadata_uuid_to_id(const char *uuid, char out[SIPREC_METADATA_ID_LEN + 1]);

/* Prefer the channel identity; use fallback_uuid only for arbitrary
 * non-UUID channel names. Returns 0 for channel, 1 for fallback, -1 on error. */
int siprec_metadata_session_id(const char *channel_uuid, const char *fallback_uuid,
    char out[SIPREC_METADATA_ID_LEN + 1]);

/* siprec_metadata_aor: normalize a FreeSWITCH-side address into the
 * URI RFC 7865 expects in <nameID aor="...">.
 *   - "sip:", "sips:" or "tel:" URIs (any case) are kept as-is;
 *   - "user@host" (e.g. sip_from_uri, which carries no scheme) gets
 *     "sip:" prepended;
 *   - a bare user or number (e.g. caller_id_number) becomes
 *     "sip:<raw>@<host>", with host "invalid" (RFC 2606) if NULL/empty.
 * Returns a heap string (free with siprec_metadata_free), or NULL for a
 * NULL/empty `raw` or on allocation failure. */
char *siprec_metadata_aor(const char *raw, const char *host);

/* siprec_metadata_build: render the XML to a heap buffer.
 * Returns NULL on allocation failure or invalid input.
 *
 * Caller frees with siprec_metadata_free().
 */
char *siprec_metadata_build(const siprec_metadata_options_t *opts);

/* siprec_header_next: read one "X-Name=value" from a percent-encoded,
 * "&"-separated list and advance *cursor past it. A leading "+" on the
 * name sets *bye: the header also goes on the BYE. Only names of "X-" and
 * letters, digits and dashes, and values of printable ASCII, are taken, so
 * the list cannot reach a header of the SIP dialog itself or add a line.
 * Returns 1 for a header, 0 at the end, -1 for one that is refused. */
int siprec_header_next(const char **cursor, char *name, size_t name_len,
    char *value, size_t value_len, int *bye);

/* siprec_metadata_build_bye: the partial metadata a Twilio-shaped SRC
 * sends on its BYE (live Twilio captures, callBroadcast #771): datamode
 * partial, the session's <stop-time>, and one <participantsessionassoc>
 * per participant of the INVITE's metadata with the same time as its
 * <disassociate-time>. `time_utc` is an RFC 3339 dateTime. Returns NULL
 * on invalid input; free with siprec_metadata_free(). */
char *siprec_metadata_build_bye(const char *session_id, const char *const *participant_ids,
    size_t participant_count, const char *time_utc);

/* Free a buffer returned by siprec_metadata_build. NULL-safe. */
void siprec_metadata_free(char *buf);

#endif /* SIPREC_METADATA_H */
