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
#include "mod_siprec.h"
#include "recording_session.h"
#include "siprec_invite.h"
#include "siprec_media.h"
#include "siprec_g711.h"
#include "siprec_uri.h"

globals_t globals;

SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_siprec_shutdown);
SWITCH_MODULE_LOAD_FUNCTION(mod_siprec_load);

SWITCH_MODULE_DEFINITION(mod_siprec, mod_siprec_load, mod_siprec_shutdown, NULL);


static switch_xml_config_int_options_t originate_timeout_opts = { SWITCH_TRUE, 1, SWITCH_TRUE, 300 };

static switch_xml_config_item_t general_instructions[] = {
	SWITCH_CONFIG_ITEM("src-enabled", SWITCH_CONFIG_BOOL, CONFIG_RELOADABLE, &globals.src_enabled, SWITCH_TRUE, NULL, "true|false", "Enable/Disable Server Recording Client"),
	SWITCH_CONFIG_ITEM("separate-streams", SWITCH_CONFIG_BOOL, CONFIG_RELOADABLE, &globals.separate_streams, SWITCH_FALSE, NULL, "true|false", "Record RX and TX as two labelled streams instead of one mixed stream"),
	SWITCH_CONFIG_ITEM("originate-timeout", SWITCH_CONFIG_INT, CONFIG_RELOADABLE, &globals.originate_timeout, (void *) 20, &originate_timeout_opts, "1-300", "Seconds to wait for each SRS candidate to answer the SIPREC INVITE"),
	SWITCH_CONFIG_ITEM_END()
};

/* recording_server_config_error: why a parsed <recording-server> can't
 * be used, or NULL if it can. Entries are validated at load so a typo
 * surfaces in the log at startup rather than as a failed INVITE on the
 * first recorded call. */
static const char *recording_server_config_error(const recording_server_t *srv, char *hostbuf, size_t hostbuf_len)
{
	const char *why;

	if (zstr(srv->name)) {
		return "missing name attribute";
	}
	if (zstr(srv->host)) {
		return "missing host param";
	}
	/* The host is assembled into the originate dial string, so hold it
	 * to the same character allowlist as an ad-hoc URI. */
	switch_snprintf(hostbuf, hostbuf_len, "sip:%s", srv->host);
	if ((why = siprec_uri_check(hostbuf))) {
		return why;
	}
	if (srv->port < 0) {
		return "port is not an integer in 1-65535";
	}
	if (srv->transport && strcasecmp(srv->transport, "udp")
		&& strcasecmp(srv->transport, "tcp") && strcasecmp(srv->transport, "tls")) {
		return "transport must be udp, tcp or tls";
	}
	if (srv->separate_streams == -2) {
		return "separate-streams must be true or false";
	}
	return NULL;
}

