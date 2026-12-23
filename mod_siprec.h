/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2014, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 1.1
 *
 * The contents of this file are subject to the Mozilla Public License Version
 * 1.1 (the "License"); you may not use this file except in compliance with
 * the License. You may obtain a copy of the License at
 * http://www.mozilla.org/MPL/
 *
 * Software distributed under the License is distributed on an "AS IS" basis,
 * WITHOUT WARRANTY OF ANY KIND, either express or implied. See the License
 * for the specific language governing rights and limitations under the
 * License.
 *
 * The Original Code is FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 *
 * The Initial Developer of the Original Code is
 * Anthony Minessale II <anthm@freeswitch.org>
 * Portions created by the Initial Developer are Copyright (C)
 * the Initial Developer. All Rights Reserved.
 *
 * Contributor(s):
 *
 * Stefan Yohansson <stefan.yohansson@agnesit.tech>
 *
 *
 * mod_siprec.c -- SIPRec RFC 7866 implementation
 *
 */
#ifndef MOD_SIPREC_H
#define MOD_SIPREC_H

#include <switch.h>

struct recording_server {
	char *name;
	char *host;
	int port;

	/* RFC 7866 §11.3: the SRC-to-SRS hop SHOULD use SIPS for
	 * confidentiality on hostile-network deployments. When
	 * `transport` is "tls" the dial-string uses sips:..;transport=tls
	 * and the sofia profile MUST have a TLS port configured.
	 * Default ("udp" / NULL) keeps the v1 plain-UDP path. */
	char *transport;

	/* separate-streams override for this server: 1 = two labelled
	 * streams (RX and TX), 0 = one mixed stream, -1 = not set (use the
	 * global setting), -2 = invalid value (rejected at load). */
	int separate_streams;

	/* Per-call ad-hoc SRS endpoint. When set, this is a complete
	 * SIP URI ("sip:host:port;transport=tls" / "sips:...") supplied
	 * at dispatch time via the `siprec <handle> <uri>` second app
	 * argument, NOT from siprec.conf. siprec_uri_for returns it
	 * verbatim, bypassing the host/port/transport assembly. NULL for
	 * every config-loaded recording-server. An ad-hoc server is
	 * allocated from the recording's own pool (not a long-lived
	 * server pool) and is a single entry with next == NULL. */
	char *uri;

	switch_memory_pool_t *pool;

	/* Forward-pointer for the next entry in the failover
	 * chain. Multiple recording-server entries with the same
	 * name form an ordered list; siprec_invite_send walks
	 * them in order on connect / 4xx-5xx failure until one
	 * accepts. NULL on the last entry. */
	struct recording_server *next;
};
/* Which side of the recorded leg goes to the SRS. */
typedef enum {
	SIPREC_TRACK_BOTH = 0,
	SIPREC_TRACK_INBOUND,	/* what the leg receives */
	SIPREC_TRACK_OUTBOUND	/* what the leg sends */
} siprec_track_t;

/* What a start can ask for beyond the server; zeroed for the defaults. */
typedef struct {
	siprec_track_t track;
	/* Host of the two participants, sip:inbound@<host> (whom the leg
	 * hears) and sip:outbound@<host> (what it is sent). Set, the streams
	 * are labelled "inbound" and "outbound" too, and both sides are always
	 * two streams. NULL: the call's own addresses, labels "1" and "2". */
	const char *host;
	const char *params;	/* siprec_metadata_options_t.extension_params */
	const char *headers;	/* see siprec_header_next */
} siprec_start_options_t;

typedef struct recording_server recording_server_t;

/* Forward declarations for components defined elsewhere. The
 * recording_t holds opaque pointers to them so the header
 * doesn't pull in unrelated headers. */
struct siprec_invite_ctx;
struct siprec_media_ctx;

struct recording {
	char *key;
	char *uuid;
	switch_core_session_t *session;
	recording_server_t *server;
	switch_memory_pool_t *pool;

	/* Lifetime pinning for readers that must use the recording
	 * OUTSIDE recordings_mutex (pause/resume). Both fields are
	 * guarded by globals.recordings_mutex.
	 *
	 * use_count — number of live acquire_recording() pins.
	 * doomed    — a teardown was requested (the entry was already
	 *             removed from recordings_hash) while use_count > 0,
	 *             so the last releaser performs the teardown instead
	 *             of freeing recording->pool out from under a pin.
	 *
	 * The stop paths (claim_recording) and the readers
	 * (acquire/release_recording) coordinate through these so
	 * exactly one thread ever tears a recording down, even when a
	 * stop races an in-flight pause/resume. */
	int use_count;
	int doomed;

	/* Set (atomically) by the recording leg's own hangup handler when
	 * that leg ends without us stopping it: the SRS sent BYE, or the
	 * leg failed. The media-bug callback then stops the fork on its
	 * next tick, and a new start under the same handle replaces this
	 * recording instead of reporting "exists". See
	 * siprec_recording_leg_ended. */
	volatile switch_atomic_t leg_gone;

	/* Requested stream mode, fixed at start: 1 = separate RX/TX streams
	 * (label 1 = audio this leg receives, label 2 = audio it sends),
	 * 0 = one mixed stream. The offer's m= lines follow this for the
	 * life of the dialog (RFC 3264 §8 forbids dropping m= lines). */
	int separate;

	/* Which side of the leg is recorded, fixed at start. One side is one
	 * stream, whatever separate-streams says. */
	siprec_track_t track;

	/* a=label of the first and the second stream. */
	const char *label1;
	const char *label2;

	/* Separate mode: the socket stream 2 is sent from, bound before the
	 * offer so the offer can name its port (symmetric RTP, as Twilio's
	 * offer does). -1 / 0 until reserved; media attach takes the socket
	 * over, teardown closes it otherwise. */
	int stream2_fd;
	unsigned stream2_port;

	/* Twilio-shaped start (a participants' host was given): our BYE carries
	 * partial metadata for this session and these participants, as
	 * Twilio's does (#771). NULL session id = no BYE metadata. */
	const char *bye_session_id;
	const char *bye_participant_ids[2];
	size_t bye_participant_count;

	/* Extra headers for the INVITE and the BYE (siprec_header_next). */
	const char *headers;

	/* SIP signalling context — populated by siprec_invite_send.
	 * Owns the recording-leg session pointer + dialog
	 * negotiation state. NULL until siprec_invite_send fires. */
	struct siprec_invite_ctx *invite_ctx;

	/* Media-bug + RTP-fork context — populated by
	 * siprec_media_attach. NULL until media is wired. */
	struct siprec_media_ctx *media_ctx;
};
typedef struct recording recording_t;

typedef struct {
	int src_enabled;
	/* Seconds to wait for each SRS candidate to answer. The INVITE is
	 * sent from the call's own thread, so this (times the number of
	 * failover candidates) bounds how long `siprec` can stall the
	 * dialplan when SRSes are unreachable. */
	int originate_timeout;
	/* Default stream mode for servers that don't set separate-streams
	 * (and for ad-hoc URIs). */
	int separate_streams;
	switch_hash_t *recording_servers_hash;
	switch_mutex_t *recording_servers_mutex;
	switch_hash_t *recordings_hash;
	switch_mutex_t *recordings_mutex;

	/* Unload barrier (see siprec_op_begin). `stopping` is set at the
	 * very top of module shutdown; `ops` counts module entry points
	 * (apps, hangup handlers) currently executing. Shutdown waits for
	 * ops to drain before tearing anything down, so no thread is ever
	 * inside module code — locking a destroyed mutex, running a
	 * deferred teardown, binding a state handler — after unload has
	 * returned and the .so is unmapped. */
	volatile switch_atomic_t stopping;
	volatile switch_atomic_t ops;
} globals_t;

extern globals_t globals;

/* siprec_op_begin: register the calling thread as an in-flight module
 * op for unload safety. Increments globals.ops FIRST and only then
 * checks stopping, so shutdown (which sets stopping and then waits for
 * ops to reach 0) always counts an op that is about to run module
 * code; an op that sees stopping set must touch no module state.
 *
 * Returns 1 to proceed (balanced by exactly one siprec_op_end), or 0
 * when the module is stopping and the op must refuse. */
static inline int siprec_op_begin(void)
{
	switch_atomic_inc(&globals.ops);
	if (switch_atomic_read(&globals.stopping)) {
		switch_atomic_dec(&globals.ops);
		return 0;
	}
	return 1;
}

static inline void siprec_op_end(void)
{
	switch_atomic_dec(&globals.ops);
}

#endif


/* For Emacs:
 * Local Variables:
 * mode:c
 * indent-tabs-mode:t
 * tab-width:4
 * c-basic-offset:4
 * End:
 * For VIM:
 * vim:set softtabstop=4 shiftwidth=4 tabstop=4 noet
 */