static switch_status_t load_recording_server(switch_xml_t xml)
{
	switch_xml_t settings;
	const char *name = switch_xml_attr_soft(xml, "name");
	recording_server_t *recording_server;
	recording_server_t *existing;
	switch_memory_pool_t *recording_server_pool;
	char hostbuf[SIPREC_URI_MAX_LEN + 8];
	const char *why;

	if (switch_core_new_memory_pool(&recording_server_pool) != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_FALSE;
	}

	recording_server = (recording_server_t *) switch_core_alloc(recording_server_pool, sizeof(*recording_server));
	recording_server->name = switch_core_strdup(recording_server_pool, name);
	recording_server->pool = recording_server_pool;
	recording_server->separate_streams = -1;

	if ((settings = switch_xml_child(xml, "settings"))) {
		for (switch_xml_t param = switch_xml_child(settings, "param"); param; param = param->next) {
			const char *var = switch_xml_attr_soft(param, "name");
			const char *val = switch_xml_attr_soft(param, "value");

			if (!strcmp(var, "host")) {
				recording_server->host = switch_core_strdup(recording_server_pool, val);
			} else if (!strcmp(var, "port")) {
				char *end = NULL;
				long port = strtol(val, &end, 10);
				/* -1 marks an invalid value for the check below; 0
				 * (param absent) means the SIP default, 5060. */
				recording_server->port = (!zstr(val) && end && !*end && port > 0 && port <= 65535)
					? (int) port : -1;
			} else if (!strcmp(var, "transport")) {
				/* "udp" (default), "tcp", "tls". TLS implies the dial
				 * URI uses sips:; the sofia profile MUST have
				 * sip-tls-port configured. */
				recording_server->transport = switch_core_strdup(recording_server_pool, val);
			} else if (!strcmp(var, "separate-streams")) {
				recording_server->separate_streams = switch_true(val) ? 1 : switch_false(val) ? 0 : -2;
			} else {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
					"siprec: recording-server '%s': ignoring unknown param '%s'\n",
					switch_str_nil(name), var);
			}
		}
	}

	if ((why = recording_server_config_error(recording_server, hostbuf, sizeof(hostbuf)))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
			"siprec: skipping recording-server '%s': %s\n", switch_str_nil(name), why);
		switch_core_destroy_memory_pool(&recording_server_pool);
		return SWITCH_STATUS_FALSE;
	}

	switch_mutex_lock(globals.recording_servers_mutex);
	/* If an entry with this name already exists, append the
	 * new one to the end of the failover chain. siprec_invite
	 * walks the chain on dial failure. */
	existing =
		switch_core_hash_find(globals.recording_servers_hash, recording_server->name);
	if (existing) {
		while (existing->next) existing = existing->next;
		existing->next = recording_server;
	} else {
		switch_core_hash_insert(globals.recording_servers_hash,
			recording_server->name, recording_server);
	}
	switch_mutex_unlock(globals.recording_servers_mutex);

	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t load_recording_servers(const char *file)
{
	switch_xml_t cfg, xml, servers;
	switch_status_t status = SWITCH_STATUS_SUCCESS;

	if (!(xml = switch_xml_open_cfg(file, &cfg, NULL))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Could not open %s\n", file);
		return SWITCH_STATUS_FALSE;
	}

	if ((servers = switch_xml_child(cfg, "recording-servers"))) {
		for (switch_xml_t xserver = switch_xml_child(servers, "recording-server"); xserver; xserver = xserver->next) {
			/* A bad entry is logged and skipped; the rest still load. */
			load_recording_server(xserver);
		}
	}

	/* Free only the root: children returned by switch_xml_child
	 * live inside the root's allocation. */
	switch_xml_free(xml);

	return status;
}

static switch_status_t do_config(switch_bool_t reload)
{
	if (switch_xml_config_parse_module_settings("siprec.conf", reload, general_instructions) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT,
			"siprec: could not parse <settings> in siprec.conf\n");
		return SWITCH_STATUS_FALSE;
	}

	if (load_recording_servers("siprec.conf") != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT,
			"siprec: could not parse <recording-servers> in siprec.conf\n");
		return SWITCH_STATUS_FALSE;
	}

	return SWITCH_STATUS_SUCCESS;
}

/* App outcomes. SWITCH_STANDARD_APPs return void,
 * so a control plane watching only CHANNEL_EXECUTE_COMPLETE can't tell
 * a start whose SRS leg answered and attached from one that failed.
 * Each app therefore publishes one outcome word, in two places:
 *
 *   - current_application_response. switch_core_session_exec clears it
 *     before every application and reports it as Application-Response
 *     in that execution's CHANNEL_EXECUTE_COMPLETE, so it is always
 *     this run's outcome, never an earlier one's;
 *   - the app's named variable (siprec_start_status, ...), for dialplan
 *     logic that runs after the app. It is cleared when the app starts,
 *     so a read while the app is still running finds it unset rather
 *     than holding a previous run's outcome.
 *
 * Both are set before the app returns, on every path. */
static void siprec_outcome_clear(switch_core_session_t *session, const char *var)
{
	switch_channel_set_variable(switch_core_session_get_channel(session), var, NULL);
}

static void siprec_outcome_set(switch_core_session_t *session, const char *var, const char *outcome)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);

	switch_channel_set_variable(channel, var, outcome);
	switch_channel_set_variable(channel, SWITCH_CURRENT_APPLICATION_RESPONSE_VARIABLE, outcome);
}

/* siprec_start_app: parse the siprec app's arguments and start the
 * recording. Returns the outcome: "success" (the SRS answered and the
 * media fork attached), "exists" (this leg already has a recording
 * under the handle; it keeps running and nothing new starts) or
 * "failed" (nothing is recording for this start). */
static const char *siprec_start_app(switch_core_session_t *session, const char *data)
{
	char *argv[6] = { 0 };
	int argc;
	char *mydata = NULL;
	const char *recording_server_name = NULL;
	const char *srs_uri = NULL;
	siprec_start_options_t opts = { 0 };

	if (zstr(data)) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
			"siprec: no arguments — usage: siprec <recording_server> [<srs-sip-uri> [both|inbound|outbound [<host> [<params> [<headers>]]]]]\n");
		return "failed";
	}

	if (!(mydata = switch_core_session_strdup(session, data))) {
		return "failed";
	}

	/* Grammar: siprec <handle> [<srs-sip-uri> [both|inbound|outbound
	 *                                           [<host> [<params> [<headers>]]]]]
	 *   argv[0]  recording handle — selects the siprec.conf
	 *            <recording-server> (config path) AND is the key for
	 *            siprec_pause/resume/stop. Required.
	 *   argv[1]  optional ad-hoc SRS endpoint, a complete SIP URI
	 *            ("sip:host:port;transport=tls"). When present the
	 *            config lookup is skipped and the recording targets
	 *            this URI directly — the per-call endpoint convention
	 *            (no siprec.conf entry needed). A SIP URI carries no
	 *            spaces, so the space-split keeps it in one token.
	 *   argv[2]  optional side to record: "inbound" is what the leg
	 *            receives, "outbound" what it sends, "both" (default)
	 *            the two. Another word fails the start: recording more
	 *            than was asked for is not a fallback.
	 *   argv[3]  optional host: name the streams and participants after
	 *            the side ("inbound", "sip:inbound@<host>"), and send
	 *            "both" as two streams.
	 *   argv[4]  optional name=value&... for the metadata, "-" for none.
	 *   argv[5]  optional X-Name=value&... headers.
	 *            Both are percent-encoded, so no word holds a space.
	 */
	argc = switch_separate_string(mydata, ' ', argv, (sizeof(argv) / sizeof(argv[0])));
	if (argc >= 1 && !zstr(argv[0])) {
		recording_server_name = argv[0];
	}
	if (argc >= 2 && !zstr(argv[1])) {
		/* The URI is concatenated into the originate dial string
		 * ("...}sofia/<profile>/<uri>"); see siprec_uri.h for why an
		 * allowlist is what keeps an untrusted value from injecting
		 * an extra originate leg. */
		const char *why = siprec_uri_check(argv[1]);
		if (why) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
				"siprec: refusing ad-hoc SRS endpoint '%s': %s\n",
				argv[1], why);
			return "failed";
		}
		srs_uri = argv[1];
	}
	if (argc >= 3 && !zstr(argv[2]) && strcmp(argv[2], "both")) {
		if (!strcmp(argv[2], "inbound")) {
			opts.track = SIPREC_TRACK_INBOUND;
		} else if (!strcmp(argv[2], "outbound")) {
			opts.track = SIPREC_TRACK_OUTBOUND;
		} else {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
				"siprec: unknown track '%s' (both, inbound or outbound); recording NOT started\n",
				argv[2]);
			return "failed";
		}
	}
	if (argc >= 4 && !zstr(argv[3])) {
		if (siprec_uri_check(switch_core_session_sprintf(session, "sip:inbound@%s", argv[3]))) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
				"siprec: '%s' is not a host; recording NOT started\n", argv[3]);
			return "failed";
		}
		opts.host = argv[3];
	}
	if (argc >= 5 && !zstr(argv[4]) && strcmp(argv[4], "-")) {
		opts.params = argv[4];
	}
	if (argc >= 6 && !zstr(argv[5])) {
		opts.headers = argv[5];
	}

	switch (start_recording_session(session, recording_server_name, srs_uri, &opts)) {
	case SWITCH_STATUS_SUCCESS:
		return "success";
	case SWITCH_STATUS_INUSE:
		return "exists";
	default:
		return "failed";
	}
}

SWITCH_STANDARD_APP(siprec_app_function)
{
	siprec_outcome_clear(session, "siprec_start_status");
	if (!siprec_op_begin()) {
		/* Module is unloading: publish the failure, touch nothing. */
		siprec_outcome_set(session, "siprec_start_status", "failed");
		return;
	}
	siprec_outcome_set(session, "siprec_start_status", siprec_start_app(session, data));
	siprec_op_end();
}

/* siprec_arg_handle: extract the recording handle — the first
 * whitespace-delimited token — from an app's data string, or NULL if
 * there is none. siprec and siprec_stop already tokenize their args;
 * pause/resume/stop share this so the handle they look up matches the
 * one start_recording_session inserted: a trailing token or trailing
 * whitespace ("default " from XML templating) must not become part of
 * the "<handle>-<uuid>" key, or the verb silently no-ops while audio
 * keeps flowing. */
static const char *siprec_arg_handle(switch_core_session_t *session, const char *data)
{
	char *argv[4] = { 0 };
	char *mydata;
	int   argc;

	if (zstr(data)) {
		return NULL;
	}
	mydata = switch_core_session_strdup(session, data);
	if (!mydata) {
		return NULL;
	}
	argc = switch_separate_string(mydata, ' ', argv,
		(sizeof(argv) / sizeof(argv[0])));
	if (argc >= 1 && !zstr(argv[0])) {
		return argv[0];
	}
	return NULL;
}

/* siprec_pause / siprec_resume: send a re-INVITE on the
 * recording dialog with an updated SDP direction attribute
 * per RFC 7866 §6.4.
 *
 *   pause   →  a=inactive   (SRS stops writing the WAV
 *                            but the dialog stays up)
 *   resume  →  a=sendonly   (SRS resumes writing)
 *
 * mod_sofia regenerates the offer itself (same ports and
 * codecs, o= version bumped); only the direction changes.
 *
 * Usage in dialplan:
 *   <action application="siprec_pause"  data="default"/>
 *   <action application="siprec_resume" data="default"/>
 *
 * The recording-server name argument selects which active
 * recording to re-INVITE (one call may have multiple
 * recordings to different SRSes).
 */
static switch_status_t siprec_change_direction(
	switch_core_session_t *session,
	const char *server_name,
	int paused)
{
	const char *uuid;
	char *recording_key;
	recording_t *recording;
	switch_status_t st;

	/* Master switch (src-enabled). RESUME re-starts audio transmission
	 * to the SRS, so it is gated exactly like starting a recording: if
	 * SRC mode was disabled (e.g. via a reload while a recording sits
	 * paused), refuse the resume and leave the fork gated so no audio
	 * leaves the box. PAUSE is a stop-direction action (it only removes
	 * audio) and is deliberately left ungated so an in-flight recording
	 * can always be quiesced. Mirrors start_recording_session's gate. */
	if (!paused && !globals.src_enabled) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING,
			"siprec: SRC disabled (src-enabled=false) — resume refused; "
			"recording stays paused, no audio transmitted\n");
		return SWITCH_STATUS_FALSE;
	}

	if (zstr(server_name)) {
		server_name = "default";
	}

	uuid = switch_core_session_get_uuid(session);
	recording_key = siprec_recording_key(server_name, uuid);

	/* Pin the recording for the whole operation. acquire_recording
	 * takes a use-count under recordings_mutex so a concurrent stop
	 * path (another thread's siprec_stop, module shutdown) can't
	 * claim + teardown — and free recording->pool, which the
	 * recording_t itself lives in — while we dereference it below
	 * after dropping the lock. release_recording at every exit drops
	 * the pin; if a stop arrived while pinned, that release performs
	 * the deferred teardown. */
	recording = acquire_recording(recording_key);
	switch_safe_free(recording_key);

	if (!recording) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
			"siprec: no active recording for server '%s' on this leg\n",
			server_name);
		return SWITCH_STATUS_FALSE;
	}

	/* PCI: on PAUSE, stop the local RTP fork IMMEDIATELY —
	 * before the re-INVITE even reaches the SRS. The a=inactive
	 * re-INVITE alone is not a guarantee: the media bug keeps
	 * forking RTP to the SRS, so cardholder audio would still
	 * leave this box during the "pause". Gating the fork here is
	 * the hard guarantee; the re-INVITE is the SIP-level
	 * courtesy. We gate BEFORE any other check or the re-INVITE
	 * (and leave it gated if either fails) so the fail-safe
	 * direction is "not recording". RESUME re-opens the fork only
	 * AFTER the re-INVITE succeeds (below). */
	if (paused) {
		siprec_media_set_paused(recording, 1);
	}

	if (!recording->invite_ctx
		|| !*recording->invite_ctx->recording_uuid) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session),
			SWITCH_LOG_ERROR,
			"siprec: recording '%s' has no live SIP dialog\n",
			server_name);
		release_recording(recording);
		return SWITCH_STATUS_FALSE;
	}

	/* RFC 7866 §6.4 pause/resume: re-INVITE on the existing dialog
	 * offering a=inactive (pause) or a=sendonly (resume). */
	st = siprec_invite_set_direction(recording, paused);

	if (st != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
			"siprec: re-INVITE for %s failed: %d\n",
			paused ? "pause" : "resume", (int)st);
	} else if (!paused) {
		/* Resume negotiated cleanly — re-open the RTP fork so
		 * audio flows to the SRS again. (PAUSE already gated the
		 * fork above, before the re-INVITE.) */
		siprec_media_set_paused(recording, 0);
	}
	release_recording(recording);
	return st;
}

/* siprec_direction_outcome maps a direction change's status to its
 * published outcome. siprec_change_direction gates the RTP fork BEFORE
 * the re-INVITE and leaves it gated when the re-INVITE fails (the
 * fail-safe direction is "not recording"), so even a "failed" pause of
 * a recording that exists guarantees no audio leaves the box for it;
 * the distinction is diagnostic. */
static const char *siprec_direction_outcome(switch_status_t st)
{
	return st == SWITCH_STATUS_SUCCESS ? "success" : "failed";
}

SWITCH_STANDARD_APP(siprec_pause_app_function)
{
	siprec_outcome_clear(session, "siprec_pause_status");
	if (!siprec_op_begin()) {
		siprec_outcome_set(session, "siprec_pause_status", "failed");
		return;
	}
	siprec_outcome_set(session, "siprec_pause_status",
		siprec_direction_outcome(siprec_change_direction(session,
			siprec_arg_handle(session, data), /*paused*/ 1)));
	siprec_op_end();
}

SWITCH_STANDARD_APP(siprec_resume_app_function)
{
	siprec_outcome_clear(session, "siprec_resume_status");
	if (!siprec_op_begin()) {
		siprec_outcome_set(session, "siprec_resume_status", "failed");
		return;
	}
	siprec_outcome_set(session, "siprec_resume_status",
		siprec_direction_outcome(siprec_change_direction(session,
			siprec_arg_handle(session, data), /*paused*/ 0)));
	siprec_op_end();
}

SWITCH_STANDARD_APP(siprec_stop_app_function)
{
	/* Optional <recording_server> argument. With none, stop
	 * EVERY recording on this leg — the PCI-safe default, so a
	 * "stop now" can't accidentally leave a second SRS still
	 * receiving cardholder audio. */
	const char *server_name = siprec_arg_handle(session, data);

	/* Hard stop: detach the media fork (RTP stops leaving the
	 * box at once) and BYE the SRS leg. Unlike pause this is not
	 * resumable — to record again, start a fresh `siprec`, which
	 * opens a new SRS recording with new metadata. Idempotent
	 * with the on-hangup teardown: if nothing is active this is a
	 * no-op.
	 *
	 * Outcome: "success" when at least one recording was torn down,
	 * "no_recording" when nothing was active. Both mean no audio is
	 * leaving the box for this handle; the distinction is
	 * diagnostic. */
	siprec_outcome_clear(session, "siprec_stop_status");
	if (!siprec_op_begin()) {
		/* Module is unloading: its drain stops every recording, but
		 * this stop must not touch module state the shutdown wait
		 * has already allowed to be destroyed. Report failure — the
		 * stop itself did not do the tearing down. */
		siprec_outcome_set(session, "siprec_stop_status", "failed");
		return;
	}
	{
		switch_status_t st = stop_recording_session_for_server(session, server_name);
		siprec_outcome_set(session, "siprec_stop_status",
			st == SWITCH_STATUS_FALSE ? "no_recording" : "success");
		if (st == SWITCH_STATUS_FALSE) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session),
				SWITCH_LOG_WARNING,
				"siprec_stop: no active recording to stop%s%s\n",
				server_name ? " for server " : "",
				server_name ? server_name : "");
		}
	}
	siprec_op_end();
}

/* free_recording_servers: destroy every configured recording-server
 * (each failover entry owns its own pool) and the hash that indexes
 * them. Used by shutdown and by a load that fails after init. */
static void free_recording_servers(void)
{
	switch_hash_index_t *hi;
	void *val;
	const void *vvar;
	recording_server_t *recording_server;

	switch_mutex_lock(globals.recording_servers_mutex);
	for (hi = switch_core_hash_first(globals.recording_servers_hash); hi; hi = switch_core_hash_next(&hi)) {
		switch_core_hash_this(hi, &vvar, NULL, &val);

		/* Each entry in a failover chain owns its own pool (and lives
		 * in it), so walk the chain and read ->next before freeing. */
		for (recording_server = (recording_server_t *) val; recording_server; ) {
			recording_server_t *next = recording_server->next;
			switch_memory_pool_t *server_pool = recording_server->pool;

			switch_core_destroy_memory_pool(&server_pool);
			recording_server = next;
		}
	}

	switch_core_hash_destroy(&globals.recording_servers_hash);
	switch_mutex_unlock(globals.recording_servers_mutex);
}

SWITCH_MODULE_LOAD_FUNCTION(mod_siprec_load)
{
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	switch_application_interface_t *app_interface;

	/* Build the G.711 encode tables once, before any recording can
	 * attach a media bug. Idempotent. */
	siprec_g711_init();

	/* Reset the unload barrier: BSS-zero on a fresh dlopen, but a
	 * load following an unload in the same process must not inherit
	 * the previous image's stopping flag. */
	switch_atomic_set(&globals.stopping, 0);
	switch_atomic_set(&globals.ops, 0);

	switch_mutex_init(&globals.recording_servers_mutex, SWITCH_MUTEX_NESTED, pool);
	switch_mutex_init(&globals.recordings_mutex, SWITCH_MUTEX_NESTED, pool);
	switch_core_hash_init(&globals.recording_servers_hash);
	switch_core_hash_init(&globals.recordings_hash);

	*module_interface = switch_loadable_module_create_module_interface(pool, modname);

	status = do_config(SWITCH_FALSE);
	if (status != SWITCH_STATUS_SUCCESS) {
		/* The loader destroys the module pool (and the mutexes in it)
		 * on failure, but the hashes and any server pools already
		 * loaded are ours to free. */
		free_recording_servers();
		switch_core_hash_destroy(&globals.recordings_hash);
		switch_xml_config_cleanup(general_instructions);
		goto done;
	}

	SWITCH_ADD_APP(app_interface, "siprec",
		"Start a SIPREC recording", "", siprec_app_function,
		"<recording_server>", SAF_NONE);
	SWITCH_ADD_APP(app_interface, "siprec_pause",
		"Pause a SIPREC recording (re-INVITE a=inactive)",
		"", siprec_pause_app_function,
		"<recording_server>", SAF_NONE);
	SWITCH_ADD_APP(app_interface, "siprec_resume",
		"Resume a SIPREC recording (re-INVITE a=sendonly)",
		"", siprec_resume_app_function,
		"<recording_server>", SAF_NONE);
	SWITCH_ADD_APP(app_interface, "siprec_stop",
		"Stop a SIPREC recording (detach media fork + BYE)",
		"", siprec_stop_app_function,
		"[<recording_server>]", SAF_NONE);

	done:
	return status;
}

SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_siprec_shutdown)
{
	switch_xml_config_cleanup(general_instructions);

	/* Unload barrier. Set stopping FIRST, then wait for every module
	 * entry point (apps, both hangup handlers, an in-flight start)
	 * to finish. siprec_op_begin increments ops before checking
	 * stopping, so any op that is about to run module code is already
	 * counted here, and any op that sees stopping set refuses and
	 * touches nothing. Without this wait, a start still parked in its
	 * originate (up to originate-timeout seconds) would return to
	 * bind the call's hangup handler into an unmapped .so, lock the
	 * recordings mutex this function destroys below, and run its
	 * deferred teardown in freed code.
	 *
	 * The wait is bounded by the ops themselves: apps do not sleep
	 * internally, the re-INVITEs and BYEs are message-based, and the
	 * originate honors originate-timeout per candidate. */
	switch_atomic_set(&globals.stopping, 1);
	{
		int waited_ms = 0;
		while (switch_atomic_read(&globals.ops) > 0) {
			switch_yield(10000);
			waited_ms += 10;
			if (waited_ms % 5000 == 0) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
					"siprec: unload waiting for %u in-flight op(s) "
					"(%d ms so far)\n",
					switch_atomic_read(&globals.ops), waited_ms);
			}
		}
	}

	/* Tear down every active recording through the same claim-then-
	 * teardown drain as the stop paths: no blocking teardown runs under
	 * recordings_mutex, and the hash is empty afterwards so the destroy
	 * below is safe. With no ops in flight, no recording is pinned, so
	 * every teardown runs here rather than being deferred past the
	 * unload. Each stopped recording's call also loses this module's
	 * hangup handler, so a later hangup cannot call into unmapped code.
	 *
	 * siprec_media_detach calls switch_core_media_bug_remove, which is
	 * synchronous — it blocks until any in-flight callback on the FS
	 * media thread has returned, so no callback can touch a
	 * pool-allocated media ctx after this. */
	siprec_teardown_all_recordings();

	switch_mutex_lock(globals.recordings_mutex);
	switch_core_hash_destroy(&globals.recordings_hash);
	switch_mutex_unlock(globals.recordings_mutex);

	free_recording_servers();

	switch_mutex_destroy(globals.recordings_mutex);
	switch_mutex_destroy(globals.recording_servers_mutex);

	return SWITCH_STATUS_SUCCESS;
}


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
